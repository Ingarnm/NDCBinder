// Context row presentation and explicit authoring operations.
#include "NDCBinderCustomizationInternal.h"

#include "IDetailPropertyRow.h"
#include "PropertyHandle.h"
#include "ScopedTransaction.h"

#define LOCTEXT_NAMESPACE "NDCBinderContextRows"

namespace NDCBinderCustomizationPrivate
{
	TArray<FContextRow> DescribeContextRows(const UScriptStruct* Type, const TArray<FNDCContextBinding>& Bindings)
	{
		TArray<FContextRow> Result;
		TSet<FName> Inline;
		FNDCBinder::ForEachContextInputField(Type, [&](FProperty& Field)
		{
			FContextRow Row{ &Field };
			if (Field.HasAnyPropertyFlags(CPF_Transient))
			{
				Row.Mode = Field.IsA<FBoolProperty>() ? EContextMode::Boolean : EContextMode::Binding;
			}
			else if (Field.HasAnyPropertyFlags(CPF_Edit))
			{
				Row.Mode = EContextMode::Native;
				Row.Checkbox = FNDCBinder::ResolveContextFieldEnableFlag(Type, &Field);
				if (!Row.Checkbox.IsNone())
				{
					Inline.Add(Row.Checkbox);
				}
			}
			Result.Add(Row);
		});
		// Existing sparse sources remain reachable even if their input normally has no row.
		for (FContextRow& Row : Result)
		{
			const FName Name = Row.Field->GetFName();
			if (Row.Mode != EContextMode::Hidden && !Inline.Contains(Name))
			{
				continue;
			}
			Row.Mode = Bindings.ContainsByPredicate([Name](const FNDCContextBinding& B) { return B.FieldName == Name; })
				? EContextMode::Binding : EContextMode::Hidden;
		}
		Result.RemoveAll([](const FContextRow& Row) { return Row.Mode == EContextMode::Hidden; });
		return Result;
	}

	using FRows = TArray<FNDCContextBinding>;

	static const FNDCContextBinding* FindSource(const FRows* Values, FName Name)
	{
		return Values ? Values->FindByPredicate([Name](const FNDCContextBinding& B) { return B.FieldName == Name; }) : nullptr;
	}

	// Selected objects can have different array lengths, row orders and inherited sources.
	static void EditContextSources(TSharedRef<IPropertyHandle> Rows, FName Name,
		TFunctionRef<TOptional<FNDCContextBinding>(int32, const FNDCContextBinding*)> GetSource)
	{
		Rows->NotifyPreChange();
		Rows->EnumerateRawData([&](void* Data, int32 ObjectIndex, int32)
		{
			if (FRows* Values = static_cast<FRows*>(Data))
			{
				const auto Matches = [Name](const FNDCContextBinding& B) { return B.FieldName == Name; };
				FNDCContextBinding* Current = Values->FindByPredicate(Matches);
				const auto Source = GetSource(ObjectIndex, Current);
				if (!Source)
				{
					Values->RemoveAll(Matches);
				}
				else if (Current)
				{
					*Current = *Source;
				}
				else
				{
					Values->Add(*Source);
				}
			}
			return true;
		});
		Rows->NotifyPostChange(EPropertyChangeType::ValueSet);
		Rows->NotifyFinishedChangingProperties();
	}

	void SetContextSource(TSharedRef<IPropertyHandle> Rows, FName Name, TOptional<FNDCContextBinding> Source)
	{
		if (Rows->IsEditConst())
		{
			return;
		}
		const FScopedTransaction Transaction(LOCTEXT("EditContext", "Change NDC context input"));
		EditContextSources(Rows, Name, [&Source](int32, const FNDCContextBinding* Current)
		{
			auto Next = Source;
			if (Next && Current)
			{
				Next->bRequired = Current->bRequired;
			}
			return Next;
		});
	}

	FContextDefaults::FContextDefaults(TSharedRef<IPropertyHandle> InRows, const UScriptStruct* Type)
		: FBindingDefaults(InRows)
	{
		Native.InitializeAs(Type);
	}

	const uint8* FContextDefaults::Value(int32 Index) const
	{
		// An empty or different instanced struct has no comparable field addresses.
		const auto* Inherited = Parent(Index);
		return Inherited && Inherited->DefaultAccessContext.GetScriptStruct() == Native.GetScriptStruct()
			? Inherited->DefaultAccessContext.AccessContext.GetMemory() : Native.GetMemory();
	}

	TOptional<bool> FContextDefaults::NativeBool(FName Name) const
	{
		const auto* Field = FindFProperty<FBoolProperty>(Native.GetScriptStruct(), Name);
		if (Field && Field->HasAnyPropertyFlags(CPF_Transient))
		{
			return Field->GetPropertyValue_InContainer(Native.GetMemory());
		}
		return {};
	}

	void FContextDefaults::SetBool(FName Name, bool bValue) const
	{
		const TOptional<bool> Default = NativeBool(Name);
		if (!Default.IsSet() || Rows->IsEditConst())
		{
			return;
		}
		const FScopedTransaction Transaction(LOCTEXT("SetContextBool", "Change NDC context checkbox"));
		EditContextSources(Rows, Name, [&](int32 Index, const FNDCContextBinding*) -> TOptional<FNDCContextBinding>
		{
			const auto* Inherited = Parent(Index);
			if (bValue == Default.GetValue() && !(Inherited && Inherited->FindContextBinding(Name)))
			{
				return {};
			}
			return FNDCContextBinding::MakeBool(Name, bValue);
		});
	}

