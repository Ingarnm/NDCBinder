// NDCBinder.cpp

#include "NDCBinder.h"

#include "NiagaraDataChannelAsset.h"
#include "NiagaraDataChannel.h"
#include "NiagaraDataChannelVariable.h"
#include "NiagaraDataChannel_GameplayBurst.h"
#include "NiagaraDataChannelAccessContext.h"
#include "NiagaraDataChannelAccessor.h"
#include "NiagaraDataChannelFunctionLibrary.h"
#include "NiagaraTypes.h"
#include "NiagaraDataChannelGameData.h"
#include "NiagaraDataChannelLayoutInfo.h"
#include "NiagaraSystem.h"

#include "Misc/ScopeLock.h"
#include "UObject/UObjectThreadContext.h"

DEFINE_LOG_CATEGORY_STATIC(LogNDCBinder, Log, All);

// WHAT THE TWO CACHES ON A ROW CAN REMEMBER, AND WHY
//
// FNDCBoundFunctionCache and FNDCFieldCache are declared in the header because the write path reads
// them inline. Their reasoning is here, because none of it is about what they are: it is about what
// can happen to a UClass, a UFunction and an FProperty between two writes.
//
// THE KEY IS EVERY INPUT TO THE ANSWER. Looking a name up and re-checking a whole signature on every
// write repeats work whose inputs do not change — the owner's class, the name being resolved, the
// writer's EventDataType, the channel variable's type and enum, and for a row that targets a struct
// field, the struct that field belongs to. All of them are in the key, so rebinding a row, retyping a
// channel variable or editing Event Data Type makes the entry stop matching by construction. Nothing
// has to remember to invalidate anything.
//
// WHAT A KEY CANNOT EXPRESS IS A BLUEPRINT RECOMPILE, because that does not produce a new UClass:
// FKismetCompilerContext::CleanAndSanitizeClass cleans the class in place, and every UFunction on it
// is emptied of bytecode, has its parameter properties destroyed and is re-outered into a TRASHCLASS.
// The class pointer, the name and the types all still match, so a remembered function would be called
// with a stale ParmsSize and a destroyed parameter list. Asking whether the remembered function is
// still owned by the class it was remembered for is what catches that, and it needs no delegate to
// invalidate it: a trashed function is no longer owned by the class.
//
// AN FPROPERTY CANNOT BE CHECKED THAT WAY. A native struct's properties are built once at startup and
// live as long as the process; a user defined struct's are destroyed and rebuilt by a recompile, and
// an FProperty is an FField, deleted outright, leaving a dangling pointer with nothing to test it
// against. So FNDCFieldCache does not remember a Blueprint struct at all in the editor. There is no
// recompile outside the editor, so that check compiles away in the builds this exists to make fast.
//
// A REMEMBERED MISS IS NOT TRUSTED IN THE EDITOR. The function that was not there can be added to a
// Blueprint and compiled in while the cache lives on — the class is the same object, so nothing in
// the key notices — and a row that stays dead until the asset is reloaded is a worse surprise than
// one lookup per write in a build that is already paying for the ensure below. A cooked build cannot
// grow a function, so it keeps its miss. FNDCFieldCache needs no equivalent: it already refuses to
// remember anything about a non-native struct in the editor, and a native one cannot gain a field
// without a rebuild.
//
// THE ENSURE IS THE NET UNDER ALL OF IT. Everything above is reasoning about when a remembered answer
// can still be trusted, and reasoning is exactly what was wrong about this cache once already — it
// assumed a Blueprint recompile produced a new UClass, which it does not. So in the editor the answer
// is checked against the lookup it replaced, and any future hole in the reasoning surfaces as a loud
// ensure the first time it is hit rather than as a stale call. A cached miss is not checked: it can
// legitimately mean the function exists but was rejected, which a bare lookup cannot tell apart.
//
// THE ENUM IN THE KEY IS RAW, COMPARED AND NEVER DEREFERENCED — in both caches. The weak pointer it
// used to be cost 2 ns on an event data row and 6 on a function one, a GUObjectArray index and a
// serial-number check on a compare that never needs the object. What makes raw safe is the other
// side: the enum is only ever compared against the row's own EnumDef, a UPROPERTY hard reference, so
// a match means a live object by construction — and in a cooked build a row's EnumDef cannot change
// at all. In the editor it can, on a channel sync, and the old enum may then be collected and its
// slot reused. So the editor keeps a weak twin and compares both: a recycled address matches the raw
// pointer and fails the weak one, which is the whole hazard, caught where it can happen and paid for
// only there.
//
// Neither cache is a UPROPERTY: transient runtime state, never serialized, game thread only.

namespace NDCBinderPrivate
{
	static FCriticalSection WarnedLock;
	//~ The three names themselves rather than a hash of them: a 32-bit collision would silence
	//~ someone else's warning for the rest of the process, and nothing would ever say which.
	//~
	//~ At namespace scope rather than inside WarnOnce so that FNDCBinder::ResetBindingWarnings
	//~ can empty it; see there for why anything would want to.
	static TSet<TTuple<FName, FName, FName>> Warned;

	/** One warn per (owner class, function, variable) — bad bindings fire per shot otherwise. */
	static void WarnOnce(const UObject* Owner, FName FuncName, FName VarName, const TCHAR* Reason)
	{
		const TTuple<FName, FName, FName> Key(
			Owner ? Owner->GetClass()->GetFName() : NAME_None, FuncName, VarName);

		{
			FScopeLock Lock(&WarnedLock);
			bool bAlreadyWarned = false;
			Warned.Add(Key, &bAlreadyWarned);
			if (bAlreadyWarned)
			{
				return;
			}
		}

		UE_LOG(LogNDCBinder, Warning, TEXT("NDC binding '%s' on %s: %s (function '%s')."),
			*VarName.ToString(), *GetNameSafe(Owner), Reason, *FuncName.ToString());
	}

	// Game thread only. Manual scopes on distinct channels can close in any order.
	static constexpr int32 MaxNestedWrites = 8;
	static TArray<const UNiagaraDataChannel*, TInlineAllocator<MaxNestedWrites>> ActiveChannels;

	/**
	 * The most specific thing that can be said about a name that did not resolve to a usable
	 * function. Worth the extra branch on a path that only runs once per class: "not const" and
	 * "wrong signature" send an author to completely different places.
	 */
	static const TCHAR* DescribeBindingFailure(const UFunction* Func)
	{
		const ENDCBindingRejection Rejection = FNDCBinder::GetBindingRejection(Func);
		return Rejection != ENDCBindingRejection::None
			? FNDCBinder::DescribeRejection(Rejection)
			: TEXT("the function's signature or return type does not match the binding");
	}

