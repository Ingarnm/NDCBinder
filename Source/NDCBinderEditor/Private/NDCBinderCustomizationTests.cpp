// NDCBinderCustomizationTests.cpp
//
// Tests for the details panel's own logic: the bind menu, the rows the panel does and does not draw,
// the hint it shows when an Event Data Type is missing, the signature of the function its
// Create Binding button writes, and which of the plugin's types a Blueprint graph is allowed to
// build for itself.
//
// They live in the EDITOR module, not the test module, because what they check sits in the
// customization's private namespace and the automation-test module is a DeveloperTool one that an
// editor module must not depend on. NDCBinderCustomizationInternal.h is the seam.
//
// The classes with the function shapes these need come from NDCBinderTests BY PATH rather than by
// linking to it, for the same reason.
//
// Each of these was checked by falsification: put the bug back and watch it fail.

#include "NDCBinderCustomizationInternal.h"

#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_MakeStruct.h"
#include "K2Node_BreakStruct.h"
#include "K2Node_CallArrayFunction.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_VariableGet.h"
#include "BlueprintActionFilter.h"
#include "BlueprintActionDatabase.h"
#include "BlueprintFieldNodeSpawner.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "NDCBinderLibrary.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "NDCBinder.h"
#include "NiagaraDataChannelAccessContext.h"
#include "NiagaraDataChannel_GameplayBurst.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "IPropertyRowGenerator.h"
#include "IDetailTreeNode.h"
#include "IDetailPropertyRow.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "UObject/StructOnScope.h"
#include "NiagaraDataChannelAsset.h"

