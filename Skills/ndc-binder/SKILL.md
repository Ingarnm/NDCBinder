---
name: ndc-binder
display_name: NDC Binder
description: Details-panel binding and validation for Niagara Data Channel writes via FNDCBinder (Payload variables and Access Context getters). Load before embedding FNDCBinder in C++ or Blueprint, writing bound getter functions, or debugging NDCBinder compile/validation errors.
keywords:
  - ndc binder
  - niagara data channel
  - access context
  - property binding
---

# NDC Binder

Embeds a `FNDCBinder` struct on any `UObject` (GameplayCue, Ability, Component, Actor) to configure Niagara Data Channel payload and Access Context bindings in the Details panel instead of Blueprint graphs. Overview and screenshots: [README](../../README.md).

## Embedding and writing

- **C++:**
  - Declare `UPROPERTY(EditDefaultsOnly, Category = "Niagara Data Channel") FNDCBinder NDCBinder;`.
  - Optional constructor setup: `NDCBinder.InitEventDataType(FMyEventData::StaticStruct());` so bound getters can take `const FMyEventData&`.
  - Write: `NDCBinder.WriteToChannel(GetWorld(), this, FConstStructView::Make(EventData));`.
  - Declare C++ getter functions as `BlueprintNativeEvent` if Blueprint children may override them.
- **Blueprint:**
  - Add an **NDC Binder** variable, assign the Data Channel, optionally set **Advanced -> Event Data Type** (e.g. `GameplayCueParameters`).
  - Call **Write With NDC Binder** (1 element) or **Write Many With NDC Binder** (array; cheaper than `N` single writes). Leave `Event Data` unconnected if no row reads event data; `Owner` defaults to `Self`.

## Binding rules and limits

- Getters return a compatible value and are const or pure. Reject replicated functions, editor-only functions and delegate signatures. Allow zero parameters or one event struct of the declared type by value or const reference. **Create Binding** generates the const reference form. Both signatures receive an owned copy. Prefer direct event fields for simple reads.
- Preload soft references used to populate hard object fields. An unresolved nonempty path leaves the authored value unchanged and warns once. A valid null answer declines the write only for a required object input.
- Batches resolve one context from element zero. Group events by attachment, system and routing. Never reuse a live manual scope or pass it to another binder.
- **Supported row types (12):** `bool`, `int32`, `float`, `vector2D`, `vector`, `vector4`, `quat`, `linear color`, `position`, `enum`, `spawn info`, and `id`. Other channel variables show as unsupported and are skipped.
- **Event data paths:** Nested struct fields (e.g. `EffectContext.Origin`) are supported and stop at a struct; static array members cannot be bound directly (use a getter).

- Payload reset matches the parent by `FNDCVariableTarget` (name, logical type and enum). Without a match, restore a fresh unbound row with the same target. Only the active source and value control arrow visibility. Keep stale rows on the explicit repair path.

## Access Context & validation gotchas

- Use the channel's `NDCAccessContextInput` inventory. Persistent editable inputs use native widgets, including simple boolean edit conditions. A pre-existing source on an omitted input stays visible. There is no project hide list.
- Give each transient bool a separate checkbox. Compare its effective value with the inherited constant or native default. If there is no inherited source, manually returning to the default clears the sparse row. Existing redundant constants stay untouched on inspection. Other transient inputs such as Location and Owning Component are binding only.
- Reset to Default restores sources by input name. Compare persistent values and their inline edit conditions against the same context type on the parent, falling back to a freshly initialized context of the selected type. A function or event binding can itself be an override.
- **Override Location** is independent of Location. Keep it checked when the event position must win over the owning component. Missing location data can then select the origin. Never derive a gate from a field name or change a second input when binding.
- Opening Details preserves serialized values. Use **Sync channel rows** after a schema change. Authored rows with missing targets, incompatible logical types or a different enum require explicit repair or discard. Verify both compilation and asset validation.

## Verification

- Automation tests: `NDCBinder.` (including `NDCBinder.ChannelVariables.Sync`) and perf benchmark `NDCBinder.Performance.BindingOverhead` (also runnable from packaged game CLI via `NDCBinderBenchmark.h`).