	/**
	 * Visits the function's parameters (the return parm included) and nothing else.
	 * A Blueprint UFunction's property list continues past the parameters into its local variables,
	 * which live beyond ParmsSize — walking into them would read and write off the end of a parms
	 * block. Parameters always come first, so stopping at the first non-parm is the whole guard.
	 */
	template <typename BodyType>
	static void ForEachParm(const UFunction* Func, BodyType&& Body)
	{
		for (TFieldIterator<FProperty> It(Func); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
		{
			Body(*It);
		}
	}

	/**
	 * The standard bound-function signature: `T Func()` or, when the owner declared an EventDataType,
	 * `T Func(FEventData EventData)`. One parameter at most, and it is the event data.
	 *
	 * There is deliberately no privileged actor parameter. Everything a bound function needs arrives
	 * through the one struct its own framework defines, which is what keeps the writer from having an
	 * opinion about what a "subject" is — a cue has a target, an ability has a caster, a component has
	 * neither.
	 */
	static bool HasBoundFunctionSignature(const UFunction* Func, const UScriptStruct* EventDataType)
	{
		UScriptStruct* Declared = nullptr;
		if (!FNDCBinder::GetBoundFunctionEventDataStruct(Func, Declared))
		{
			return false;
		}
		// Taking nothing fits any writer; taking a struct fits only the writer that declared it.
		return Declared == nullptr || Declared == EventDataType;
	}

	// The caller owns all reflected parameters, including const references and the return
	// value. Use property operations so nested containers and custom struct ops are honored.
	class FBoundFunctionCall
	{
	public:
		FBoundFunctionCall(const UObject* Owner, UFunction* InFunc, FConstStructView EventData)
			: Func(InFunc)
		{
			const int32 Size = Func->ParmsSize;
			const int32 Alignment = Func->GetMinAlignment();
			Parms = Size <= static_cast<int32>(sizeof(InlineParms)) && Alignment <= InlineAlignment
				? InlineParms : static_cast<uint8*>(FMemory::Malloc(Size, Alignment));
			FMemory::Memzero(Parms, Size);
			ForEachParm(Func, [this, EventData](FProperty* Prop)
			{
				Prop->InitializeValue_InContainer(Parms);
				if (!Prop->HasAnyPropertyFlags(CPF_ReturnParm) && EventData.IsValid())
				{
					const FStructProperty* Input = CastFieldChecked<FStructProperty>(Prop);
					if (Input->Struct == EventData.GetScriptStruct())
					{
						Input->CopyCompleteValue(Input->ContainerPtrToValuePtr<void>(Parms), EventData.GetMemory());
					}
				}
			});
			const_cast<UObject*>(Owner)->ProcessEvent(Func, Parms);
		}

		~FBoundFunctionCall()
		{
			ForEachParm(Func, [this](FProperty* Prop) { Prop->DestroyValue_InContainer(Parms); });
			if (Parms != InlineParms)
			{
				FMemory::Free(Parms);
			}
		}

		FBoundFunctionCall(const FBoundFunctionCall&) = delete;
		FBoundFunctionCall& operator=(const FBoundFunctionCall&) = delete;

		const FProperty* GetReturnProperty() const { return Func->GetReturnProperty(); }
		const void* GetReturnValue() const { return GetReturnProperty()->ContainerPtrToValuePtr<void>(Parms); }

	private:
		UFunction* Func;
		uint8* Parms;
		static constexpr int32 InlineAlignment = 16;
		alignas(InlineAlignment) uint8 InlineParms[512];
	};

	// Keep the return storage alive until the destination has consumed the value. Direct
	// field reads borrow event memory and never construct a reflected call.
	struct FBindingValue
	{
		const FProperty* Property = nullptr;
		const void* Address = nullptr;
		TOptional<FBoundFunctionCall> Call;

		bool ReadField(const FNDCBinder& Writer, const FNDCFieldCache& Cache, FName Path, FName Target,
			const UObject* Owner, FConstStructView Event, ENDCVariableType Type = ENDCVariableType::Unsupported, const UEnum* Enum = nullptr)
		{
			const UScriptStruct* Root = Writer.GetEventDataType();
			int32 Offset = 0;
			if (!Cache.TryGet(Root, Path, Property, Type, Enum, &Offset))
			{
				if (!FNDCBinder::ResolveFieldPath(Root, Path, Property, Offset)
					|| (Type != ENDCVariableType::Unsupported && !FNDCBinder::IsPropertyCompatibleWithVariableType(Property, Type, Enum)))
				{
					WarnOnce(Owner, Path, Target, Property
						? TEXT("the event data field's type does not match the channel variable — the row is skipped")
						: TEXT("the event data has no such field — the row is skipped"));
					Property = nullptr;
				}
				Cache.Store(Root, Path, Property, Type, Enum, Offset);
			}
			if (!Property || !Event.IsValid() || Event.GetScriptStruct() != Root)
			{
				return false;
			}
			Address = static_cast<const uint8*>(Event.GetMemory()) + Offset;
			return true;
		}

		bool ReadGetter(const FNDCBinder& Writer, const FNDCBoundFunctionCache& Cache, FName Name, FName Target,
			const UObject* Owner, FConstStructView Event, const FProperty* Field, ENDCVariableType Type = ENDCVariableType::Unsupported,
			const UEnum* Enum = nullptr)
		{
			if (!Owner)
			{
				return false;
			}
			const UClass* Class = Owner->GetClass();
			const UScriptStruct* Root = Writer.GetEventDataType();
			UFunction* Func = nullptr;
			if (!Cache.TryGet(Class, Name, Root, Type, Enum, Func, Field ? Field->GetOwnerStruct() : nullptr, Field ? Target : NAME_None))
			{
				Func = Name.IsNone() ? nullptr : Class->FindFunctionByName(Name);
				if (!(Field ? Writer.IsValidContextFieldFunction(Func, Field) : Writer.IsValidValueFunction(Func, Type, Enum)))
				{
					WarnOnce(Owner, Name, Target, Name.IsNone() ? TEXT("no function bound") : DescribeBindingFailure(Func));
					Func = nullptr;
				}
				Cache.Store(Class, Name, Root, Type, Enum, Func, Field ? Field->GetOwnerStruct() : nullptr, Field ? Target : NAME_None);
			}
			if (!Func)
			{
				return false;
			}
			Call.Emplace(Owner, Func, Event);
			Property = Call->GetReturnProperty();
			Address = Call->GetReturnValue();
			return Address != nullptr;
		}
	};

	//~ Return-value readers. IsValidValueFunction checked the return type before the call, so a
	//~ mismatch here is unreachable; leaving Out untouched keeps the binding's constant as the value
	//~ rather than dropping the write.
	static void ReadReturn(const FProperty* Prop, const void* Addr, bool& Out)
	{
		if (const FBoolProperty* BoolProp = CastField<FBoolProperty>(Prop))
		{
			Out = BoolProp->GetPropertyValue(Addr);
		}
	}

	static void ReadReturn(const FProperty* Prop, const void* Addr, int32& Out)
	{
		if (const FIntProperty* IntProp = CastField<FIntProperty>(Prop))
		{
			Out = IntProp->GetPropertyValue(Addr);
		}
	}

	static void ReadReturn(const FProperty* Prop, const void* Addr, double& Out)
	{
		if (const FDoubleProperty* DoubleProp = CastField<FDoubleProperty>(Prop))
		{
			Out = DoubleProp->GetPropertyValue(Addr);
		}
		else if (const FFloatProperty* FloatProp = CastField<FFloatProperty>(Prop))
		{
			Out = FloatProp->GetPropertyValue(Addr);
		}
	}

	static void ReadReturn(const FProperty* Prop, const void* Addr, uint8& Out)
	{
		if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
		{
			Out = (uint8)EnumProp->GetUnderlyingProperty()->GetUnsignedIntPropertyValue(Addr);
		}
		else if (const FByteProperty* ByteProp = CastField<FByteProperty>(Prop))
		{
			Out = ByteProp->GetPropertyValue(Addr);
		}
	}

	/** Struct returns; a child struct (FNiagaraPosition for FVector) is sliced to the wanted type. */
	template <typename StructType>
	static void ReadReturn(const FProperty* Prop, const void* Addr, StructType& Out)
	{
		const FStructProperty* StructProp = CastField<FStructProperty>(Prop);
		if (StructProp && StructProp->Struct && StructProp->Struct->IsChildOf(TBaseStructure<StructType>::Get()))
		{
			Out = *static_cast<const StructType*>(Addr);
		}
	}

	/**
	 * Whether a member is one a binding may name at all, before anything asks about its type.
	 *
	 * Editor-only and deprecated members are refused because a row bound to one passes every test in
	 * the editor and then reads a member that is not in a cooked build.
	 *
	 * A static array is refused because its name does not say which element. `FVector Values[4]` is
	 * one FStructProperty of FVector as far as every type test here is concerned, and both the offset
	 * a path resolves to and the value a store reads are element zero — an answer nobody asked for,
	 * arrived at silently, on a row that looks exactly like a correct one. Binding element zero on
	 * purpose is a getter away and says so; this is the one that cannot.
	 */
	static bool IsBindableMember(const FProperty* Prop)
	{
		return Prop
			&& !Prop->HasAnyPropertyFlags(CPF_EditorOnly | CPF_Deprecated)
			&& Prop->ArrayDim <= 1;
	}

	/** The enum a property is of, whether it is stored as an FEnumProperty or a legacy enum-typed byte. */
	static const UEnum* GetPropertyEnum(const FProperty* Prop)
	{
		if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
		{
			return EnumProp->GetEnum();
		}
		if (const FByteProperty* ByteProp = CastField<FByteProperty>(Prop))
		{
			return ByteProp->Enum;
		}
		return nullptr;
	}

	enum class EFieldResult { Incompatible, Compatible, Null, Unresolved };

	// A check passes no addresses. A write performs the same compatibility checks before
	// reading the source, so only a valid object binding can decline a required field.
	static EFieldResult AssignReturnToField(const FProperty* ReturnProp, const void* ReturnAddr, const FProperty* Field, void* Dest)
	{
		// Both ends, and here rather than in a check beside it: this function is the store as well as
		// the question, so a member it would read or write element zero of is refused where the write
		// itself would have done it, and the refusal is the one the row already reports.
		if (!IsBindableMember(ReturnProp) || !IsBindableMember(Field))
		{
			return EFieldResult::Incompatible;
		}
		const bool bApply = (ReturnAddr != nullptr && Dest != nullptr);

		if (const FObjectPropertyBase* FieldObj = CastField<FObjectPropertyBase>(Field))
		{
			const FObjectPropertyBase* ReturnObj = CastField<FObjectPropertyBase>(ReturnProp);
			if (!ReturnObj || !ReturnObj->PropertyClass || !FieldObj->PropertyClass
				|| !ReturnObj->PropertyClass->IsChildOf(FieldObj->PropertyClass))
			{
				return EFieldResult::Incompatible;
			}
			if (bApply)
			{
				UObject* Value = nullptr;
				if (const FSoftObjectProperty* SoftProp = CastField<FSoftObjectProperty>(ReturnProp))
				{
					const FSoftObjectPtr Reference = SoftProp->GetPropertyValue(ReturnAddr);
					if (Reference.IsNull())
					{
						return EFieldResult::Null;
					}
					if (const FSoftObjectProperty* SoftTarget = CastField<FSoftObjectProperty>(Field))
					{
						SoftTarget->SetPropertyValue(Dest, Reference);
						return EFieldResult::Compatible;
					}
					Value = Reference.Get();
					if (!Value)
					{
						return EFieldResult::Unresolved;
					}
				}
				else
				{
					Value = ReturnObj->GetObjectPropertyValue(ReturnAddr);
				}
				if (!Value)
				{
					return EFieldResult::Null;
				}
				FieldObj->SetObjectPropertyValue(Dest, Value);
			}
			return EFieldResult::Compatible;
		}

		if (const FStructProperty* FieldStruct = CastField<FStructProperty>(Field))
		{
			const FStructProperty* ReturnStruct = CastField<FStructProperty>(ReturnProp);
			if (!ReturnStruct || !ReturnStruct->Struct || !FieldStruct->Struct
				|| !ReturnStruct->Struct->IsChildOf(FieldStruct->Struct))
			{
				return EFieldResult::Incompatible;
			}
			if (bApply)
			{
				// The field's own struct ops over the child's leading bytes. A child struct begins with
				// its parent's layout, so this is the slice FNiagaraPosition -> FVector needs.
				FieldStruct->Struct->CopyScriptStruct(Dest, ReturnAddr);
			}
			return EFieldResult::Compatible;
		}

		if (const FBoolProperty* FieldBool = CastField<FBoolProperty>(Field))
		{
			const FBoolProperty* ReturnBool = CastField<FBoolProperty>(ReturnProp);
			if (!ReturnBool)
			{
				return EFieldResult::Incompatible;
			}
			if (bApply)
			{
				// SetPropertyValue rather than a raw store: a context's flags are bitfields
				// (uint32 bSomething : 1) and only the property knows which bit of the byte it owns.
				FieldBool->SetPropertyValue(Dest, ReturnBool->GetPropertyValue(ReturnAddr));
			}
			return EFieldResult::Compatible;
		}

		// Enums before the general numeric case: an enum field is driven by its own enum, never by
		// whatever integer happens to fit in it.
		if (const UEnum* FieldEnum = GetPropertyEnum(Field))
		{
			if (GetPropertyEnum(ReturnProp) != FieldEnum)
			{
				return EFieldResult::Incompatible;
			}
			// Both sides may be either storage form, so go through the numeric property underneath.
			const FNumericProperty* FieldNum = CastField<FEnumProperty>(Field)
				? CastField<FEnumProperty>(Field)->GetUnderlyingProperty()
				: CastField<FNumericProperty>(Field);
			const FNumericProperty* ReturnNum = CastField<FEnumProperty>(ReturnProp)
				? CastField<FEnumProperty>(ReturnProp)->GetUnderlyingProperty()
				: CastField<FNumericProperty>(ReturnProp);
			if (!FieldNum || !ReturnNum)
			{
				return EFieldResult::Incompatible;
			}
			if (bApply)
			{
				FieldNum->SetIntPropertyValue(Dest, ReturnNum->GetSignedIntPropertyValue(ReturnAddr));
			}
			return EFieldResult::Compatible;
		}

		if (const FNumericProperty* FieldNum = CastField<FNumericProperty>(Field))
		{
			const FNumericProperty* ReturnNum = CastField<FNumericProperty>(ReturnProp);
			if (!ReturnNum || ReturnNum->IsFloatingPoint() != FieldNum->IsFloatingPoint())
			{
				return EFieldResult::Incompatible;
			}
			if (bApply)
			{
				if (FieldNum->IsFloatingPoint())
				{
					// float and double are interchangeable on purpose: a Blueprint "float" is a double
					// and a C++ one usually is not, which is not a distinction an author made.
					FieldNum->SetFloatingPointPropertyValue(Dest, ReturnNum->GetFloatingPointPropertyValue(ReturnAddr));
				}
				else
				{
					FieldNum->SetIntPropertyValue(Dest, ReturnNum->GetSignedIntPropertyValue(ReturnAddr));
				}
			}
			return EFieldResult::Compatible;
		}

		// Everything else — names, strings, text, containers — on identical types only. SameType is
		// the engine's own answer to "would this assignment be well formed", inner types included.
		if (ReturnProp->SameType(Field))
		{
			if (bApply)
			{
				Field->CopyCompleteValue(Dest, ReturnAddr);
			}
			return EFieldResult::Compatible;
		}
		return EFieldResult::Incompatible;
	}
}

FNDCContextBinding FNDCContextBinding::Make(FName InFieldName, FName InFunction, bool bInRequired)
{
	FNDCContextBinding Binding;
	Binding.FieldName = InFieldName;
	Binding.Source = ENDCValueSource::Function;
	Binding.BoundFunction = InFunction;
	Binding.bRequired = bInRequired;
	return Binding;
}

FNDCContextBinding FNDCContextBinding::MakeFromEventData(FName InFieldName, FName InEventDataField, bool bInRequired)
{
	FNDCContextBinding Binding;
	Binding.FieldName = InFieldName;
	Binding.Source = ENDCValueSource::EventData;
	Binding.BoundEventDataField = InEventDataField;
	Binding.bRequired = bInRequired;
	return Binding;
}

bool FNDCVariableBinding::IsBound() const
{
	// Which of the two names is live is the source's to say, and the panel keeps them apart so a row
	// switched from a function to a field and back does not forget either. Read the same way here.
	switch (Source)
	{
	case ENDCValueSource::Function:  return !BoundFunction.IsNone();
	case ENDCValueSource::EventData: return !BoundEventDataField.IsNone();
	default:                         return false;
	}
}

bool FNDCVariableBinding::HasAuthoredConstant() const
{
	// Field for field with the switch in WriteBinding, and deliberately so: the question is whether
	// this row would put something different in the channel than an untouched one, so reading a field
	// the write does not read would be answering about nothing. SpawnInfo and ID have no constant
	// editor — an unbound row of either writes nothing at all — so neither can hold anything authored.
	const FNDCVariableBinding Fresh;
	switch (Type)
	{
	case ENDCVariableType::Bool:        return BoolValue != Fresh.BoolValue;
	case ENDCVariableType::Int32:       return IntValue != Fresh.IntValue;
	case ENDCVariableType::Float:       return FloatValue != Fresh.FloatValue;
	case ENDCVariableType::Vector2D:    return Vector2DValue != Fresh.Vector2DValue;
	case ENDCVariableType::Vector:      return VectorValue != Fresh.VectorValue;
	case ENDCVariableType::Vector4:     return Vector4Value != Fresh.Vector4Value;
	case ENDCVariableType::Quat:        return QuatValue != Fresh.QuatValue;
	case ENDCVariableType::LinearColor: return ColorValue != Fresh.ColorValue;
	case ENDCVariableType::Position:    return VectorValue != Fresh.VectorValue;
	case ENDCVariableType::Enum:        return EnumValue != Fresh.EnumValue;
	default:                            return false;
	}
}

bool FNDCVariableBinding::HasAuthoredContent() const
{
	return IsBound() || HasAuthoredConstant();
}

FNDCVariableBinding FNDCVariableBinding::MakeFunctionBinding(FName InVarName, ENDCVariableType InType, FName InFunction, UEnum* InEnumDef)
{
	FNDCVariableBinding Binding;
	Binding.VarName = InVarName;
	Binding.Type = InType;
	Binding.Source = ENDCValueSource::Function;
	Binding.BoundFunction = InFunction;
	Binding.EnumDef = InEnumDef;
	return Binding;
}

FNDCVariableBinding FNDCVariableBinding::MakeEventDataBinding(FName InVarName, ENDCVariableType InType, FName InEventDataField, UEnum* InEnumDef)
{
	FNDCVariableBinding Binding;
	Binding.VarName = InVarName;
	Binding.Type = InType;
	Binding.Source = ENDCValueSource::EventData;
	Binding.BoundEventDataField = InEventDataField;
	Binding.EnumDef = InEnumDef;
	return Binding;
}

FNiagaraTypeDefinition FNDCVariableBinding::NiagaraTypeFromVariableType(ENDCVariableType Type)
{
	switch (Type)
	{
	case ENDCVariableType::Bool:        return FNiagaraTypeDefinition::GetBoolDef();
	case ENDCVariableType::Int32:       return FNiagaraTypeDefinition::GetIntDef();
	case ENDCVariableType::Enum:        return FNiagaraTypeDefinition::GetIntDef();
	case ENDCVariableType::Float:       return FNiagaraTypeHelper::GetDoubleDef();
	case ENDCVariableType::Vector2D:    return FNiagaraTypeHelper::GetVector2DDef();
	case ENDCVariableType::Vector:      return FNiagaraTypeHelper::GetVectorDef();
	case ENDCVariableType::Vector4:     return FNiagaraTypeHelper::GetVector4Def();
	case ENDCVariableType::Quat:        return FNiagaraTypeHelper::GetQuatDef();
	case ENDCVariableType::LinearColor: return FNiagaraTypeDefinition::GetColorDef();
	case ENDCVariableType::Position:    return FNiagaraTypeDefinition::GetPositionDef();
	case ENDCVariableType::SpawnInfo:   return FNiagaraTypeDefinition(FNiagaraSpawnInfo::StaticStruct());
	case ENDCVariableType::ID:          return FNiagaraTypeDefinition::GetIDDef();
	default:                         return FNiagaraTypeDefinition();
	}
}
ENDCVariableType FNDCVariableBinding::VariableTypeFromNiagaraType(const FNiagaraTypeDefinition& TypeDef)
{
	if (TypeDef == FNiagaraTypeDefinition::GetBoolDef())     { return ENDCVariableType::Bool; }
	if (TypeDef == FNiagaraTypeDefinition::GetIntDef())      { return ENDCVariableType::Int32; }
	if (TypeDef == FNiagaraTypeDefinition::GetFloatDef())    { return ENDCVariableType::Float; }
	// Editor-created "float" variables are doubles (FNiagaraTypeHelper::GetTypeDef<float>() -> DoubleDef).
	if (TypeDef == FNiagaraTypeHelper::GetDoubleDef())       { return ENDCVariableType::Float; }
	if (TypeDef == FNiagaraTypeDefinition::GetVec2Def())     { return ENDCVariableType::Vector2D; }
	if (TypeDef == FNiagaraTypeDefinition::GetVec3Def())     { return ENDCVariableType::Vector; }
	if (TypeDef == FNiagaraTypeDefinition::GetVec4Def())     { return ENDCVariableType::Vector4; }
	if (TypeDef == FNiagaraTypeDefinition::GetQuatDef())     { return ENDCVariableType::Quat; }
	if (TypeDef == FNiagaraTypeDefinition::GetColorDef())    { return ENDCVariableType::LinearColor; }
	if (TypeDef == FNiagaraTypeDefinition::GetPositionDef()) { return ENDCVariableType::Position; }
	if (TypeDef == FNiagaraTypeDefinition::GetIDDef())       { return ENDCVariableType::ID; }
	if (TypeDef.IsEnum())                                    { return ENDCVariableType::Enum; }

	// Not fallbacks in practice — this is where a real channel variable is matched. A data channel
	// normalizes its variables to the LWC types on the way in (FNiagaraDataChannelVariable::
	// ToDataChannelType maps Vec3 -> FVector, Float -> double, and so on), and those defs wrap the
	// plain CoreUObject structs, so it is the struct that identifies them. The builtin comparisons
	// above stay for a caller passing a type def straight from Niagara rather than from a channel.
	if (const UScriptStruct* Struct = Cast<UScriptStruct>(TypeDef.GetStruct()))
	{
		if (Struct == TBaseStructure<FVector>::Get())      { return ENDCVariableType::Vector; }
		if (Struct == TBaseStructure<FVector2D>::Get())    { return ENDCVariableType::Vector2D; }
		if (Struct == TBaseStructure<FVector4>::Get())     { return ENDCVariableType::Vector4; }
		if (Struct == TBaseStructure<FQuat>::Get())        { return ENDCVariableType::Quat; }
		if (Struct == TBaseStructure<FLinearColor>::Get()) { return ENDCVariableType::LinearColor; }
		if (Struct == FNiagaraPosition::StaticStruct())    { return ENDCVariableType::Position; }
		if (Struct == FNiagaraBool::StaticStruct())        { return ENDCVariableType::Bool; }
		if (Struct == FNiagaraInt32::StaticStruct())       { return ENDCVariableType::Int32; }
		if (Struct == FNiagaraSpawnInfo::StaticStruct())   { return ENDCVariableType::SpawnInfo; }
		if (Struct == FNiagaraID::StaticStruct())          { return ENDCVariableType::ID; }
	}
	return ENDCVariableType::Unsupported;
}

FNDCVariableTarget FNDCVariableTarget::FromVariable(FName InName, const FNiagaraTypeDefinition& Definition)
{
	const ENDCVariableType Kind = FNDCVariableBinding::VariableTypeFromNiagaraType(Definition);
	return { InName, Kind, Kind == ENDCVariableType::Enum ? Definition.GetEnum() : nullptr };
}

bool FNDCVariableTarget::Matches(const FNDCVariableBinding& Row) const
{
	return Name == Row.VarName && Type == Row.Type && Enum == Row.EnumDef;
}

bool FNDCVariableTarget::Find(const UNiagaraDataChannel* Channel, const FNDCVariableBinding& Row, FNDCVariableTarget& OutTarget)
{
	OutTarget = {};
	if (Channel)
	{
		for (const FNiagaraDataChannelVariable& Var : Channel->GetVariables())
		{
			if (Var.IsValid() && Var.GetName() == Row.VarName)
			{
				OutTarget = FromVariable(Var.GetName(), Var.GetType());
				if (OutTarget.Matches(Row))
				{
					return true;
				}
			}
		}
	}
	return false;
}

ENDCBindingRejection FNDCBinder::GetBindingRejection(const UFunction* Func)
{
	if (!Func)
	{
		return ENDCBindingRejection::Missing;
	}

	// FUNC_Delegate: a delegate signature is a UFunction living on the class and is findable by name,
	//   but has no body — ProcessEvent returns before touching the parameter block, so the binding
	//   would quietly write a default-constructed value forever.
	// FUNC_EditorOnly: gone from a cooked build. The binding works through all of editor testing and
	//   then resolves to nothing in a packaged game, which is the worst moment to find out.
	// FUNC_Net: ProcessEvent routes a replicated function through GetFunctionCallspace, so calling one
	//   would send an RPC per write and might not run the body locally at all. UHT will not let a
	//   replicated function have a return value, so this is unreachable from a UHT-declared class and
	//   is here for names that reach a binding from somewhere else — the check is one masked AND.
	static constexpr EFunctionFlags UnbindableFlags = FUNC_Delegate | FUNC_EditorOnly | FUNC_Net;
	if (Func->HasAnyFunctionFlags(UnbindableFlags))
	{
		return Func->HasAnyFunctionFlags(FUNC_Delegate)   ? ENDCBindingRejection::DelegateSignature
			 : Func->HasAnyFunctionFlags(FUNC_EditorOnly) ? ENDCBindingRejection::EditorOnly
			 :                                              ENDCBindingRejection::Networked;
	}

	// The rule that keeps a value binding a read. A cue notify executes on its CDO —
	// GameplayCueNotify_Burst and _Static are not instanced — so a bound function that writes to a
	// member would be mutating state shared by every use of that cue in the game, from inside what
	// reads like a getter. This is the same test the engine applies to a read binding in
	// SPropertyBinding::ForEachBindableFunction.
	//
	// No exception to this any more. The one that used to exist was the whole-context binding, which
	// was handed a context to fill and so could not be pure; per-field rows return values instead,
	// which is what let it go. Every binding the writer has is now a read.
	//
	// Worth knowing how much this actually enforces. A const C++ method is checked by the compiler, and
	// a Blueprint pure graph cannot hold a Set node. But a Blueprint override of a const native event
	// inherits FUNC_Const through FUNC_FuncInherit (KismetCompiler.cpp, where the override's flags are
	// masked from the overridden function) while its own graph does have exec pins, and nothing checks
	// what it writes. So this keeps an obviously mutating function out of a binding; it is not a
	// guarantee that a bound function cannot mutate.
	if (!Func->HasAnyFunctionFlags(FUNC_Const | FUNC_BlueprintPure))
	{
		return ENDCBindingRejection::NotPure;
	}

	return ENDCBindingRejection::None;
}

const TCHAR* FNDCBinder::DescribeRejection(ENDCBindingRejection Rejection)
{
	switch (Rejection)
	{
	case ENDCBindingRejection::Missing:           return TEXT("no function of that name on the owning class");
	case ENDCBindingRejection::Networked:         return TEXT("the function is replicated — a binding must not send an RPC per write");
	case ENDCBindingRejection::EditorOnly:        return TEXT("the function is editor-only and would not exist in a cooked build");
	case ENDCBindingRejection::DelegateSignature: return TEXT("that is a delegate signature, not a callable function");
	case ENDCBindingRejection::NotPure:           return TEXT("the function is neither const nor Blueprint-pure — a binding must not mutate its owner");
	default:                                      return TEXT("");
	}
}

bool FNDCBinder::IsPropertyCompatibleWithVariableType(const FProperty* Prop, ENDCVariableType Type, const UEnum* WantedEnum)
{
	// Asked before the type: the bind menu offers members straight out of the event data struct
	// without going through ResolveFieldPath, so this is where a static array would otherwise be
	// offered as though it were the single value it is not.
	if (!NDCBinderPrivate::IsBindableMember(Prop) || Type == ENDCVariableType::Unsupported)
	{
		return false;
	}

	switch (Type)
	{
	case ENDCVariableType::Bool:
		return Prop->IsA(FBoolProperty::StaticClass());
	case ENDCVariableType::Int32:
		return Prop->IsA(FIntProperty::StaticClass());
	case ENDCVariableType::Float:
		// Blueprint floats are double since UE5; accept both.
		return Prop->IsA(FDoubleProperty::StaticClass()) || Prop->IsA(FFloatProperty::StaticClass());
	case ENDCVariableType::Enum:
		{
			if (!Prop->IsA(FEnumProperty::StaticClass()) && !Prop->IsA(FByteProperty::StaticClass()))
			{
				return false;
			}
			// A property that names an enum has to name this row's one. A property that names none —
			// a bare uint8 — is taken at its word: see the header for why this is looser than the
			// context-field rule and meant to be.
			const UEnum* PropEnum = NDCBinderPrivate::GetPropertyEnum(Prop);
			return !WantedEnum || !PropEnum || PropEnum == WantedEnum;
		}
	case ENDCVariableType::Vector2D:
	case ENDCVariableType::Vector:
	case ENDCVariableType::Vector4:
	case ENDCVariableType::Quat:
	case ENDCVariableType::LinearColor:
	case ENDCVariableType::Position:
	case ENDCVariableType::SpawnInfo:
	case ENDCVariableType::ID:
		{
			const FStructProperty* StructProp = CastField<FStructProperty>(Prop);
			if (!StructProp || !StructProp->Struct)
			{
				return false;
			}
			const UScriptStruct* Wanted =
				Type == ENDCVariableType::Vector2D    ? TBaseStructure<FVector2D>::Get() :
				Type == ENDCVariableType::Vector4     ? TBaseStructure<FVector4>::Get() :
				Type == ENDCVariableType::Quat        ? TBaseStructure<FQuat>::Get() :
				Type == ENDCVariableType::LinearColor ? TBaseStructure<FLinearColor>::Get() :
				Type == ENDCVariableType::SpawnInfo   ? FNiagaraSpawnInfo::StaticStruct() :
				Type == ENDCVariableType::ID          ? FNiagaraID::StaticStruct() :
				TBaseStructure<FVector>::Get();

			// A child struct counts, because reading one already works: ReadReturn slices it to the
			// wanted type, and a child begins with its parent's layout. This used to be allowed for
			// Position alone, on the grounds that FNiagaraPosition is an empty FVector child — but so
			// are FVector_NetQuantize10 and FVector_NetQuantizeNormal, which is what a GameplayCue's
			// Location and Normal actually are. Refusing those while the reader handles them fine was
			// the check being stricter than the write it is supposed to describe.
			return StructProp->Struct->IsChildOf(Wanted);
		}
	default:
		return false;
	}
}

void FNDCBinder::ForEachEventDataField(TFunctionRef<void(FProperty&)> Body) const
{
	if (!EventDataType)
	{
		return;
	}
	for (TFieldIterator<FProperty> It(EventDataType); It; ++It)
	{
		// Everything a binding may name; see IsBindableMember for what that rules out and why.
		// Nothing else is refused — reading a struct member calls nothing and mutates nothing, so
		// none of the reasons a function is refused apply here.
		if (NDCBinderPrivate::IsBindableMember(*It))
		{
			Body(**It);
		}
	}
}

bool FNDCBinder::ResolveFieldPath(const UStruct* Root, FName FieldPath, const FProperty*& OutLeaf, int32& OutOffset)
{
	OutLeaf = nullptr;
	OutOffset = 0;
	if (!Root || FieldPath.IsNone())
	{
		return false;
	}

	// A stack buffer rather than an FString: this runs once per row per struct, but a heap allocation
	// to read a name the caller already had is not something to leave on any path.
	TStringBuilder<128> PathText;
	FieldPath.AppendString(PathText);
	FStringView Remaining = PathText.ToView();

	const UStruct* Owner = Root;
	const FProperty* Leaf = nullptr;
	int32 Offset = 0;

	for (int32 Depth = 0; !Remaining.IsEmpty(); ++Depth)
	{
		// Out of depth, or the previous segment was not a struct and there is nothing to look inside.
		if (Depth >= MaxFieldPathDepth || !Owner)
		{
			return false;
		}

		int32 Dot = INDEX_NONE;
		const bool bHasDot = Remaining.FindChar(TEXT('.'), Dot);
		const FStringView Segment = bHasDot ? Remaining.Left(Dot) : Remaining;
		Remaining = bHasDot ? Remaining.RightChop(Dot + 1) : FStringView();
		// A dot promises another segment. Without this, a trailing dot resolves to the segment before
		// it and a path names something it does not say.
		if (Segment.IsEmpty() || (bHasDot && Remaining.IsEmpty()))
		{
			return false;
		}

		// A path with no dot in it is the name the row already holds, and building an FName from its own
		// characters would be a hash and a name-table probe to arrive back at it. Every binding written
		// before paths existed is this case.
		//
		// For the rest, FNAME_Find rather than FNAME_Add: a segment that names nothing is a broken path,
		// and it must not leave an entry in the name table behind for having been typed once.
		const FName SegmentName = (Depth == 0 && !bHasDot)
			? FieldPath
			: FName(Segment.Len(), Segment.GetData(), FNAME_Find);
		const FProperty* Found = nullptr;
		for (TFieldIterator<FProperty> It(Owner); It; ++It)
		{
			// The same rule ForEachEventDataField offers by, applied at every segment rather than only
			// at the leaf: a path THROUGH an editor-only member resolves here and reads nothing in a
			// cooked build, and one through a static array resolves to element zero of it.
			if (It->GetFName() == SegmentName && NDCBinderPrivate::IsBindableMember(*It))
			{
				Found = *It;
				break;
			}
		}
		if (!Found)
		{
			return false;
		}

		Offset += Found->GetOffset_ForInternal();
		Leaf = Found;
		const FStructProperty* StructProp = CastField<FStructProperty>(Found);
		Owner = StructProp ? StructProp->Struct : nullptr;
	}

	if (!Leaf)
	{
		return false;
	}
	OutLeaf = Leaf;
	OutOffset = Offset;
	return true;
}

const FProperty* FNDCBinder::FindEventDataField(FName FieldPath) const
{
	const FProperty* Leaf = nullptr;
	int32 UnusedOffset = 0;
	if (ResolveFieldPath(EventDataType, FieldPath, Leaf, UnusedOffset))
	{
		return Leaf;
	}
	return nullptr;
}

void FNDCBinder::ResetBindingWarnings()
{
	using namespace NDCBinderPrivate;

	FScopeLock Lock(&WarnedLock);
	Warned.Reset();
}

ENDCEventDataPassing FNDCBinder::GetEventDataPassing(const FProperty* Parm)
{
	if (!Parm)
	{
		return ENDCEventDataPassing::ByValue;
	}
	// Both flags describe reference parameters in compiled Blueprint and native signatures.
	if (!Parm->HasAnyPropertyFlags(CPF_OutParm | CPF_ReferenceParm))
	{
		return ENDCEventDataPassing::ByValue;
	}
	return Parm->HasAllPropertyFlags(CPF_ConstParm)
		? ENDCEventDataPassing::ByConstReference
		: ENDCEventDataPassing::ByMutableReference;
}

bool FNDCBinder::GetBoundFunctionEventDataStruct(const UFunction* Func, UScriptStruct*& OutEventDataStruct)
{
	if (!Func)
	{
		return false;
	}

	UScriptStruct* Declared = nullptr;
	int32 ParamIndex = 0;
	bool bShaped = true;
	NDCBinderPrivate::ForEachParm(Func, [&Declared, &ParamIndex, &bShaped](const FProperty* Prop)
	{
		if (!bShaped || Prop->HasAnyPropertyFlags(CPF_ReturnParm))
		{
			return;
		}
		if (ParamIndex++ == 0)
		{
			const FStructProperty* StructProp = CastField<FStructProperty>(Prop);
			// Getters are read-only. A mutable reference would promise write-back.
			const bool bMutableReference =
				GetEventDataPassing(Prop) == ENDCEventDataPassing::ByMutableReference;
			bShaped = StructProp != nullptr && !bMutableReference;
			Declared = bShaped ? StructProp->Struct : nullptr;
		}
		else
		{
			bShaped = false;
		}
	});

	if (!bShaped)
	{
		return false;
	}
	OutEventDataStruct = Declared;
	return true;
}

bool FNDCBinder::IsValidValueFunction(const UFunction* Func, ENDCVariableType Type, const UEnum* WantedEnum) const
{
	if (GetBindingRejection(Func) != ENDCBindingRejection::None)
	{
		return false;
	}
	if (!IsPropertyCompatibleWithVariableType(Func->GetReturnProperty(), Type, WantedEnum))
	{
		return false;
	}
	return NDCBinderPrivate::HasBoundFunctionSignature(Func, EventDataType);
}

void FNDCBinder::InitEventDataType(UScriptStruct* InType)
{
	// Only from the owning object's constructor. Everything a row means is stated against this type,
	// so changing it later moves the contract without moving a single row — and the panel, the
	// validator and every cached resolve go on answering for the type that used to be declared.
	//
	// A writer that no object owns is a different case and has its own entry point; see the header.
	ensureMsgf(FUObjectThreadContext::Get().IsInConstructor > 0,
		TEXT("NDCBinder: InitEventDataType outside a constructor. A writer on a live object keeps the type it was declared with; a standalone one uses SetEventDataTypeUnchecked."));

	EventDataType = InType;
}

void FNDCBinder::InitBindings(TArray<FNDCVariableBinding> InRows)
{
	// Only from the owning object's constructor, for the reason InitEventDataType gives: the caches
	// under these rows are keyed on what a row says, and replacing rows on a live object leaves them
	// holding answers resolved against names that are no longer there.
	ensureMsgf(FUObjectThreadContext::Get().IsInConstructor > 0,
		TEXT("NDCBinder: InitBindings outside a constructor. Rows on a live object are authored data; a standalone writer uses GetMutableBindingsUnchecked."));

	Bindings = MoveTemp(InRows);
}

void FNDCBinder::InitContextBindings(TArray<FNDCContextBinding> InRows)
{
	ensureMsgf(FUObjectThreadContext::Get().IsInConstructor > 0,
		TEXT("NDCBinder: InitContextBindings outside a constructor. Rows on a live object are authored data; a standalone writer uses GetMutableContextBindingsUnchecked."));

	ContextBindings = MoveTemp(InRows);
}

UNiagaraDataChannel* FNDCBinder::GetChannel() const
{
	return DataChannel ? DataChannel->Get() : nullptr;
}


void FNDCBinder::ForEachContextInputField(const UScriptStruct* ContextType, TFunctionRef<void(FProperty&)> Body)
{
#if WITH_EDITORONLY_DATA
	if (!ContextType || !ContextType->IsChildOf(FNDCAccessContextBase::StaticStruct()))
	{
		return;
	}

	// Supers first, so a panel built from this reads base-to-derived the way the struct does. A plain
	// TFieldIterator walks the most-derived struct first, which would put OwningComponent — the field
	// most contexts are actually about — at the bottom of the list.
	TArray<const UStruct*, TInlineAllocator<4>> Chain;
	for (const UStruct* Struct = ContextType; Struct; Struct = Struct->GetSuperStruct())
	{
		Chain.Add(Struct);
	}
	for (int32 Index = Chain.Num() - 1; Index >= 0; --Index)
	{
		for (TFieldIterator<FProperty> It(Chain[Index], EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			// Niagara's own marker for "this is input to the lookup". Everything else on a context is
			// its answer back to the caller — SpawnedSystems and friends — and writing those would be
			// talking over the channel.
			if (It->HasMetaData(TEXT("NDCAccessContextInput")))
			{
				Body(**It);
			}
		}
	}
#endif
}

#if WITH_EDITOR
FName FNDCBinder::ResolveContextFieldEnableFlag(const UScriptStruct* ContextType, const FProperty* Field)
{
	if (!ContextType || !Field)
	{
		return NAME_None;
	}

	const FString Condition = Field->GetMetaData(TEXT("EditCondition")).TrimStartAndEnd();
	if (Condition.IsEmpty() || !Field->HasAnyPropertyFlags(CPF_Edit) || Field->HasAnyPropertyFlags(CPF_Transient))
	{
		return NAME_None;
	}
	const FBoolProperty* Flag = FindFProperty<FBoolProperty>(ContextType, FName(*Condition, FNAME_Find));
	return Flag && Flag != Field && !Flag->HasAnyPropertyFlags(CPF_Transient)
		&& Flag->HasMetaData(TEXT("NDCAccessContextInput")) ? Flag->GetFName() : NAME_None;
}
#endif // WITH_EDITOR

const UScriptStruct* FNDCBinder::GetContextType() const
{
	const UNiagaraDataChannel* Channel = GetChannel();
	return Channel ? Channel->GetAccessContextType().Get() : nullptr;
}

const FNDCContextBinding* FNDCBinder::FindContextBinding(FName FieldName) const
{
	return ContextBindings.FindByPredicate(
		[FieldName](const FNDCContextBinding& Binding) { return Binding.FieldName == FieldName; });
}

bool FNDCBinder::CanContextFieldBeRequired(const FProperty* Field)
{
	// Only an object reference has a value that means "there wasn't one". A zero vector is a location
	// and false is a flag, so offering the checkbox there would promise something it cannot deliver.
	return Field && Field->IsA(FObjectPropertyBase::StaticClass());
}

bool FNDCBinder::CanAssignPropertyToField(const FProperty* Source, const FProperty* Field)
{
	// Check only — no addresses, so nothing is written.
	return NDCBinderPrivate::AssignReturnToField(Source, nullptr, Field, nullptr) == NDCBinderPrivate::EFieldResult::Compatible;
}

void FNDCBinder::GetFieldAllowedClasses(const FProperty* Field, TArray<const UClass*>& OutClasses)
{
	OutClasses.Reset();
#if WITH_EDITORONLY_DATA
	static const FName AllowedClassesName(TEXT("AllowedClasses"));
	if (!CastField<FObjectPropertyBase>(Field) || !Field->HasMetaData(AllowedClassesName))
	{
		return;
	}

	TArray<FString> Names;
	Field->GetMetaData(AllowedClassesName).ParseIntoArray(Names, TEXT(","), /*InCullEmpty=*/ true);
	for (FString& Name : Names)
	{
		Name.TrimStartAndEndInline();
		// Entries are written as paths (/Script/Niagara.NiagaraSystem) but short names are legal too,
		// and an entry naming a class that no longer exists simply drops out — see the caller, which
		// treats "nothing resolved" as "no restriction" rather than as "nothing is allowed".
		//
		// Which is why the load matters rather than being a nicety: a named class that is merely not
		// loaded yet would drop out the same way an absent one does, and a restriction that loses all
		// of its entries does not narrow to nothing, it WIDENS to everything. The engine's own reader
		// of this metadata (PropertyCustomizationHelpers::GetClassesFromMetadataString) falls back the
		// same way; it cannot be called from here, since it lives in an editor module this runtime one
		// must not depend on.
		const UClass* Allowed = UClass::TryFindTypeSlow<UClass>(Name, EFindFirstObjectOptions::None);
		if (!Allowed)
		{
			Allowed = LoadObject<UClass>(nullptr, *Name);
		}
		if (Allowed)
		{
			OutClasses.Add(Allowed);
		}
	}
#endif
}

bool FNDCBinder::IsSourceAllowedByFieldClasses(const FProperty* Source, const FProperty* Field)
{
	TArray<const UClass*> Allowed;
	GetFieldAllowedClasses(Field, Allowed);
	if (Allowed.IsEmpty())
	{
		// Either the field says nothing about which classes it wants, or every class it named has since
		// gone. Neither is a reason to forbid everything: a restriction nobody can read is not one.
		return true;
	}

	const FObjectPropertyBase* SourceObj = CastField<FObjectPropertyBase>(Source);
	if (!SourceObj || !SourceObj->PropertyClass)
	{
		return false;
	}
	for (const UClass* AllowedClass : Allowed)
	{
		if (SourceObj->PropertyClass->IsChildOf(AllowedClass))
		{
			return true;
		}
	}
	return false;
}

bool FNDCBinder::IsValidContextFieldFunction(const UFunction* Func, const FProperty* Field) const
{
	if (GetBindingRejection(Func) != ENDCBindingRejection::None || !Field)
	{
		return false;
	}
	return CanAssignPropertyToField(Func->GetReturnProperty(), Field)
		&& NDCBinderPrivate::HasBoundFunctionSignature(Func, EventDataType);
}

bool FNDCBinder::ApplyContextBinding(const FNDCContextBinding& Binding, FNDCAccessContextInst& Context, const UObject* FunctionOwner, FConstStructView EventData) const
{
	using namespace NDCBinderPrivate;

	const UScriptStruct* ContextType = Context.GetScriptStruct();
	void* ContextMemory = Context.AccessContext.GetMutableMemory();
	if (!ContextType || !ContextMemory)
	{
		return true;
	}
	const bool bFromEventData = (Binding.Source == ENDCValueSource::EventData);
	const FName BoundName = bFromEventData ? Binding.BoundEventDataField : Binding.BoundFunction;

	// Resolved once per context type rather than once per write. FindPropertyByName walks the struct's
	// property list comparing FNames, and this row's name and struct are both fixed.
	const FProperty* Field = nullptr;
	if (!Binding.FieldCache.TryGet(ContextType, Binding.FieldName, Field))
	{
		Field = ContextType->FindPropertyByName(Binding.FieldName);
		Binding.FieldCache.Store(ContextType, Binding.FieldName, Field);
	}
	if (!Field)
	{
		// A row left over from a different context type. Kept rather than deleted, like a payload row
		// for a departed channel variable, and skipped with one line saying so.
		WarnOnce(FunctionOwner, BoundName, Binding.FieldName,
			TEXT("the access context has no such field — the row is skipped"));
		return true;
	}

	if (Binding.Source == ENDCValueSource::Constant)
	{
		const FBoolProperty* Bool = CastField<FBoolProperty>(Field);
		if (Bool && Field->HasAnyPropertyFlags(CPF_Transient))
		{
			Bool->SetPropertyValue_InContainer(ContextMemory, Binding.bBoolValue);
		}
		else
		{
			WarnOnce(FunctionOwner, NAME_None, Binding.FieldName, TEXT("a context constant requires a transient boolean input"));
		}
		return true;
	}

	FBindingValue Value;
	const bool bRead = bFromEventData
		? Value.ReadField(*this, Binding.EventFieldCache, BoundName, Binding.FieldName, FunctionOwner, EventData)
		: Value.ReadGetter(*this, Binding.FunctionCache, BoundName, Binding.FieldName, FunctionOwner, EventData, Field);
	if (!bRead)
	{
		return true;
	}

	void* FieldAddr = Field->ContainerPtrToValuePtr<void>(ContextMemory);
	switch (AssignReturnToField(Value.Property, Value.Address, Field, FieldAddr))
	{
	case EFieldResult::Incompatible:
		WarnOnce(FunctionOwner, BoundName, Binding.FieldName,
			TEXT("the bound value's type does not fit this context field — the row is skipped"));
		return true;
	case EFieldResult::Unresolved:
		WarnOnce(FunctionOwner, BoundName, Binding.FieldName,
			TEXT("the referenced object is not resident — preload it before writing"));
		return true;
	case EFieldResult::Null:
		return !Binding.bRequired;
	case EFieldResult::Compatible:
		break;
	}

	return true;
}

bool FNDCBinder::ResolveAccessContext(FNDCAccessContextInst& Context, const UObject* FunctionOwner, FConstStructView EventData) const
{
	UNiagaraDataChannel* Channel = GetChannel();
	if (!Channel)
	{
		Context.Reset();
		return false;
	}

	// Start from the authored default, of the channel's own type. Seeding from it is a property-wise
	// copy into the allocation the context already has, so this stays allocation-free — and everything
	// an author set in the panel is already in place before any bound function runs.
	//
	// A default of the wrong type is what a channel swap leaves behind until the editor re-syncs it;
	// falling back to a clean context of the right type keeps the write correct in the meantime.
	const TNDCAccessContextType ContextType = Channel->GetAccessContextType();
	if (DefaultAccessContext.GetScriptStruct() == ContextType.Get())
	{
		Context.AccessContext.InitializeAs(ContextType.Get(), DefaultAccessContext.AccessContext.GetMemory());
	}
	else
	{
		Context.Init(ContextType);
	}
	if (!Context.IsValid())
	{
		return false;
	}


	for (const FNDCContextBinding& Binding : ContextBindings)
	{
		if (!ApplyContextBinding(Binding, Context, FunctionOwner, EventData))
		{
			Context.Reset();
			return false;
		}
	}
	return true;
}


bool FNDCBinder::WriteToChannel(UWorld* World, const UObject* FunctionOwner, FConstStructView EventData) const
{
	// One element is a batch of one. Everything below it — the checks, the guard, the scratch context,
	// the scope — is the same work either way, and having two copies of it is how the two forms would
	// eventually stop agreeing about what a write does.
	return WriteToChannel(World, FunctionOwner, MakeArrayView(&EventData, 1));
}

bool FNDCBinder::WriteToChannel(UWorld* World, const UObject* FunctionOwner, TConstArrayView<FConstStructView> EventData) const
{
	return WriteContextAndBindings(World, nullptr, FunctionOwner, EventData);
}

FNDCWriteScope::~FNDCWriteScope()
{
	End();
}

void FNDCWriteScope::End()
{
	if (GuardedChannel)
	{
		EndWrite();
		NDCBinderPrivate::ActiveChannels.RemoveSingleSwap(GuardedChannel, EAllowShrinking::No);
		GuardedChannel = nullptr;
		Binder = nullptr;
	}
}

bool FNDCBinder::BeginWrite(FNDCWriteScope& Scope, UWorld* World, FNDCAccessContextInst& AccessContext, int32 Count, const UObject* DebugNameOwner) const
{
	return BeginWriteInternal(Scope, World, &AccessContext, Count, DebugNameOwner, {});
}

bool FNDCBinder::BeginWriteInternal(FNDCWriteScope& Scope, UWorld* World, FNDCAccessContextInst* ProvidedContext, int32 Count, const UObject* DebugNameOwner, FConstStructView FirstEvent) const
{
	using namespace NDCBinderPrivate;
	if (!IsInGameThread() || !World || Count <= 0 || Scope.GuardedChannel)
	{
		return false;
	}
	if (DebugNameOwner && !IsValid(DebugNameOwner))
	{
		WarnOnce(DebugNameOwner, NAME_None, TEXT("Owner"), TEXT("the function owner is invalid"));
		return false;
	}
	UNiagaraDataChannel* Channel = GetChannel();
	if (!Channel)
	{
		WarnOnce(DebugNameOwner, NAME_None, TEXT("DataChannel"), TEXT("no Data Channel assigned — nothing is written"));
		return false;
	}
	if (ActiveChannels.Num() >= MaxNestedWrites || ActiveChannels.Contains(Channel))
	{
		WarnOnce(DebugNameOwner, NAME_None, TEXT("Reentrancy"), TEXT("channel busy or nesting limit reached — the nested write is skipped"));
		return false;
	}

	// Guard the shared scratch context before a getter can re-enter, and before reserving any output.
	ActiveChannels.Add(Channel);
	Scope.GuardedChannel = Channel;
	Scope.Binder = this;
	FNDCAccessContextInst& AccessContext = ProvidedContext ? *ProvidedContext : Channel->GetTransientAccessContext();
	if ((!ProvidedContext && !ResolveAccessContext(AccessContext, DebugNameOwner, FirstEvent))
		|| !AccessContext.IsValid() || GetChannel() != Channel)
	{
		Scope.End();
		return false;
	}

	// Only where something reads it; see the cache members for which two things those are and why
	// neither survives Shipping. The assignment is not free — Scope is fresh per write, so its
	// FString starts empty and every copy into it allocates.
#if !UE_BUILD_SHIPPING
	if (!bDebugNameCached || CachedDebugNameOwner.Get() != DebugNameOwner)
	{
		CachedDebugName = GetNameSafe(DebugNameOwner);
		CachedDebugNameOwner = DebugNameOwner;
		bDebugNameCached = true;
	}
	Scope.DebugSource = CachedDebugName;
#endif

	// The context goes in by reference and comes back written to — the handler records the systems this
	// write spawned or joined in it — which is why nothing here copies it.
	if (!Scope.BeginWrite(World, Channel, AccessContext, Count, bVisibleToGame, bVisibleToCPU, bVisibleToGPU))
	{
		Scope.End();
		return false;
	}
	GetVariableOffsets();
	return true;
}

bool FNDCBinder::TargetsMatch() const
{
	if (CachedTargets.Num() != Bindings.Num())
	{
		return false;
	}
	for (int32 Index = 0; Index < Bindings.Num(); ++Index)
	{
		if (!CachedTargets[Index].Matches(Bindings[Index]))
		{
			return false;
		}
	}
	return true;
}

TConstArrayView<int32> FNDCBinder::GetVariableOffsets() const
{
	const UNiagaraDataChannel* Channel = GetChannel();
	const FNiagaraDataChannelLayoutInfoPtr Layout = Channel ? Channel->GetLayoutInfo() : nullptr;
	if (CachedLayout != Layout || !TargetsMatch())
	{
		ResolveVarOffsets(Layout);
	}
	return VarOffsets;
}

void FNDCBinder::ResolveVarOffsets(const FNiagaraDataChannelLayoutInfoPtr& Layout) const
{
	using namespace NDCBinderPrivate;

	CachedLayout = Layout;
	CachedTargets.Reset(Bindings.Num());
	VarOffsets.Reset();
	VarOffsets.AddUninitialized(Bindings.Num());

	const FNiagaraDataChannelGameDataLayout* GameDataLayout = Layout.IsValid() ? &Layout->GetGameDataLayout() : nullptr;
	for (int32 RowIndex = 0; RowIndex < Bindings.Num(); ++RowIndex)
	{
		const FNDCVariableBinding& Binding = Bindings[RowIndex];
		CachedTargets.Add(FNDCVariableTarget{Binding.VarName, Binding.Type, Binding.EnumDef.Get()});
		VarOffsets[RowIndex] = INDEX_NONE;
		if (!GameDataLayout || Binding.VarName.IsNone() || Binding.Type == ENDCVariableType::Unsupported)
		{
			continue;
		}

		// The same question FindVariableBuffer answers per write, asked once: is there a variable of
		// this name whose type this row can write, and where does it live. Its enum concession is kept
		// — a channel may declare an enum where the writer sends an int — because dropping it here
		// would silently stop enum rows working.
		//
		// A name that matches with the wrong type is not the answer, so the scan goes on rather than
		// giving up on it. Two variables CAN share a name: the channel asset makes names unique when
		// one is added or duplicated, but not when one is renamed onto another. And the layout is a
		// TMap, so which of the two a scan meets first is hash order rather than authoring order —
		// stopping at the first name would leave one of the two rows silently unresolved, and which
		// one would not be stable. FindVariableBuffer scans the whole map; matching it is the point.
		FNDCVariableTarget Target;
		if (!FNDCVariableTarget::Find(GetChannel(), Binding, Target))
		{
			continue;
		}
		const FNiagaraTypeDefinition WantedType = FNDCVariableBinding::NiagaraTypeFromVariableType(Target.Type);
		for (const TPair<FNiagaraVariableBase, int32>& Pair : GameDataLayout->VariableIndices)
		{
			if (Pair.Key.GetName() != Binding.VarName)
			{
				continue;
			}
			const FNiagaraTypeDefinition& LayoutType = Pair.Key.GetType();
			if (WantedType == LayoutType
				|| (LayoutType.IsEnum() && WantedType == FNiagaraTypeDefinition::GetIntDef()))
			{
				VarOffsets[RowIndex] = Pair.Value;
				break;
			}
		}
	}
}

bool FNDCBinder::WriteWithContext(UWorld* World, FNDCAccessContextInst& AccessContext, const UObject* FunctionOwner, FConstStructView EventData) const
{
	return WriteContextAndBindings(World, &AccessContext, FunctionOwner, MakeArrayView(&EventData, 1));
}

bool FNDCBinder::WriteContextAndBindings(UWorld* World, FNDCAccessContextInst* ProvidedContext, const UObject* FunctionOwner, TConstArrayView<FConstStructView> EventData) const
{
	if (!IsInGameThread() || EventData.IsEmpty())
	{
		return false;
	}
	for (int32 Index = 0; Index < EventData.Num(); ++Index)
	{
		if (EventData[Index].IsValid() && EventData[Index].GetScriptStruct() != EventDataType)
		{
			NDCBinderPrivate::WarnOnce(FunctionOwner, NAME_None, TEXT("EventDataType"),
				*FString::Printf(TEXT("the event data at index %d does not match the declared EventDataType"), Index));
			break;
		}
	}

	FNDCWriteScope Scope;
	if (!BeginWriteInternal(Scope, World, ProvidedContext, EventData.Num(), FunctionOwner, EventData[0]))
	{
		return false;
	}
	for (int32 Index = 0; Index < EventData.Num(); ++Index)
	{
		WriteBindingsInternal(Scope, Index, FunctionOwner, EventData[Index]);
	}
	return true;
}

void FNDCBinder::WriteBindings(FNDCWriteScope& Scope, int32 Index, const UObject* FunctionOwner, FConstStructView EventData) const
{
	using namespace NDCBinderPrivate;

	// Every row here may call into author code on FunctionOwner and touch this writer's transient
	// caches, so the public form asks what WriteToChannel asks before any of that happens.
	if (!IsInGameThread())
	{
		WarnOnce(FunctionOwner, NAME_None, TEXT("Thread"), TEXT("WriteBindings must be called on the game thread"));
		return;
	}
	if (FunctionOwner && !IsValid(FunctionOwner))
	{
		WarnOnce(FunctionOwner, NAME_None, TEXT("Owner"), TEXT("the function owner is pending kill or garbage — the rows are skipped"));
		return;
	}
	if (Scope.Binder == this && Scope.GuardedChannel == GetChannel() && Scope.CachedLayout == CachedLayout && TargetsMatch())
	{
		WriteBindingsInternal(Scope, Index, FunctionOwner, EventData);
	}
}

void FNDCBinder::WriteBindingsInternal(FNDCWriteScope& Scope, int32 Index, const UObject* FunctionOwner, FConstStructView EventData) const
{
	using namespace NDCBinderPrivate;

	const FNiagaraDataChannelGameDataPtr& Data = Scope.GetData();
	if (!Scope.IsWriting() || Index < 0 || Index >= Scope.GetCount() || VarOffsets.Num() != Bindings.Num())
	{
		return;
	}
	// Where this write's slice of the shared buffer starts. Niagara appends, so index 0 of this write
	// is not index 0 of the buffer.
	const int32 BufferIndex = Scope.GetStartIndex() + Index;

	for (int32 RowIndex = 0; RowIndex < Bindings.Num(); ++RowIndex)
	{
		const FNDCVariableBinding& Binding = Bindings[RowIndex];
		// The row's place in the buffer, resolved once per channel layout. INDEX_NONE is a row the
		// channel has no variable for — a departed one, or one whose type no longer matches.
		const int32 VarOffset = VarOffsets[RowIndex];
		if (VarOffset == INDEX_NONE || Binding.VarName.IsNone())
		{
			continue;
		}

		FBindingValue Source;
		if (Binding.Source == ENDCValueSource::Function
			&& !Source.ReadGetter(*this, Binding.ValueFunctionCache, Binding.BoundFunction, Binding.VarName,
				FunctionOwner, EventData, nullptr, Binding.Type, Binding.EnumDef))
		{
			continue;
		}
		if (Binding.Source == ENDCValueSource::EventData
			&& !Source.ReadField(*this, Binding.EventFieldCache, Binding.BoundEventDataField, Binding.VarName,
				FunctionOwner, EventData, Binding.Type, Binding.EnumDef))
		{
			continue;
		}
		const void* ReturnAddr = Source.Address;
		const FProperty* ReturnProp = Source.Property;

		// Each case starts from the binding's constant and lets a function return replace it.
		switch (Binding.Type)
		{
		case ENDCVariableType::Bool:
			{
				bool Value = Binding.BoolValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<FNiagaraBool>(VarOffset, BufferIndex, FNiagaraBool(Value));
				break;
			}
		case ENDCVariableType::Int32:
			{
				int32 Value = Binding.IntValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<int32>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::Float:
			{
				double Value = Binding.FloatValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<double>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::Vector2D:
			{
				FVector2D Value = Binding.Vector2DValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<FVector2D>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::Vector:
			{
				FVector Value = Binding.VectorValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<FVector>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::Vector4:
			{
				FVector4 Value = Binding.Vector4Value;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<FVector4>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::Quat:
			{
				FQuat Value = Binding.QuatValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<FQuat>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::LinearColor:
			{
				FLinearColor Value = Binding.ColorValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<FLinearColor>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::Position:
			{
				FVector Value = Binding.VectorValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<FVector>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::Enum:
			{
				uint8 Value = Binding.EnumValue;
				if (ReturnAddr) { ReadReturn(ReturnProp, ReturnAddr, Value); }
				Data->Write<int32>(VarOffset, BufferIndex, (int32)Value);
				break;
			}
		//~ No constant editor for these two: an unbound row writes nothing so the channel default stands.
		case ENDCVariableType::SpawnInfo:
			{
				if (!ReturnAddr) { break; }
				FNiagaraSpawnInfo Value;
				ReadReturn(ReturnProp, ReturnAddr, Value);
				Data->Write<FNiagaraSpawnInfo>(VarOffset, BufferIndex, Value);
				break;
			}
		case ENDCVariableType::ID:
			{
				if (!ReturnAddr) { break; }
				FNiagaraID Value;
				ReadReturn(ReturnProp, ReturnAddr, Value);
				Data->Write<FNiagaraID>(VarOffset, BufferIndex, Value);
				break;
			}
		default:
			break;
		}
	}
}

#if WITH_EDITOR
namespace NDCBinderPrivate
{
	static bool IsStaleVariableRow(const FNDCVariableBinding& Row, const UNiagaraDataChannel* Channel)
	{
		FNDCVariableTarget Target;
		return !FNDCVariableTarget::Find(Channel, Row, Target);
	}

	static bool IsStaleContextRow(const FNDCContextBinding& Row, const UScriptStruct* ContextType)
	{
		const FProperty* Field = ContextType ? ContextType->FindPropertyByName(Row.FieldName) : nullptr;
		return !Field || !Field->HasMetaData(TEXT("NDCAccessContextInput"));
	}

	/** Builds what Bindings should look like for Channel; returns true when that differs from Bindings. */
	static bool BuildSyncedBindings(const UNiagaraDataChannel* Channel, const TArray<FNDCVariableBinding>& Bindings, TArray<FNDCVariableBinding>& OutSynced)
	{
		OutSynced.Reset(Bindings.Num());

		// Channel-variable order first, carrying each existing row's data over.
		TSet<FName> SeenNames;
		for (const FNiagaraDataChannelVariable& Var : Channel->GetVariables())
		{
			if (!Var.IsValid())
			{
				continue;
			}

			const FName VarName = Var.GetName();
			bool bAlreadySeen = false;
			SeenNames.Add(VarName, &bAlreadySeen);
			if (bAlreadySeen)
			{
				continue;
			}

			const FNDCVariableBinding* Existing = Bindings.FindByPredicate([VarName](const FNDCVariableBinding& B) { return B.VarName == VarName; });
			FNDCVariableBinding& Row = OutSynced.Add_GetRef(Existing ? *Existing : FNDCVariableBinding());
			const FNDCVariableTarget Target = FNDCVariableTarget::FromVariable(VarName, Var.GetType());
			if (Existing && Existing->HasAuthoredContent())
			{
				continue;
			}
			Row.VarName = Target.Name;
			Row.Type = Target.Type;
			Row.EnumDef = Target.Enum;
		}

		// Keep authored orphans for explicit repair. Drop untouched generated rows.
		for (const FNDCVariableBinding& Binding : Bindings)
		{
			bool bAlreadySeen = false;
			SeenNames.Add(Binding.VarName, &bAlreadySeen);
			if (!bAlreadySeen && Binding.HasAuthoredContent())
			{
				OutSynced.Add(Binding);
			}
		}

		// Only the channel-derived fields and the row order can change here — everything else is copied.
		if (OutSynced.Num() != Bindings.Num())
		{
			return true;
		}
		for (int32 RowIndex = 0; RowIndex < OutSynced.Num(); ++RowIndex)
		{
			if (OutSynced[RowIndex].VarName != Bindings[RowIndex].VarName
				|| OutSynced[RowIndex].Type != Bindings[RowIndex].Type
				|| OutSynced[RowIndex].EnumDef != Bindings[RowIndex].EnumDef)
			{
				return true;
			}
		}
		return false;
	}
}

bool FNDCBinder::SyncBindingsWithChannel()
{
	UNiagaraDataChannel* Channel = GetChannel();
	if (!Channel)
	{
		return false;
	}

	bool bChanged = false;

	// The default context's type is the channel's, never a choice. Retyping it here is what keeps a
	// picker off the panel; Init reuses the allocation when the type already matches.
	const TNDCAccessContextType ContextType = Channel->GetAccessContextType();
	if (DefaultAccessContext.GetScriptStruct() != ContextType.Get())
	{
		DefaultAccessContext.Init(ContextType);
		bChanged = true;
	}



	TArray<FNDCVariableBinding> Synced;
	if (NDCBinderPrivate::BuildSyncedBindings(Channel, Bindings, Synced))
	{
		Bindings = MoveTemp(Synced);
		bChanged = true;
	}
	return bChanged;
}

bool FNDCBinder::NeedsBindingSync() const
{
	const UNiagaraDataChannel* Channel = GetChannel();
	if (!Channel)
	{
		return false;
	}
	if (DefaultAccessContext.GetScriptStruct() != Channel->GetAccessContextType().Get())
	{
		return true;
	}

	// Asked of a copy rather than reimplemented as a read-only test: a dry run that answers by a
	// different route than the run it predicts is how the two stop agreeing.
	TArray<FNDCVariableBinding> Synced;
	return NDCBinderPrivate::BuildSyncedBindings(Channel, Bindings, Synced);
}

bool FNDCBinder::PruneStaleBindings()
{
	const UNiagaraDataChannel* Channel = GetChannel();
	if (!Channel)
	{
		return false;
	}

	// A context row survives the switch only if the new channel's context still has that field. The
	// same reasoning as the payload rows: a row naming a field this context does not have is not a
	// binding an author could fix, it is one they made against a channel they have now left.
	const UScriptStruct* ContextType = Channel->GetAccessContextType().Get();

	bool bRemoved = Bindings.RemoveAll([Channel](const FNDCVariableBinding& B)
		{ return NDCBinderPrivate::IsStaleVariableRow(B, Channel); }) > 0;
	bRemoved |= ContextBindings.RemoveAll([ContextType](const FNDCContextBinding& B)
		{ return NDCBinderPrivate::IsStaleContextRow(B, ContextType); }) > 0;

	return bRemoved;
}

bool FNDCBinder::HasStaleBindings() const
{
	// Asked of the count rather than answered again: rows are few, and a second reading of the rule
	// is what the shared predicates exist to stop.
	return CountStaleBindings() > 0;
}

int32 FNDCBinder::CountStaleBindings() const
{
	const UNiagaraDataChannel* Channel = GetChannel();
	if (!Channel)
	{
		return 0;
	}

	// The same two predicates PruneStaleBindings removes by, not a second reading of them: a test that
	// predicts a change by a different route than the change itself is how the two stop agreeing.
	// NeedsBindingSync answers its own question by dry-running the sync for exactly this reason.
	const UScriptStruct* ContextType = Channel->GetAccessContextType().Get();

	int32 NumStale = 0;
	for (const FNDCVariableBinding& Row : Bindings)
	{
		NumStale += NDCBinderPrivate::IsStaleVariableRow(Row, Channel) ? 1 : 0;
	}
	for (const FNDCContextBinding& Row : ContextBindings)
	{
		NumStale += NDCBinderPrivate::IsStaleContextRow(Row, ContextType) ? 1 : 0;
	}
	return NumStale;
}
#endif