/**
 * The bind menu's event data section, built for real.
 *
 * It exists because the two ways this section has broken were both invisible to every other test here
 * and to a validation sweep over every asset in the project: a section opened inside the engine's own
 * one (an assertion on the first click), and a delegate left unbound that SPropertyBinding reads as
 * "deny everything" (an empty menu, silently). Both are answered by the same question — does building
 * this menu produce entries — which is what this asks.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderEventDataMenuTest,
	"NDCBinder.Editor.EventDataMenu",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FNDCBinderEventDataMenuTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;

	// Any struct with a member worth binding and a struct member to open a submenu on. The access
	// context is one this module already knows about, and its Location is an FVector — a bindable leaf
	// and a struct to go into at the same time.
	FNDCBinder Writer;
	Writer.SetEventDataTypeUnchecked(FNDCAccessContext::StaticStruct());

	const TFunction<bool(const FNDCBinder&, const FProperty*)> AcceptsAnything =
		[](const FNDCBinder&, const FProperty*) { return true; };
	const TFunction<void(FBoundTo)> IgnorePick = [](FBoundTo) {};

	FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, nullptr);
	AddEventDataEntries(MenuBuilder, Writer, AcceptsAnything, IgnorePick);

	const int32 NumBlocks = MenuBuilder.GetMultiBox()->GetBlocks().Num();
	if (!TestTrue(TEXT("building the event data section produces entries"), NumBlocks > 0))
	{
		AddError(TEXT("the section came out empty — a filter delegate is refusing everything, or none is bound at all"));
		return false;
	}

	// Making the widget is what catches an unbalanced section: FMenuBuilder asserts on one, and an
	// assertion inside AddEventDataEntries would already have taken the line above with it.
	TestNotNull(TEXT("and the menu widget is built from them"), &MenuBuilder.MakeWidget().Get());

	// A writer with no event data type has nothing to offer and must not pretend otherwise.
	FNDCBinder Undeclared;
	FMenuBuilder EmptyBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, nullptr);
	AddEventDataEntries(EmptyBuilder, Undeclared, AcceptsAnything, IgnorePick);
	TestEqual(TEXT("a writer with no event data type adds nothing"),
		EmptyBuilder.GetMultiBox()->GetBlocks().Num(), 0);

	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderHiddenContextFieldTest,
	"NDCBinder.Editor.HiddenContextFields",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FNDCBinderHiddenContextFieldTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;

	const auto* Type = FNDCAccessContext_GameplayBurst::StaticStruct();
	auto Mode = [](const TArray<FContextRow>& Rows, FName Name)
	{
		const auto* Row = Rows.FindByPredicate([Name](const FContextRow& Item) { return Item.Field->GetFName() == Name; });
		return Row ? Row->Mode : EContextMode::Hidden;
	};
	const auto Rows = DescribeContextRows(Type, {});
	TestTrue(TEXT("location is binding only"), Mode(Rows, TEXT("Location")) == EContextMode::Binding);
	TestTrue(TEXT("override gets a separate checkbox"), Mode(Rows, TEXT("bOverrideLocation")) == EContextMode::Boolean);
	TestTrue(TEXT("a native input keeps its widget"), Mode(Rows, TEXT("SystemToSpawn")) == EContextMode::Native);
	TestTrue(TEXT("explicit inline gate has no duplicate row"), Mode(Rows, TEXT("bOverrideSystemToSpawn")) == EContextMode::Hidden);
	TestTrue(TEXT("non-editable input is omitted"), Mode(Rows, TEXT("bReturnExistingSystems")) == EContextMode::Hidden);
	TestTrue(TEXT("outputs are absent"), Mode(Rows, TEXT("SpawnedSystems")) == EContextMode::Hidden);
	const auto Existing = DescribeContextRows(Type, { FNDCContextBinding::Make(TEXT("bReturnExistingSystems"), TEXT("GetFlag")) });
	TestTrue(TEXT("existing source remains accessible"), Mode(Existing, TEXT("bReturnExistingSystems")) == EContextMode::Binding);
	if (const auto* Custom = FindObject<UScriptStruct>(nullptr, TEXT("/Script/NDCBinderTests.NDCBinderTestAccess")))
	{
		const auto CustomRows = DescribeContextRows(Custom, {});
		TestTrue(TEXT("custom transient bool"), Mode(CustomRows, TEXT("bIndependent")) == EContextMode::Boolean);
		TestTrue(TEXT("custom transient string"), Mode(CustomRows, TEXT("Label")) == EContextMode::Binding);
		TestTrue(TEXT("compound expression is left to the property editor"),
			FNDCBinder::ResolveContextFieldEnableFlag(Custom, Custom->FindPropertyByName(TEXT("Conditional"))).IsNone());
	}
	return true;
}

/**
 * The three hints that tell an author their bindings need an Event Data Type.
 *
 * All three were dead for months — the helper they asked returned null for every possible signature —
 * and nothing noticed, because the only thing that could have noticed was a panel nobody was testing.
 * The helper itself is covered in the runtime tests now; this covers the answers built on it.
 *
 * The class with the right function shapes lives in the test module, found by path rather than linked:
 * an editor module has no business depending on a DeveloperTool one.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderEventDataTypeHintTest,
	"NDCBinder.Editor.EventDataTypeHint",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FNDCBinderEventDataTypeHintTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;

	const UClass* const Host = FindObject<UClass>(nullptr, TEXT("/Script/NDCBinderTests.NDCBinderTestFunctionHost"));
	UScriptStruct* const EventData = FindObject<UScriptStruct>(nullptr, TEXT("/Script/NDCBinderTests.NDCBinderTestContext"));
	if (!Host || !EventData)
	{
		AddInfo(TEXT("NDCBinderTests is not loaded, so there is no class with the signatures this needs — skipped"));
		return true;
	}

	const TFunction<bool(const FNDCBinder&, const UFunction*)> AcceptsVector =
		[](const FNDCBinder& W, const UFunction* F) { return W.IsValidValueFunction(F, ENDCVariableType::Vector); };

	// The hint in an empty bind menu: "N functions could bind if you declared an Event Data Type".
	FNDCBinder Undeclared;
	const int32 NumBlocked = CountFunctionsNeedingEventDataType(Undeclared, Host, AcceptsVector);
	TestTrue(TEXT("a writer with no event data type is told how many functions that costs it"), NumBlocked > 0);

	// And says nothing once it is declared: a rejection then has some other cause, and offering this
	// fix would send the author to a setting that is already correct.
	FNDCBinder Declared;
	Declared.SetEventDataTypeUnchecked(EventData);
	TestEqual(TEXT("and is told nothing once it is declared"),
		CountFunctionsNeedingEventDataType(Declared, Host, AcceptsVector), 0);

	// The banner over the rows: a bound row that would work if the type were declared names the type.
	FNDCBinder Bound;
	Bound.GetMutableBindingsUnchecked() = { FNDCVariableBinding::MakeFunctionBinding(TEXT("Position"), ENDCVariableType::Vector, TEXT("EventDataOnly")) };

	int32 NumAffected = INDEX_NONE;
	UScriptStruct* const Expected = FindExpectedEventDataType(Bound, Host, NumAffected);
	TestEqual(TEXT("a broken row names the struct that would revive it"),
		(const void*)Expected, (const void*)EventData);
	TestEqual(TEXT("and says how many rows want it"), NumAffected, 1);

	// With the right type declared the row is simply fine, and the banner has nothing to say.
	Bound.SetEventDataTypeUnchecked(EventData);
	NumAffected = INDEX_NONE;
	TestNull(TEXT("a working row asks for nothing"), FindExpectedEventDataType(Bound, Host, NumAffected));
	TestEqual(TEXT("and affects no rows"), NumAffected, 0);

	return true;
}


// Check the compiled signature, including both controls for the reference and const flags.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderGeneratedBindingSignatureTest,
	"NDCBinder.Editor.GeneratedBindingSignature",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FNDCBinderGeneratedBindingSignatureTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;

	UScriptStruct* const EventData = FNDCAccessContext::StaticStruct();

	// Uniquely named: the same editor session can run this test twice, and CreateBlueprint would be
	// making a second object of one name in one outer.
	const FName BlueprintName = MakeUniqueObjectName(
		GetTransientPackage(), UBlueprint::StaticClass(), TEXT("NDCBinderGeneratedBindingTestBP"));
	UBlueprint* const Blueprint = FKismetEditorUtilities::CreateBlueprint(
		UObject::StaticClass(), GetTransientPackage(), BlueprintName, BPTYPE_Normal);
	if (!Blueprint)
	{
		AddError(TEXT("could not create a Blueprint to generate a binding function on"));
		return false;
	}

	// The by-value and mutable-reference shapes the generator deliberately does not produce.
	FEdGraphPinType ByValue;
	ByValue.PinCategory = UEdGraphSchema_K2::PC_Struct;
	ByValue.PinSubCategoryObject = EventData;

	FEdGraphPinType MutableRef = ByValue;
	MutableRef.bIsReference = true;

	const FEdGraphPinType ReturnType = GetValueReturnPinType(ENDCVariableType::Vector, nullptr);

	// Generated, then the two controls, all through the same builder the panel uses.
	const UEdGraph* const GeneratedGraph = AddBindingFunctionGraph(Blueprint, TEXT("GeneratedGetter"), ReturnType, EventData);
	const UEdGraph* const ByValueGraph = AddBindingFunctionGraph(Blueprint, TEXT("ByValueGetter"), ReturnType, EventData, &ByValue);
	const UEdGraph* const MutableGraph = AddBindingFunctionGraph(Blueprint, TEXT("MutableRefGetter"), ReturnType, EventData, &MutableRef);
	if (!GeneratedGraph || !ByValueGraph || !MutableGraph)
	{
		AddError(TEXT("one of the function graphs did not come out, so nothing below proves anything"));
		return false;
	}

	// A function's name is its graph's; the compile below is what turns one into the other.
	const FName Generated = GeneratedGraph->GetFName();
	const FName ByValueName = ByValueGraph->GetFName();
	const FName MutableName = MutableGraph->GetFName();

	FKismetEditorUtilities::CompileBlueprint(Blueprint);
	if (!TestNotNull(TEXT("the Blueprint compiled"), Blueprint->GeneratedClass.Get()))
	{
		return false;
	}

	// The first parameter of a compiled function, or null.
	auto FindEventDataParm = [&Blueprint](FName FunctionName) -> const FProperty*
	{
		const UFunction* const Func = Blueprint->GeneratedClass->FindFunctionByName(FunctionName);
		if (!Func)
		{
			return nullptr;
		}
		for (TFieldIterator<FProperty> It(Func); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
		{
			if (!It->HasAnyPropertyFlags(CPF_ReturnParm))
			{
				return *It;
			}
		}
		return nullptr;
	};

	const FProperty* const GeneratedParm = FindEventDataParm(Generated);
	if (!TestNotNull(TEXT("the generated function has an event data parameter"), GeneratedParm))
	{
		return false;
	}

	TestEqual(TEXT("the generated event data parameter is a const reference"),
		(int32)FNDCBinder::GetEventDataPassing(GeneratedParm),
		(int32)ENDCEventDataPassing::ByConstReference);

	// And it is still a binding: the shape has to pass the same signature check the write path applies.
	FNDCBinder Writer;
	Writer.SetEventDataTypeUnchecked(EventData);
	const UFunction* const GeneratedFunc = Blueprint->GeneratedClass->FindFunctionByName(Generated);
	TestTrue(TEXT("and the generated function binds"),
		Writer.IsValidValueFunction(GeneratedFunc, ENDCVariableType::Vector));

	FNDCAccessContextInst Context;
	Context.AccessContext.InitializeAs(FNDCAccessContext::StaticStruct());
	FNDCAccessContext& Target = Context.GetChecked<FNDCAccessContext>();
	Target.Location = FVector::OneVector;
	const FNDCAccessContext Input;
	const FNDCContextBinding Row = FNDCContextBinding::Make(TEXT("Location"), Generated);
	Writer.ApplyContextBinding(Row, Context, Blueprint->GeneratedClass->GetDefaultObject(), FConstStructView::Make(Input));
	TestEqual(TEXT("generated Blueprint getter supplies its return value"), Target.Location, FVector::ZeroVector);

	if (const FProperty* const ByValueParm = FindEventDataParm(ByValueName))
	{
		TestEqual(TEXT("a plain struct pin compiles to a by-value parameter"),
			(int32)FNDCBinder::GetEventDataPassing(ByValueParm),
			(int32)ENDCEventDataPassing::ByValue);
	}
	else
	{
		AddError(TEXT("the by-value control has no parameter, so it proves nothing"));
	}

	if (const FProperty* const MutableParm = FindEventDataParm(MutableName))
	{
		TestEqual(TEXT("a reference pin without const compiles to a mutable reference"),
			(int32)FNDCBinder::GetEventDataPassing(MutableParm),
			(int32)ENDCEventDataPassing::ByMutableReference);
		TestFalse(TEXT("and is refused as a binding, which is why const cannot be left to the author"),
			Writer.IsValidValueFunction(Blueprint->GeneratedClass->FindFunctionByName(MutableName), ENDCVariableType::Vector));
	}
	else
	{
		AddError(TEXT("the mutable-reference control has no parameter, so it proves nothing"));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderGraphSurfaceTest,
	"NDCBinder.Editor.GraphSurface",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FNDCBinderGraphSurfaceTest::RunTest(const FString& Parameters)
{
	// The writer: ownable by a Blueprint, not assemblable in one.
	const UScriptStruct* const Writer = FNDCBinder::StaticStruct();
	TestTrue(TEXT("a Blueprint may still declare a writer variable of its own"),
		UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Writer));
	FEdGraphPinType BinderPin;
	BinderPin.PinCategory = UEdGraphSchema_K2::PC_Struct;
	BinderPin.PinSubCategoryObject = FNDCBinder::StaticStruct();
	const FName Name = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("NDCGraphTest"));
	UBlueprint* BP = FKismetEditorUtilities::CreateBlueprint(UObject::StaticClass(), GetTransientPackage(), Name, BPTYPE_Normal);
	if (!BP || !TestTrue(TEXT("create binder variable"), FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Writer"), BinderPin)))
	{
		return false;
	}
	FEdGraphPinType EventsPin;
	EventsPin.PinCategory = UEdGraphSchema_K2::PC_Struct;
	EventsPin.PinSubCategoryObject = FNDCAccessContext::StaticStruct();
	EventsPin.ContainerType = EPinContainerType::Array;
	FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Events"), EventsPin);
	UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, TEXT("WriteEvents"), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
	FBlueprintEditorUtils::AddFunctionGraph(BP, Graph, true, static_cast<UFunction*>(nullptr));
	FKismetEditorUtilities::CompileBlueprint(BP);

	// Use registered spawners with the engine's struct initialization delegates. Both
	// views have a Blueprint. Only the graph context supplies a specific graph.
	const auto& Actions = FBlueprintActionDatabase::Get().GetAllActions();
	for (UScriptStruct* Type : { FNDCBinder::StaticStruct(), FNDCAccessContext::StaticStruct() })
	{
		int32 Matched = 0;
		for (const auto& Entry : Actions)
		{
			for (const auto& Candidate : Entry.Value)
			{
				const auto* Spawner = Cast<UBlueprintFieldNodeSpawner>(Candidate.Get());
				if (!Spawner || Spawner->GetField().ToUObject() != Type)
				{
					continue;
				}
				FBlueprintActionInfo Action(Entry.Key.ResolveObjectPtr(), Spawner);
				const auto* Node = Action.GetNodeClass();
				if (Node != UK2Node_MakeStruct::StaticClass() && Node != UK2Node_BreakStruct::StaticClass())
				{
					continue;
				}
				++Matched;
				for (bool bContext : { false, true })
				{
					FBlueprintActionFilter Filter;
					Filter.Context.Blueprints.Add(BP);
					if (bContext)
					{
						Filter.Context.Graphs.Add(Graph);
					}
					TestEqual(FString::Printf(TEXT("%s for %s in %s"), *Node->GetName(), *Type->GetName(),
						bContext ? TEXT("graph") : TEXT("palette")), Filter.IsFiltered(Action), Type == Writer);
				}
			}
		}
		TestEqual(FString::Printf(TEXT("registered make and break for %s"), *Type->GetName()), Matched, 2);
	}

	UClass* WriteClass = FindObject<UClass>(nullptr, TEXT("/Script/NDCBinderUncooked.K2Node_NDCWriteToDataChannel"));
	if (!TestNotNull(TEXT("single write node"), WriteClass))
	{
		return false;
	}
	const auto* Schema = GetDefault<UEdGraphSchema_K2>();
	auto ReadVariable = [&](FName Variable)
	{
		auto* Get = NewObject<UK2Node_VariableGet>(Graph);
		Get->VariableReference.SetSelfMember(Variable);
		Graph->AddNode(Get);
		Get->CreateNewGuid();
		Get->AllocateDefaultPins();
		return Get->GetValuePin();
	};
	auto* Single = NewObject<UK2Node_CallFunction>(Graph, WriteClass);
	auto* Many = NewObject<UK2Node_CallArrayFunction>(Graph);
	Many->SetFromFunction(UNDCBinderLibrary::StaticClass()->FindFunctionByName(TEXT("WriteManyToDataChannel")));
	for (auto* Node : { Single, static_cast<UK2Node_CallFunction*>(Many) })
	{
		Graph->AddNode(Node);
		Node->CreateNewGuid();
		Node->AllocateDefaultPins();
		auto* Pin = Node->FindPinChecked(TEXT("Binder"));
		TestFalse(TEXT("binder cannot split"), Schema->CanSplitStructPin(*Pin));
		TestTrue(TEXT("connect the binder variable"), Schema->TryCreateConnection(ReadVariable(TEXT("Writer")), Pin));
	}
	TestTrue(TEXT("single input is a wildcard before expansion"),
		Single->FindPinChecked(TEXT("EventData"))->PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard);
	TestTrue(TEXT("connect event array"), Schema->TryCreateConnection(ReadVariable(TEXT("Events")), Many->FindPinChecked(TEXT("EventData"))));
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (!TestEqual(TEXT("one function entry"), Entries.Num(), 1))
	{
		return false;
	}
	TestTrue(TEXT("run single write"), Schema->TryCreateConnection(Entries[0]->FindPinChecked(UEdGraphSchema_K2::PN_Then), Single->GetExecPin()));
	TestTrue(TEXT("run batch write"), Schema->TryCreateConnection(Single->GetThenPin(), Many->GetExecPin()));
	FKismetEditorUtilities::CompileBlueprint(BP);
	TestTrue(TEXT("both connected nodes compile with empty single event data"), BP->Status != BS_Error);

	for (const UScriptStruct* const Row : { FNDCVariableBinding::StaticStruct(), FNDCContextBinding::StaticStruct() })
	{
		TestFalse(FString::Printf(TEXT("%s is not offered as a Blueprint variable type"), *Row->GetName()),
			UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Row));
		TestFalse(FString::Printf(TEXT("%s has no Make node"), *Row->GetName()),
			UK2Node_MakeStruct::CanBeMade(Row));
		TestTrue(FString::Printf(TEXT("%s is still usable on a pin, which is what internal use means"), *Row->GetName()),
			UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Row, /*bForInternalUse*/ true));
	}

	// The enums: no internal-use lever exists for a UEnum, so the only answer is not being a BP type.
	for (const UEnum* const Enum : { StaticEnum<ENDCVariableType>(), StaticEnum<ENDCValueSource>() })
	{
		TestFalse(FString::Printf(TEXT("%s is not offered as a Blueprint variable type"), *Enum->GetName()),
			UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Enum));
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderContextEnableFlagTest,
	"NDCBinder.Editor.ContextEnableFlag",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FNDCBinderContextEnableFlagTest::RunTest(const FString& Parameters)
{
	auto Flag = [](const UScriptStruct* Struct, const TCHAR* FieldName)
	{
		return FNDCBinder::ResolveContextFieldEnableFlag(Struct, Struct->FindPropertyByName(FieldName));
	};

	const UScriptStruct* const Context = FNDCAccessContext::StaticStruct();
	TestEqual(TEXT("a field that states its gate gets the one it states"),
		Flag(Context, TEXT("SystemToSpawn")), FName(TEXT("bOverrideSystemToSpawn")));
	TestEqual(TEXT("no name convention for a field without metadata"),
		Flag(Context, TEXT("Location")), NAME_None);
	TestEqual(TEXT("a gate is not itself a field with a gate"),
		Flag(Context, TEXT("bOverrideLocation")), FName(NAME_None));
	TestEqual(TEXT("and an input with no gate at all resolves to nothing"),
		Flag(Context, TEXT("bReturnExistingSystems")), FName(NAME_None));

	TestEqual(TEXT("an unrelated struct supplies no inline checkbox"),
		Flag(FNiagaraDataChannelSearchParameters::StaticStruct(), TEXT("Location")), FName(NAME_None));

	return true;
}

