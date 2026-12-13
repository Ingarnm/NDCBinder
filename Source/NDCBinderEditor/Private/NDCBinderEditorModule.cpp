// NDCBinderEditorModule.cpp

#include "Modules/ModuleManager.h"
#include "BlueprintActionFilter.h"
#include "BlueprintFieldNodeSpawner.h"
#include "BlueprintGraphModule.h"
#include "K2Node_MakeStruct.h"
#include "K2Node_BreakStruct.h"
#include "PropertyEditorModule.h"
#include "NDCBinder.h"
#include "NDCBinderCustomization.h"
#include "NDCBinderCompilerExtension.h"

class FNDCBinderEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		FPropertyEditorModule& PropertyModule = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
		PropertyModule.RegisterCustomPropertyTypeLayout(
			FNDCBinder::StaticStruct()->GetFName(),
			FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FNDCBinderCustomization::MakeInstance));

		// A row that cannot run fails the compile of the Blueprint carrying it. Registered here, once,
		// rather than asked of every class that owns a writer — see UNDCBinderCompilerExtension.
		UNDCBinderCompilerExtension::Register();

		auto& Graph = FModuleManager::LoadModuleChecked<FBlueprintGraphModule>(TEXT("BlueprintGraph"));
		auto& Filter = Graph.GetExtendedActionMenuFilters().Add_GetRef(
			FBlueprintGraphModule::FActionMenuRejectionTest::CreateStatic(&RejectBinderAssembly));
		FilterHandle = Filter.GetHandle();
	}

	virtual void ShutdownModule() override
	{
		if (auto* Graph = FModuleManager::GetModulePtr<FBlueprintGraphModule>(TEXT("BlueprintGraph")))
		{
			Graph->GetExtendedActionMenuFilters().RemoveAll([this](const auto& Entry)
			{
				return Entry.GetHandle() == FilterHandle;
			});
		}
		if (FModuleManager::Get().IsModuleLoaded(TEXT("PropertyEditor")))
		{
			FPropertyEditorModule& PropertyModule = FModuleManager::GetModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
			PropertyModule.UnregisterCustomPropertyTypeLayout(FNDCBinder::StaticStruct()->GetFName());
		}
	}

private:
	static bool RejectBinderAssembly(const FBlueprintActionFilter&, FBlueprintActionInfo& Action)
	{
		const UClass* Node = Action.GetNodeClass();
		if (Node != UK2Node_MakeStruct::StaticClass() && Node != UK2Node_BreakStruct::StaticClass())
		{
			return false;
		}
		const auto* Spawner = Cast<UBlueprintFieldNodeSpawner>(Action.NodeSpawner);
		return Spawner && Spawner->GetField().ToUObject() == FNDCBinder::StaticStruct();
	}

	FDelegateHandle FilterHandle;
};

IMPLEMENT_MODULE(FNDCBinderEditorModule, NDCBinderEditor);
