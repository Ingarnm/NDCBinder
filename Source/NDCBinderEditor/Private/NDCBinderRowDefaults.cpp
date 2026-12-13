// Copyright Epic Games, Inc. All Rights Reserved.

#include "NDCBinderCustomizationInternal.h"

#include "IDetailPropertyRow.h"
#include "PropertyEditorArchetypePolicy.h"
#include "PropertyHandle.h"
#include "ScopedTransaction.h"

#define LOCTEXT_NAMESPACE "NDCBinderRowDefaults"

namespace NDCBinderCustomizationPrivate
{
	FBindingDefaults::FBindingDefaults(TSharedRef<IPropertyHandle> InRows)
		: Rows(InRows), Writer(Rows->GetParentHandle())
	{
		// A Blueprint can introduce the binder on a class whose parent has no
		// storage for the property. Check the owner before applying any offsets.
		TArray<UObject*> Objects;
		Rows->GetOuterObjects(Objects);
		for (auto Handle = Writer; Handle && Handle->GetProperty(); Handle = Handle->GetParentHandle())
		{
			const UClass* Owner = Handle->GetProperty()->GetOwner<UClass>();
			if (!Owner)
			{
				continue;
			}
			for (UObject* Object : Objects)
			{
				if (UClass* Class = Cast<UClass>(Object))
				{
					Object = Class->GetDefaultObject();
				}
				UObject* Default = PropertyEditorPolicy::GetArchetype(Object);
				Archetypes.Add(Default && Default->IsA(Owner) ? Default : nullptr);
			}
			break;
		}
	}

	const FNDCBinder* FBindingDefaults::Parent(int32 Index) const
	{
		UObject* Default = Archetypes.IsValidIndex(Index) ? Archetypes[Index].Get() : nullptr;
		return Default && Writer->IsValidHandle()
			? reinterpret_cast<const FNDCBinder*>(Writer->GetValueBaseAddress(reinterpret_cast<uint8*>(Default)))
			: nullptr;
	}

	bool FBindingDefaults::CanEdit() const
	{
		return Rows->IsValidHandle() && !Rows->IsEditConst();
	}

	// Both arrays can be reordered by sync. Only the channel owns the target identity.
	struct FPayloadRowReset
	{
		TSharedRef<const FBindingDefaults> Defaults;
		FNDCVariableTarget Target;
		FNDCVariableBinding Fresh;
		const FProperty* Constant;

		FPayloadRowReset(TSharedRef<const FBindingDefaults> InDefaults, FNDCVariableTarget InTarget)
			: Defaults(InDefaults), Target(InTarget)
			, Constant(FNDCVariableBinding::StaticStruct()->FindPropertyByName(ValuePropertyNameFor(Target.Type)))
		{
			Fresh.VarName = Target.Name;
			Fresh.Type = Target.Type;
			Fresh.EnumDef = Target.Enum;
		}

		auto MatchesTarget() const
		{
			return [this](const FNDCVariableBinding& Row) { return Target.Matches(Row); };
		}

		const FNDCVariableBinding& DefaultFor(int32 Index) const
		{
			if (const FNDCBinder* Parent = Defaults->Parent(Index))
			{
				if (const auto* Row = Parent->GetBindings().FindByPredicate(MatchesTarget()))
				{
					return *Row;
				}
			}
			return Fresh;
		}

		// Switching sources retains the last function, event field and constant.
		// Only the source and value currently used by the writer affect the arrow.
		bool Differs(const FNDCVariableBinding& Row, const FNDCVariableBinding& Default) const
		{
			if (Row.Source != Default.Source)
			{
				return true;
			}
			switch (Row.Source)
			{
			case ENDCValueSource::Function:  return Row.BoundFunction != Default.BoundFunction;
			case ENDCValueSource::EventData: return Row.BoundEventDataField != Default.BoundEventDataField;
			default:                         return Constant && !Constant->Identical_InContainer(&Row, &Default);
			}
		}

		bool CanReset() const
		{
			if (!Defaults->CanEdit())
			{
				return false;
			}
			bool bDiffers = false;
			Defaults->Rows->EnumerateConstRawData([&](const void* Data, int32 Index, int32)
			{
				const auto* Rows = static_cast<const TArray<FNDCVariableBinding>*>(Data);
				const auto* Row = Rows ? Rows->FindByPredicate(MatchesTarget()) : nullptr;
				bDiffers = Row && Differs(*Row, DefaultFor(Index));
				return !bDiffers;
			});
			return bDiffers;
		}

		void Reset() const
		{
			if (!CanReset())
			{
				return;
			}
			const FScopedTransaction Transaction(LOCTEXT("ResetPayload", "Reset NDC payload input"));
			Defaults->Rows->NotifyPreChange();
			Defaults->Rows->EnumerateRawData([this](void* Data, int32 Index, int32)
			{
				auto* Rows = static_cast<TArray<FNDCVariableBinding>*>(Data);
				if (auto* Row = Rows ? Rows->FindByPredicate(MatchesTarget()) : nullptr)
				{
					const auto& Default = DefaultFor(Index);
					if (Differs(*Row, Default))
					{
						*Row = Default;
					}
				}
				return true;
			});
			Defaults->Rows->NotifyPostChange(EPropertyChangeType::ValueSet);
			Defaults->Rows->NotifyFinishedChangingProperties();
		}
	};

	FResetToDefaultOverride MakePayloadRowReset(TSharedRef<const FBindingDefaults> Defaults, FNDCVariableTarget Target)
	{
		const auto Action = MakeShared<FPayloadRowReset>(Defaults, Target);
		return FResetToDefaultOverride::Create(
			TAttribute<bool>::CreateLambda([Action]() { return Action->CanReset(); }),
			FSimpleDelegate::CreateLambda([Action]() { Action->Reset(); }));
	}
}

#undef LOCTEXT_NAMESPACE