/**
 * What a paste into a payload row carries, and what it must not.
 *
 * A row's name and type are the channel's, synced onto it and never authored. The clipboard holds a
 * whole row including those, so the one thing this cannot be allowed to do is move them: a row that
 * took its name from a paste would collide with the row that name belongs to, and the next sync would
 * be handed an array with two of one and none of the other.
 *
 * Falsified by dropping each of the three repairs and by accepting text that is not a row.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderRowPasteTest,
	"NDCBinder.Editor.RowPaste",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FNDCBinderRowPasteTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;

	// What Copy puts on the clipboard: a row bound to a getter, with constants of more than one type
	// sitting on it, so the test can tell "the whole row travelled" from "the live value did".
	FNDCVariableBinding Copied;
	Copied.VarName = TEXT("MuzzlePosition");
	Copied.Type = ENDCVariableType::Position;
	Copied.EnumDef = StaticEnum<ENDCValueSource>();
	Copied.Source = ENDCValueSource::Function;
	Copied.BoundFunction = TEXT("GetMuzzlePosition");
	Copied.BoundEventDataField = TEXT("Origin");
	Copied.VectorValue = FVector(1.0, 2.0, 3.0);
	Copied.FloatValue = 7.0;

	//~ MakeCopiedRowText, not an export written here: a test that exports its own way can only prove
	//~ the paste side reads what the TEST writes. That is what let a copy which wrote enums as display
	//~ names — "Event Data", with a space, from a PPF_PropertyWindow default — sit here green while
	//~ every event data binding was silently dropped on paste in the panel.
	const FString Clipboard = MakeCopiedRowText(Copied);
	TestFalse(TEXT("the row exports to something"), Clipboard.IsEmpty());

	// Pasted onto a row of a different name, a different type and a different enum — all three are
	// what must survive the paste unchanged.
	UEnum* const TargetEnum = StaticEnum<ENDCVariableType>();
	FString PastedText;
	TestTrue(TEXT("a copied row is accepted"),
		MakePastedRowText(Clipboard, TEXT("ImpactNormal"), ENDCVariableType::Float, TargetEnum, PastedText));

	FNDCVariableBinding Pasted;
	FNDCVariableBinding::StaticStruct()->ImportText(*PastedText, &Pasted, nullptr, PPF_None, GLog, FNDCVariableBinding::StaticStruct()->GetName());

	TestEqual(TEXT("the target keeps its own name"), Pasted.VarName, FName(TEXT("ImpactNormal")));
	TestEqual(TEXT("and its own type"), Pasted.Type, ENDCVariableType::Float);
	TestEqual(TEXT("and its own enum"), (const UEnum*)Pasted.EnumDef, (const UEnum*)TargetEnum);

	TestEqual(TEXT("the source travels"), Pasted.Source, ENDCValueSource::Function);
	TestEqual(TEXT("so does the function it names"), Pasted.BoundFunction, FName(TEXT("GetMuzzlePosition")));
	TestEqual(TEXT("and the field it names, which is live again if the row is switched back"),
		Pasted.BoundEventDataField, FName(TEXT("Origin")));
	TestEqual(TEXT("every constant travels, not just the one the source type reads"),
		Pasted.VectorValue, FVector(1.0, 2.0, 3.0));
	TestEqual(TEXT("including the one the target's type will read"), Pasted.FloatValue, 7.0);

	// The OTHER source, which the case above does not cover however many names it carries: a row whose
	// value comes from an event data field rather than a function. Both names travel either way, so
	// only the source says which of them is live — and a source that did not survive would leave the
	// row looking unbound with its binding still written on it.
	FNDCVariableBinding FromField;
	FromField.VarName = TEXT("ImpactPosition");
	FromField.Type = ENDCVariableType::Position;
	FromField.Source = ENDCValueSource::EventData;
	FromField.BoundEventDataField = TEXT("Location");

	FString FieldClipboard = MakeCopiedRowText(FromField);

	FString PastedFieldText;
	TestTrue(TEXT("a row bound to an event data field is accepted"),
		MakePastedRowText(FieldClipboard, TEXT("ImpactNormal"), ENDCVariableType::Vector, nullptr, PastedFieldText));

	FNDCVariableBinding PastedField;
	FNDCVariableBinding::StaticStruct()->ImportText(*PastedFieldText, &PastedField, nullptr, PPF_None, GLog, FNDCVariableBinding::StaticStruct()->GetName());

	TestEqual(TEXT("and arrives still reading the event data"), PastedField.Source, ENDCValueSource::EventData);
	TestEqual(TEXT("from the field it named"), PastedField.BoundEventDataField, FName(TEXT("Location")));

	// A path, which is what a nested binding stores and what a plain name would not catch: the dot
	// survives the export and comes back as one name rather than two.
	FromField.BoundEventDataField = TEXT("EffectContext.Origin");
	FieldClipboard = MakeCopiedRowText(FromField);
	if (TestTrue(TEXT("a nested binding is accepted too"),
		MakePastedRowText(FieldClipboard, TEXT("ImpactNormal"), ENDCVariableType::Vector, nullptr, PastedFieldText)))
	{
		FNDCVariableBinding PastedPath;
		FNDCVariableBinding::StaticStruct()->ImportText(*PastedFieldText, &PastedPath, nullptr, PPF_None, GLog, FNDCVariableBinding::StaticStruct()->GetName());
		TestEqual(TEXT("with its path intact"), PastedPath.BoundEventDataField, FName(TEXT("EffectContext.Origin")));
	}

	// Anything else on the clipboard leaves the row alone. Asked of the return value because that is
	// what stops the caller writing: a paste that half-applied would be worse than one that does
	// nothing.
	FString Untouched;
	TestFalse(TEXT("text that is not a row is refused"),
		MakePastedRowText(TEXT("just some text"), TEXT("ImpactNormal"), ENDCVariableType::Float, TargetEnum, Untouched));
	TestFalse(TEXT("an empty clipboard is refused"),
		MakePastedRowText(FString(), TEXT("ImpactNormal"), ENDCVariableType::Float, TargetEnum, Untouched));

	// The case the first version of this test missed, and it is the one that actually happens: the
	// clipboard usually holds ANOTHER property's exported value, not prose. A struct import accepts
	// any well-formed parentheses and skips the names it does not know, so each of these parsed as a
	// row in which nothing was set — and pasting one wiped the target down to its name and type.
	FVector Vector(1.0, 2.0, 3.0);
	FString VectorText;
	TBaseStructure<FVector>::Get()->ExportText(VectorText, &Vector, nullptr, nullptr, PPF_None, nullptr);
	TestFalse(TEXT("a vector copied from somewhere else is not a row"),
		MakePastedRowText(VectorText, TEXT("ImpactNormal"), ENDCVariableType::Float, TargetEnum, Untouched));

	TestFalse(TEXT("nor is a struct whose fields this one has never heard of"),
		MakePastedRowText(TEXT("(Radius=4.000000,bEnabled=True)"), TEXT("ImpactNormal"), ENDCVariableType::Float, TargetEnum, Untouched));
	TestFalse(TEXT("nor is an empty pair of parentheses"),
		MakePastedRowText(TEXT("()"), TEXT("ImpactNormal"), ENDCVariableType::Float, TargetEnum, Untouched));

	TestTrue(TEXT("and none of them leaves anything behind to write"), Untouched.IsEmpty());

	// A binding on its own, which is what a context row with no value of its own copies. Same format
	// as a whole row, so the two cross: a row copied anywhere can be pasted onto such a context row,
	// and only the binding is taken.
	const FBoundTo FunctionBinding{ ENDCValueSource::Function, TEXT("GetMuzzlePosition") };
	TestTrue(TEXT("a function binding survives the clipboard"),
		ParseBindingText(MakeBindingText(FunctionBinding)) == FunctionBinding);

	const FBoundTo FieldBinding{ ENDCValueSource::EventData, TEXT("Location") };
	TestTrue(TEXT("and so does one that reads the event data"),
		ParseBindingText(MakeBindingText(FieldBinding)) == FieldBinding);

	// The half that was silently lost until the copy stopped going through a property handle: the two
	// differ only by their source, so a source that does not survive makes them the same binding.
	const FBoundTo SameNameOtherSource{ ENDCValueSource::EventData, TEXT("GetMuzzlePosition") };
	TestTrue(TEXT("the source is carried, not just the name"),
		ParseBindingText(MakeBindingText(SameNameOtherSource)) != FunctionBinding);

	TestTrue(TEXT("a copied ROW is readable as the binding on it"),
		ParseBindingText(Clipboard) == FBoundTo{ ENDCValueSource::Function, TEXT("GetMuzzlePosition") });

	// And anything that is not a binding says so, with no guard of its own: whatever the import does
	// not recognise leaves the source at Constant, which already means "nothing is bound here".
	TestFalse(TEXT("a vector from somewhere else carries no binding"),
		ParseBindingText(VectorText).IsBound());
	TestFalse(TEXT("nor does prose"), ParseBindingText(TEXT("just some text")).IsBound());
	TestFalse(TEXT("nor an empty clipboard"), ParseBindingText(FString()).IsBound());

	// Which member an unbound row copies as, and the reason a row exchanges values with the rest of
	// the editor at all: the text on the clipboard is the TYPE's, not the row's.
	TestEqual(TEXT("a position row copies the vector member"),
		ValuePropertyNameFor(ENDCVariableType::Position), FName(TEXT("VectorValue")));
	TestEqual(TEXT("and so does a vector row, which is why the two trade"),
		ValuePropertyNameFor(ENDCVariableType::Vector), ValuePropertyNameFor(ENDCVariableType::Position));
	TestEqual(TEXT("a float row copies its own"),
		ValuePropertyNameFor(ENDCVariableType::Float), FName(TEXT("FloatValue")));
	TestEqual(TEXT("an enum row copies the byte behind it"),
		ValuePropertyNameFor(ENDCVariableType::Enum), FName(TEXT("EnumValue")));

	// The two with no constant at all: nothing to copy as, so such a row falls back to copying itself.
	TestEqual(TEXT("a spawn info row has no value member"),
		ValuePropertyNameFor(ENDCVariableType::SpawnInfo), FName(NAME_None));
	TestEqual(TEXT("nor does an id row"),
		ValuePropertyNameFor(ENDCVariableType::ID), FName(NAME_None));
	TestEqual(TEXT("nor a type this writer cannot write"),
		ValuePropertyNameFor(ENDCVariableType::Unsupported), FName(NAME_None));

	// Pasting a VALUE onto a bound row unbinds it. The constant on a bound row is dead data the panel
	// does not show, so setting it and leaving the binding would be a paste that visibly did nothing.
	FNDCVariableBinding Bound;
	Bound.VarName = TEXT("ImpactPosition");
	Bound.Type = ENDCVariableType::Position;
	Bound.Source = ENDCValueSource::EventData;
	Bound.BoundEventDataField = TEXT("Location");

	const FName VectorMember = ValuePropertyNameFor(ENDCVariableType::Position);
	FString ValuePasted;
	if (TestTrue(TEXT("a vector is a value this row can take"),
		MakePastedValueText(Bound, VectorMember, VectorText, ValuePasted)))
	{
		FNDCVariableBinding AfterValue;
		FNDCVariableBinding::StaticStruct()->ImportText(*ValuePasted, &AfterValue, nullptr, PPF_None, GLog, FNDCVariableBinding::StaticStruct()->GetName());

		TestEqual(TEXT("the value lands"), AfterValue.VectorValue, FVector(1.0, 2.0, 3.0));
		TestEqual(TEXT("and the row is no longer bound"), AfterValue.Source, ENDCValueSource::Constant);
		TestEqual(TEXT("with what it was bound to left written on it, one pick from coming back"),
			AfterValue.BoundEventDataField, FName(TEXT("Location")));
		TestEqual(TEXT("and its identity untouched"), AfterValue.VarName, FName(TEXT("ImpactPosition")));
	}

	// What must NOT unbind a row: text that says nothing to its value member. Without this a vector
	// copied from anywhere unrelated would drop a binding and change nothing else.
	FString NotAValue;
	TestFalse(TEXT("a whole row is not a value"),
		MakePastedValueText(Bound, VectorMember, Clipboard, NotAValue));
	TestFalse(TEXT("nor is prose"),
		MakePastedValueText(Bound, VectorMember, TEXT("just some text"), NotAValue));
	TestFalse(TEXT("nor is an empty clipboard"),
		MakePastedValueText(Bound, VectorMember, FString(), NotAValue));
	TestFalse(TEXT("and a row with no constant at all takes no value"),
		MakePastedValueText(Bound, ValuePropertyNameFor(ENDCVariableType::SpawnInfo), VectorText, NotAValue));
	TestTrue(TEXT("none of which leaves anything to write"), NotAValue.IsEmpty());

	// Every name it hands out has to BE a member, or the row copies nothing and edits nothing while
	// looking perfectly fine — a GET_MEMBER_NAME_CHECKED away from silence.
	for (int32 Index = 0; Index < StaticEnum<ENDCVariableType>()->NumEnums(); ++Index)
	{
		const ENDCVariableType Each = (ENDCVariableType)StaticEnum<ENDCVariableType>()->GetValueByIndex(Index);
		const FName Member = ValuePropertyNameFor(Each);
		if (!Member.IsNone())
		{
			TestNotNull(*FString::Printf(TEXT("the member named for %s exists on the row"),
					*StaticEnum<ENDCVariableType>()->GetNameStringByIndex(Index)),
				FNDCVariableBinding::StaticStruct()->FindPropertyByName(Member));
		}
	}

	return true;
}

static TSharedPtr<IPropertyHandle> FindDetailsHandle(const TSharedRef<IPropertyRowGenerator>& Generator, const FProperty* Property)
{
	TArray<TSharedRef<IDetailTreeNode>> Nodes = Generator->GetRootTreeNodes();
	while (!Nodes.IsEmpty())
	{
		auto Node = Nodes.Pop();
		auto Handle = Node->CreatePropertyHandle();
		if (Handle && Handle->GetProperty() == Property)
		{
			return Handle;
		}
		TArray<TSharedRef<IDetailTreeNode>> Children;
		Node->GetChildren(Children);
		Nodes.Append(Children);
	}
	return nullptr;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderDetailsTransactionTest,
	"NDCBinder.Editor.DetailsTransactions",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNDCBinderDetailsTransactionTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;
	UClass* Host = FindObject<UClass>(nullptr, TEXT("/Script/NDCBinderTests.NDCBinderTestFunctionHost"));
	if (!TestNotNull(TEXT("test fixture class"), Host))
	{
		return false;
	}
	UObject* A = NewObject<UObject>(GetTransientPackage(), Host, NAME_None, RF_Transactional | RF_Transient);
	UObject* B = NewObject<UObject>(GetTransientPackage(), Host, NAME_None, RF_Transactional | RF_Transient);
	A->ProcessEvent(Host->FindFunctionByName(TEXT("PrepareFixture")), nullptr);
	auto* Property = CastFieldChecked<FStructProperty>(Host->FindPropertyByName(TEXT("Fixture")));
	FNDCBinder& First = *Property->ContainerPtrToValuePtr<FNDCBinder>(A);
	FNDCBinder& Second = *Property->ContainerPtrToValuePtr<FNDCBinder>(B);
	First.GetMutableContextBindingsUnchecked().Add(FNDCContextBinding::Make(TEXT("MissingInput"), TEXT("NoParams")));
	Second.DataChannel = First.DataChannel;
	const FName Flag(TEXT("bOverrideLocation"));
	Second.GetMutableContextBindingsUnchecked().Add(FNDCContextBinding::MakeBool(Flag, false));

	auto& Module = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
	auto Generator = Module.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs());
	auto Export = [&]()
	{
		FString Value;
		Property->ExportTextItem_Direct(Value, &First, nullptr, A, PPF_None);
		return Value;
	};
	const FString Before = Export();
	const bool bDirty = A->GetOutermost()->IsDirty();
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		Generator->SetObjects({ A });
		TestTrue(TEXT("the binder property is displayed"), FindDetailsHandle(Generator, Property).IsValid());
		TestEqual(TEXT("inspection preserves exported data"), Export(), Before);
		TestEqual(TEXT("inspection preserves dirty state"), A->GetOutermost()->IsDirty(), bDirty);
		TestTrue(TEXT("inspection leaves synchronization pending"), First.NeedsBindingSync());
	}
	First.SyncBindingsWithChannel();
	Second.SyncBindingsWithChannel();
	const FNDCVariableTarget Position{ TEXT("Position"), ENDCVariableType::Vector };
	if (!TestTrue(TEXT("the fixture includes the position payload"),
		First.GetBindings().Num() == 1 && Second.GetBindings().Num() == 1
		&& Position.Matches(First.GetBindings()[0]) && Position.Matches(Second.GetBindings()[0])))
	{
		return false;
	}
	First.GetMutableBindingsUnchecked()[0] = FNDCVariableBinding::MakeEventDataBinding(Position.Name, Position.Type, TEXT("Location"));
	Second.GetMutableBindingsUnchecked()[0] = FNDCVariableBinding::MakeFunctionBinding(Position.Name, Position.Type, TEXT("GetPosition"));
	Generator->SetObjects({ A, B });
	const auto Handle = FindDetailsHandle(Generator, Property);
	const auto Rows = Handle ? Handle->GetChildHandle(FNDCBinder::GetContextBindingsPropertyName()) : nullptr;
	if (!TestTrue(TEXT("sparse array property handle"), Rows.IsValid()))
	{
		return false;
	}
	const auto Payload = Handle->GetChildHandle(FNDCBinder::GetBindingsPropertyName());
	if (!TestTrue(TEXT("payload handle"), Payload.IsValid()))
	{
		return false;
	}
	const auto ResetPosition = MakePayloadRowReset(MakeShared<FBindingDefaults>(Payload.ToSharedRef()), Position);
	TestTrue(TEXT("both sources override the generated constant"), ResetPosition.IsResetToDefaultVisible(nullptr));
	const int32 BeforePayload = GEditor->Trans->GetQueueLength();
	ResetPosition.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset restores both generated rows and preserves the context"),
		Position.Matches(First.GetBindings()[0]) && Position.Matches(Second.GetBindings()[0])
		&& !First.GetBindings()[0].HasAuthoredContent() && !Second.GetBindings()[0].HasAuthoredContent()
		&& !ResetPosition.IsResetToDefaultVisible(nullptr) && First.FindContextBinding(TEXT("MissingInput")));
	if (TestEqual(TEXT("one payload reset transaction"), GEditor->Trans->GetQueueLength(), BeforePayload + 1))
	{
		GEditor->UndoTransaction();
		TestTrue(TEXT("undo restores both active sources"),
			First.GetBindings()[0].Source == ENDCValueSource::EventData && Second.GetBindings()[0].Source == ENDCValueSource::Function
			&& ResetPosition.IsResetToDefaultVisible(nullptr));
		GEditor->RedoTransaction();
		TestFalse(TEXT("redo restores the default state"), ResetPosition.IsResetToDefaultVisible(nullptr));
	}
	const auto Defaults = MakeShared<FContextDefaults>(Rows.ToSharedRef(), FNDCAccessContext_GameplayBurst::StaticStruct());
	const auto Reset = MakeContextRowReset(Defaults, Flag);
	TestFalse(TEXT("stored native false and absence show the same state"), Reset.IsResetToDefaultVisible(nullptr));
	TestNotNull(TEXT("inspection leaves the explicit value intact"), Second.FindContextBinding(Flag));
	TestFalse(TEXT("unrelated sources do not enable another arrow"),
		MakeContextRowReset(Defaults, TEXT("Location")).IsResetToDefaultVisible(nullptr));
	const int32 Length = GEditor->Trans->GetQueueLength();
	Defaults->SetBool(Flag, true);
	TestTrue(TEXT("first object gains a true override"), First.FindContextBinding(Flag) && First.FindContextBinding(Flag)->bBoolValue);
	TestTrue(TEXT("second object's existing override changes in place"), Second.GetContextBindings().Num() == 1
		&& Second.FindContextBinding(Flag) && Second.FindContextBinding(Flag)->bBoolValue);
	if (TestEqual(TEXT("multi-edit is one transaction"), GEditor->Trans->GetQueueLength(), Length + 1))
	{
		GEditor->UndoTransaction();
		TestTrue(TEXT("undo restores absence and explicit false"), !First.FindContextBinding(Flag)
			&& Second.FindContextBinding(Flag) && !Second.FindContextBinding(Flag)->bBoolValue);
		GEditor->RedoTransaction();
		TestTrue(TEXT("redo restores both values"), First.FindContextBinding(Flag) && First.FindContextBinding(Flag)->bBoolValue
			&& Second.FindContextBinding(Flag) && Second.FindContextBinding(Flag)->bBoolValue);
	}
	const int32 BeforeReset = GEditor->Trans->GetQueueLength();
	Reset.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset removes only the selected input"), !First.FindContextBinding(Flag)
		&& !Second.FindContextBinding(Flag) && First.FindContextBinding(TEXT("MissingInput")));
	TestFalse(TEXT("the arrow hides after reset"), Reset.IsResetToDefaultVisible(nullptr));
	TestTrue(TEXT("the checkbox follows the native default after reset"),
		ReadContextBool(Rows.ToSharedRef(), Flag, true) == ECheckBoxState::Checked
		&& ReadContextBool(Rows.ToSharedRef(), Flag, false) == ECheckBoxState::Unchecked);
	if (TestEqual(TEXT("multi-reset is one transaction"), GEditor->Trans->GetQueueLength(), BeforeReset + 1))
	{
		GEditor->UndoTransaction();
		TestTrue(TEXT("undo restores the overrides and arrow"), First.FindContextBinding(Flag)
			&& Second.FindContextBinding(Flag) && Reset.IsResetToDefaultVisible(nullptr));
		GEditor->RedoTransaction();
		TestFalse(TEXT("redo hides the arrow again"), Reset.IsResetToDefaultVisible(nullptr));
	}
	Defaults->SetBool(Flag, true);
	TestTrue(TEXT("manual edit enables reset"), Reset.IsResetToDefaultVisible(nullptr));
	Defaults->SetBool(Flag, false);
	TestTrue(TEXT("manual return to the default removes redundant rows on both objects"),
		!First.FindContextBinding(Flag) && !Second.FindContextBinding(Flag) && !Reset.IsResetToDefaultVisible(nullptr));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderContextResetTest,
	"NDCBinder.Editor.ContextReset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNDCBinderContextResetTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;
	auto& Module = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
	auto Generator = Module.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs());
	const FName Flag(TEXT("bOverrideLocation"));

	// The Blueprint variable default editor can provide a standalone struct without an archetype.
	auto Standalone = MakeShared<FStructOnScope>(FNDCBinder::StaticStruct());
	auto* StandaloneWriter = reinterpret_cast<FNDCBinder*>(Standalone->GetStructMemory());
	const auto* Type = FNDCAccessContext_GameplayBurst::StaticStruct();
	StandaloneWriter->DefaultAccessContext.AccessContext.InitializeAs(Type);
	StandaloneWriter->GetMutableContextBindingsUnchecked().Add(FNDCContextBinding::MakeBool(Flag, true));
	Generator->SetStructure(Standalone);
	const auto StandaloneRows = FindDetailsHandle(Generator,
		FNDCBinder::StaticStruct()->FindPropertyByName(FNDCBinder::GetContextBindingsPropertyName()));
	if (!TestTrue(TEXT("standalone sparse array handle"), StandaloneRows.IsValid()))
	{
		return false;
	}
	const auto Baseline = MakeShared<FContextDefaults>(StandaloneRows.ToSharedRef(), Type);
	const auto Clear = MakeContextRowReset(Baseline, Flag);
	TestTrue(TEXT("standalone override can be cleared"), Clear.IsResetToDefaultVisible(nullptr));
	Clear.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("standalone reset removes the source and hides the arrow"),
		!StandaloneWriter->FindContextBinding(Flag) && !Clear.IsResetToDefaultVisible(nullptr));

	const auto Context = FindDetailsHandle(Generator,
		FNDCBinder::StaticStruct()->FindPropertyByName(GET_MEMBER_NAME_CHECKED(FNDCBinder, DefaultAccessContext)));
	if (!TestTrue(TEXT("standalone native context handle"), Context.IsValid()))
	{
		return false;
	}
	for (const auto& Row : DescribeContextRows(Type, {}))
	{
		const auto Reset = MakeContextRowReset(Baseline, Row.Field->GetFName(),
			Row.Mode == EContextMode::Native ? Context : nullptr, Row.Checkbox);
		TestFalse(*FString::Printf(TEXT("unmodified %s has no arrow"), *Row.Field->GetName()),
			Reset.IsResetToDefaultVisible(nullptr));
	}
	auto& Burst = StandaloneWriter->DefaultAccessContext.GetChecked<FNDCAccessContext_GameplayBurst>();
	const auto Cell = MakeContextRowReset(Baseline, TEXT("CellSizeOverride"), Context, TEXT("bOverrideCellSize"));
	Burst.bOverrideCellSize = true;
	TestTrue(TEXT("inline switch alone enables reset"), Cell.IsResetToDefaultVisible(nullptr));
	Burst.bOverrideCellSize = false;
	TestFalse(TEXT("unticking the switch restores the default"), Cell.IsResetToDefaultVisible(nullptr));
	Burst.CellSizeOverride = FVector(1.0);
	Burst.bOverrideCellSize = true;
	Burst.bForceAttachToOwningComponent = true;
	Cell.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset restores the native vector and switch without changing neighboring bits"),
		Burst.CellSizeOverride == FNDCAccessContext_GameplayBurst().CellSizeOverride
		&& !Burst.bOverrideCellSize && Burst.bForceAttachToOwningComponent && !Cell.IsResetToDefaultVisible(nullptr));

	const auto* Custom = FindObject<UScriptStruct>(nullptr, TEXT("/Script/NDCBinderTests.NDCBinderTestAccess"));
	if (!TestNotNull(TEXT("custom context type"), Custom))
	{
		return false;
	}
	const auto CustomDefaults = MakeShared<FContextDefaults>(StandaloneRows.ToSharedRef(), Custom);
	const FName Independent(TEXT("bIndependent"));
	const auto Toggle = MakeContextRowReset(CustomDefaults, Independent);
	CustomDefaults->SetBool(Independent, false);
	TestTrue(TEXT("false overrides a native true"), Toggle.IsResetToDefaultVisible(nullptr));
	CustomDefaults->SetBool(Independent, true);
	TestTrue(TEXT("manual true removes a redundant override"), !Toggle.IsResetToDefaultVisible(nullptr)
		&& !StandaloneWriter->FindContextBinding(Independent));

	// Use a transient class so that inherited data never touches the native test CDO.
	UClass* Host = FindObject<UClass>(nullptr, TEXT("/Script/NDCBinderTests.NDCBinderTestFunctionHost"));
	if (!TestNotNull(TEXT("test fixture class"), Host))
	{
		return false;
	}
	auto* Property = CastFieldChecked<FStructProperty>(Host->FindPropertyByName(TEXT("Fixture")));
	const FName Name = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("NDCResetTest"));
	UBlueprint* Parent = FKismetEditorUtilities::CreateBlueprint(Host, GetTransientPackage(), Name, BPTYPE_Normal);
	if (!TestTrue(TEXT("transient parent class"), Parent && Parent->GeneratedClass))
	{
		return false;
	}
	UObject* Defaults = Parent->GeneratedClass->GetDefaultObject();
	Defaults->ProcessEvent(Host->FindFunctionByName(TEXT("PrepareFixture")), nullptr);
	auto* Template = Property->ContainerPtrToValuePtr<FNDCBinder>(Defaults);
	Template->DefaultAccessContext.AccessContext.InitializeAs(Type);
	auto& ParentBurst = Template->DefaultAccessContext.GetChecked<FNDCAccessContext_GameplayBurst>();
	ParentBurst.bForceAttachToOwningComponent = true;
	ParentBurst.bOverrideSystemToSpawn = true;
	Template->GetMutableContextBindingsUnchecked().Add(FNDCContextBinding::MakeBool(Flag, true));
	CastChecked<UBlueprintGeneratedClass>(Parent->GeneratedClass)->UpdateCustomPropertyListForPostConstruction();
	const FName ChildName = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("NDCResetChild"));
	UBlueprint* Derived = FKismetEditorUtilities::CreateBlueprint(Parent->GeneratedClass, GetTransientPackage(), ChildName, BPTYPE_Normal);
	if (!TestTrue(TEXT("transient child class"), Derived && Derived->GeneratedClass))
	{
		return false;
	}
	UObject* Child = Derived->GeneratedClass->GetDefaultObject();
	auto* Writer = Property->ContainerPtrToValuePtr<FNDCBinder>(Child);
	if (!TestNotNull(TEXT("the child class inherited the parent's explicit true"), Writer->FindContextBinding(Flag)))
	{
		return false;
	}
	Writer->GetMutableContextBindingsUnchecked().Insert(FNDCContextBinding::Make(TEXT("Location"), TEXT("GetLocation")), 0);
	Generator->SetObjects({ Child });
	const auto ChildHandle = FindDetailsHandle(Generator, Property);
	const auto ChildRows = ChildHandle ? ChildHandle->GetChildHandle(FNDCBinder::GetContextBindingsPropertyName()) : nullptr;
	if (!TestTrue(TEXT("child sparse array property handle"), ChildRows.IsValid()))
	{
		return false;
	}
	const auto ChildDefaults = MakeShared<FContextDefaults>(ChildRows.ToSharedRef(), Type);
	const auto Revert = MakeContextRowReset(ChildDefaults, Flag);
	TestFalse(TEXT("array order does not create an override"), Revert.IsResetToDefaultVisible(nullptr));
	ChildDefaults->SetBool(Flag, false);
	TestNotNull(TEXT("native false still overrides inherited true"), Writer->FindContextBinding(Flag));
	TestTrue(TEXT("changed inherited source enables reset"), Revert.IsResetToDefaultVisible(nullptr));
	Revert.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset restores explicit inherited true by name"), Writer->FindContextBinding(Flag)
		&& Writer->FindContextBinding(Flag)->bBoolValue && Writer->FindContextBinding(TEXT("Location"))
		&& !Revert.IsResetToDefaultVisible(nullptr));
	ChildDefaults->SetBool(Flag, false);
	ChildDefaults->SetBool(Flag, true);
	TestFalse(TEXT("manual return to the inherited constant hides the arrow"), Revert.IsResetToDefaultVisible(nullptr));
	SetContextSource(ChildRows.ToSharedRef(), Flag, {});
	TestTrue(TEXT("missing inherited source enables reset"), Revert.IsResetToDefaultVisible(nullptr));
	Revert.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset restores a removed inherited source"), Writer->FindContextBinding(Flag)
		&& !Revert.IsResetToDefaultVisible(nullptr));
	const auto ChildContext = ChildHandle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FNDCBinder, DefaultAccessContext));
	const auto Force = MakeContextRowReset(ChildDefaults, TEXT("bForceAttachToOwningComponent"), ChildContext);
	auto& ChildBurst = Writer->DefaultAccessContext.GetChecked<FNDCAccessContext_GameplayBurst>();
	TestFalse(TEXT("unchanged parent value takes precedence over native false"), Force.IsResetToDefaultVisible(nullptr));
	ChildBurst.bForceAttachToOwningComponent = false;
	TestTrue(TEXT("overridden parent value enables reset"), Force.IsResetToDefaultVisible(nullptr));
	Force.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset restores the parent value"), ChildBurst.bForceAttachToOwningComponent && !Force.IsResetToDefaultVisible(nullptr));

	const auto System = MakeContextRowReset(ChildDefaults, TEXT("SystemToSpawn"), ChildContext, TEXT("bOverrideSystemToSpawn"));
	TestTrue(TEXT("parent enables the inline switch"), ChildBurst.bOverrideSystemToSpawn && !System.IsResetToDefaultVisible(nullptr));
	ChildBurst.bOverrideSystemToSpawn = false;
	TestTrue(TEXT("disabling an inherited switch still allows reset"), System.IsResetToDefaultVisible(nullptr));
	System.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset restores the parent switch"), ChildBurst.bOverrideSystemToSpawn
		&& !System.IsResetToDefaultVisible(nullptr) && ParentBurst.bOverrideSystemToSpawn);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FNDCBinderPayloadResetTest,
	"NDCBinder.Editor.PayloadReset",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNDCBinderPayloadResetTest::RunTest(const FString& Parameters)
{
	using namespace NDCBinderCustomizationPrivate;
	UClass* Host = FindObject<UClass>(nullptr, TEXT("/Script/NDCBinderTests.NDCBinderTestFunctionHost"));
	if (!TestNotNull(TEXT("test fixture class"), Host))
	{
		return false;
	}
	auto* Property = CastFieldChecked<FStructProperty>(Host->FindPropertyByName(TEXT("Fixture")));
	const FName Name = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("NDCPayloadResetTest"));
	UBlueprint* Parent = FKismetEditorUtilities::CreateBlueprint(Host, GetTransientPackage(), Name, BPTYPE_Normal);
	if (!TestTrue(TEXT("transient parent class"), Parent && Parent->GeneratedClass))
	{
		return false;
	}

	const FNDCVariableTarget Hit{ TEXT("Hit"), ENDCVariableType::Position };
	const FNDCVariableTarget Mode{ TEXT("Mode"), ENDCVariableType::Enum, StaticEnum<ENDCValueSource>() };
	const FNDCVariableTarget Tint{ TEXT("Tint"), ENDCVariableType::LinearColor };
	const FNDCVariableTarget Count{ TEXT("Count"), ENDCVariableType::Int32 };
	auto* Template = Property->ContainerPtrToValuePtr<FNDCBinder>(Parent->GeneratedClass->GetDefaultObject());
	auto& Original = Template->GetMutableBindingsUnchecked();
	Original = {
		FNDCVariableBinding::MakeFunctionBinding(Hit.Name, Hit.Type, TEXT("GetHit")),
		FNDCVariableBinding::MakeFunctionBinding(Mode.Name, Mode.Type, TEXT("GetOtherMode"), StaticEnum<ENDCVariableType>()),
		FNDCVariableBinding::MakeEventDataBinding(Tint.Name, ENDCVariableType::Vector4, TEXT("Color")),
		FNDCVariableBinding::MakeFunctionBinding(Count.Name, Count.Type, NAME_None)
	};
	Original[3].Source = ENDCValueSource::Constant;
	Original[3].IntValue = 12;
	CastChecked<UBlueprintGeneratedClass>(Parent->GeneratedClass)->UpdateCustomPropertyListForPostConstruction();
	UObject* Child = NewObject<UObject>(GetTransientPackage(), Parent->GeneratedClass, NAME_None, RF_Transactional | RF_Transient);
	auto& Rows = Property->ContainerPtrToValuePtr<FNDCBinder>(Child)->GetMutableBindingsUnchecked();
	Rows = {
		FNDCVariableBinding::MakeEventDataBinding(Mode.Name, Mode.Type, TEXT("Mode"), Mode.Enum),
		FNDCVariableBinding::MakeFunctionBinding(Tint.Name, Tint.Type, TEXT("GetTint")),
		Original[0], Original[3]
	};

	auto& Module = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
	auto Generator = Module.CreatePropertyRowGenerator(FPropertyRowGeneratorArgs());
	Generator->SetObjects({ Child });
	const auto Handle = FindDetailsHandle(Generator, Property);
	const auto Payload = Handle ? Handle->GetChildHandle(FNDCBinder::GetBindingsPropertyName()) : nullptr;
	if (!TestTrue(TEXT("payload array handle"), Payload.IsValid()))
	{
		return false;
	}
	const auto Defaults = MakeShared<FBindingDefaults>(Payload.ToSharedRef());
	const auto ResetHit = MakePayloadRowReset(Defaults, Hit);
	Rows[2].VectorValue = FVector(9.0);
	TestFalse(TEXT("order and inactive constants do not expose an arrow"), ResetHit.IsResetToDefaultVisible(nullptr));
	Rows[2].Source = ENDCValueSource::EventData;
	Rows[2].BoundEventDataField = TEXT("Location");
	TestTrue(TEXT("a changed binding is resettable"), ResetHit.IsResetToDefaultVisible(nullptr));
	ResetHit.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset finds the parent function by target and leaves its neighbors alone"),
		Rows.Num() == 4 && Rows[2].Source == ENDCValueSource::Function && Rows[2].BoundFunction == TEXT("GetHit")
		&& !ResetHit.IsResetToDefaultVisible(nullptr) && Rows[0].IsBound() && Rows[1].IsBound());

	const auto ResetMode = MakePayloadRowReset(Defaults, Mode);
	ResetMode.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("a different enum falls back to the child's own schema"),
		Mode.Matches(Rows[0]) && Rows[0].Source == ENDCValueSource::Constant && !ResetMode.IsResetToDefaultVisible(nullptr));
	const auto ResetTint = MakePayloadRowReset(Defaults, Tint);
	ResetTint.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("a different logical type uses the fresh white constant"),
		Tint.Matches(Rows[1]) && Rows[1].Source == ENDCValueSource::Constant && Rows[1].ColorValue == FLinearColor::White
		&& !ResetTint.IsResetToDefaultVisible(nullptr));

	const auto ResetCount = MakePayloadRowReset(Defaults, Count);
	Rows[3].IntValue = 0;
	TestTrue(TEXT("a local zero overrides the parent's constant"), ResetCount.IsResetToDefaultVisible(nullptr));
	Rows[3].BoundFunction = TEXT("Inactive");
	Rows[3].IntValue = 12;
	TestFalse(TEXT("typing the default back hides the arrow"), ResetCount.IsResetToDefaultVisible(nullptr));
	Rows[3].IntValue = 7;
	ResetCount.OnResetToDefaultClicked(nullptr);
	TestTrue(TEXT("reset restores the inherited constant"), Rows[3].IntValue == 12 && !ResetCount.IsResetToDefaultVisible(nullptr));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
