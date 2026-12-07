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

- **Getter signatures:** Must be `T Func()` or `T Func(const FEventData& EventData)` (when Event Data Type is set), marked `const` or Pure, and NOT editor-only, replicated, or a delegate signature.
  - **Event Data parameter MUST be by `const` reference** (by value copies per call; mutable reference is refused). Use **Create Binding** in the Details menu because the graph editor cannot express const-ref struct parameters manually.
  - Return type must match the row type (only child-struct slicing to parent and soft-object-ref resolution coerce).
- **Supported row types (12):** `bool`, `int32`, `float`, `vector2D`, `vector`, `vector4`, `quat`, `linear color`, `position`, `enum`, `spawn info`, and `id`. Other channel variables show as unsupported and are skipped.
- **Event data paths:** Nested struct fields (e.g. `EffectContext.Origin`) are supported and stop at a struct; static array members cannot be bound directly (use a getter).

## Access Context & validation gotchas

- **`Transient` Access Context fields** (`Owning Component`, `Location`) have no serializable constant — they are bind-only. Spatially bucketed channels still need a location set or bound.
- **`Required` checkbox** (on object-valued fields): skips the entire write only on a genuine `nullptr` return; a broken binding does **not** decline the write (it skips the row and keeps the authored value).
- **Gated fields:** `NDCBinder` never flips `bOverrideSystemToSpawn` or similar gate booleans; binding a field with its gate unchecked displays a warning that the channel will ignore it.
- **Stale rows fail compilation and validation:** Renaming a getter or removing a channel variable fails **Blueprint compilation** and **Validate Assets** if the stale row holds a binding or typed value (delete it via the row's bin button). Stale empty rows are dropped silently.

## Verification

- Automation tests: `NDCBinder.` (including `NDCBinder.ChannelVariables.Sync`) and perf benchmark `NDCBinder.Performance.BindingOverhead` (also runnable from packaged game CLI via `NDCBinderBenchmark.h`).