	struct FContextRowReset
	{
		TSharedRef<const FContextDefaults> Defaults;
		FName Name;
		TOptional<bool> NativeBool;
		TSharedPtr<IPropertyHandle> Context;
		const FProperty* Field;
		const FProperty* Checkbox;

		FContextRowReset(TSharedRef<const FContextDefaults> InDefaults, FName InName, TSharedPtr<IPropertyHandle> InContext, FName InCheckbox)
			: Defaults(InDefaults), Name(InName), NativeBool(Defaults->NativeBool(Name)), Context(InContext)
			, Field(Context ? Defaults->Native.GetScriptStruct()->FindPropertyByName(Name) : nullptr)
			, Checkbox(InCheckbox.IsNone() ? nullptr : Defaults->Native.GetScriptStruct()->FindPropertyByName(InCheckbox))
		{
		}

		const FNDCContextBinding* Inherited(int32 Index) const
		{
			const auto* Parent = Defaults->Parent(Index);
			return Parent ? Parent->FindContextBinding(Name) : nullptr;
		}

		bool SourceDiffers() const
		{
			bool bDiffers = false;
			Defaults->Rows->EnumerateConstRawData([&](const void* Data, int32 Index, int32)
			{
				const auto* Current = FindSource(static_cast<const FRows*>(Data), Name);
				const auto* Default = Inherited(Index);
				// Previously saved explicit defaults can stay on disk until the next edit.
				if (NativeBool.IsSet() && (!Current || Current->Source == ENDCValueSource::Constant)
					&& (!Default || Default->Source == ENDCValueSource::Constant))
				{
					bDiffers = (Current ? Current->bBoolValue : NativeBool.GetValue())
						!= (Default ? Default->bBoolValue : NativeBool.GetValue());
				}
				else
				{
					bDiffers = Current && Default
						? !FNDCContextBinding::StaticStruct()->CompareScriptStruct(Current, Default, PPF_None)
						: Current != Default;
				}
				return !bDiffers;
			});
			return bDiffers;
		}

		bool ValueDiffers() const
		{
			if (!Field || !Context->IsValidHandle())
			{
				return false;
			}
			bool bDiffers = false;
			Context->EnumerateConstRawData([&](const void* Data, int32 Index, int32)
			{
				const auto* Value = static_cast<const FNDCAccessContextInst*>(Data);
				if (Value && Value->GetScriptStruct() == Defaults->Native.GetScriptStruct())
				{
					const uint8* Current = Value->AccessContext.GetMemory();
					const uint8* Default = Defaults->Value(Index);
					bDiffers = !Field->Identical_InContainer(Current, Default)
						|| (Checkbox && !Checkbox->Identical_InContainer(Current, Default));
				}
				return !bDiffers;
			});
			return bDiffers;
		}

		void ResetValue() const
		{
			// The inline checkbox and its value form one edit. Copying just those
			// properties also preserves adjacent packed boolean inputs.
			Context->NotifyPreChange();
			Context->EnumerateRawData([&](void* Data, int32 Index, int32)
			{
				auto* Value = static_cast<FNDCAccessContextInst*>(Data);
				if (Value && Value->GetScriptStruct() == Defaults->Native.GetScriptStruct())
				{
					uint8* Current = Value->AccessContext.GetMutableMemory();
					const uint8* Default = Defaults->Value(Index);
					Field->CopyCompleteValue_InContainer(Current, Default);
					if (Checkbox)
					{
						Checkbox->CopyCompleteValue_InContainer(Current, Default);
					}
				}
				return true;
			});
			Context->NotifyPostChange(EPropertyChangeType::ValueSet);
			Context->NotifyFinishedChangingProperties();
		}

		bool CanReset() const
		{
			return Defaults->CanEdit() && (ValueDiffers() || SourceDiffers());
		}

		void Reset() const
		{
			if (!CanReset())
			{
				return;
			}
			const FScopedTransaction Transaction(LOCTEXT("ResetContext", "Reset NDC context input"));
			if (SourceDiffers())
			{
				EditContextSources(Defaults->Rows, Name, [this](int32 Index, const FNDCContextBinding*)
				{
					const auto* Default = Inherited(Index);
					return Default ? TOptional<FNDCContextBinding>(*Default) : TOptional<FNDCContextBinding>();
				});
			}
			if (ValueDiffers())
			{
				ResetValue();
			}
		}
	};

	FResetToDefaultOverride MakeContextRowReset(TSharedRef<const FContextDefaults> Defaults, FName Name,
		TSharedPtr<IPropertyHandle> Context, FName Checkbox)
	{
		const auto Action = MakeShared<FContextRowReset>(Defaults, Name, Context, Checkbox);
		return FResetToDefaultOverride::Create(
			TAttribute<bool>::CreateLambda([Action]() { return Action->CanReset(); }),
			FSimpleDelegate::CreateLambda([Action]() { Action->Reset(); }));
	}

	ECheckBoxState ReadContextBool(TSharedRef<IPropertyHandle> Rows, FName Name, bool bDefault)
	{
		ECheckBoxState State = ECheckBoxState::Undetermined;
		Rows->EnumerateConstRawData([&](const void* Data, int32, int32)
		{
			const FNDCContextBinding* Row = FindSource(static_cast<const FRows*>(Data), Name);
			const bool bValue = Row && Row->Source == ENDCValueSource::Constant ? Row->bBoolValue : bDefault;
			const auto Next = bValue ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
			if (State != ECheckBoxState::Undetermined && State != Next)
			{
				State = ECheckBoxState::Undetermined;
				return false;
			}
			State = Next;
			return true;
		});
		return State;
	}
}

#undef LOCTEXT_NAMESPACE
