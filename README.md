# NDC Binder

Configure a Niagara Data Channel write in the Details panel.

`FNDCBinder` is a struct you embed in a UObject. The details panel reads the assigned channel and
produces one row per input: channel variables under *Payload*, access context fields under *Access
Context*. Each row holds a constant, or a binding to a field of the event data, or a binding to a
function on the owning class. Binding uses the engine's property-binding menu, the one UMG and
StateTree use.

![The details panel](Docs/details-panel.jpg)

## Requirements

| | |
| --- | --- |
| Engine | Verified on Unreal Engine 5.9. The previous release also supported 5.8, which has not been retested. |
| Plugin dependencies | Niagara, DataValidation |
| Module dependencies | Core, CoreUObject, Engine, Niagara |
| Project | Must compile C++: the plugin ships as source, with no prebuilt binaries |

The binder makes no assumption about its owner. Embed it in a GameplayCue, a Gameplay Ability, an
actor component or a plain actor.

## Setting one up in Blueprint

The project compiles the plugin, but authoring a binder needs no C++ of your own.

**1. Add a variable** of type **NDC Binder**.

**2. Assign the Data Channel** on the binder's header row. Rows appear immediately.

**3. Set Advanced → Event Data Type** to the struct you will pass to the write, such as
`GameplayCueParameters`. Skip this if your getters take no parameter.

**4. Fill the rows.** The chain icon opens the menu. Each row takes one of:

| Source | Cost at write time |
| --- | --- |
| a constant, typed into the row | nothing runs |
| a field of the event data | one member read |
| a function on this Blueprint | one reflected call |

**Create Binding** in the same menu writes a function with the right signature, binds the row to it
and opens it.

**5. Call Write With NDC Binder** where the effect should fire.

![The write node in a graph](Docs/blueprint-graph.jpg)

| Pin | |
| --- | --- |
| `Binder` | your binder variable |
| `Owner` | defaults to Self; bound functions are called on it |
| `Event Data` | your struct, connected directly. The pin is a wildcard. Leave it unconnected if no row reads event data |

**Write Many With NDC Binder** emits several elements in one write. Its `Event Data` is a wildcard
array. Element zero supplies the access context for the whole batch. Each payload reads its own
event. Group events by destination, attachment and system before batching. An empty batch writes
nothing. A type mismatch reports the first bad index. Missing data leaves field reads unset and
getters receive default arguments.

## From C++

```cpp
UPROPERTY(EditDefaultsOnly, Category = "Niagara Data Channel")
FNDCBinder NDCBinder;

AMyEffectActor::AMyEffectActor()
{
    // Optional: the struct bound functions take. Leave it unset and they take none.
    NDCBinder.InitEventDataType(FMyEventData::StaticStruct());
}

void AMyEffectActor::Fire(const FMyEventData& EventData)
{
    NDCBinder.WriteToChannel(GetWorld(), this, FConstStructView::Make(EventData));
}
```

Rows are authored in the panel either way. Declare getters `BlueprintNativeEvent` so Blueprint
children can override them.

For a manual batch, keep one `FNDCWriteScope` on the game thread and use the same binder for
`BeginWrite` and `WriteBindings`. Only indices in `[0, Count)` are valid. Close the scope before
reusing it. Writes to the same channel cannot nest. The guard covers the context getters too.

## Binding rules

A getter takes no argument or one event struct of the declared type.

```cpp
T Func();
T Func(const FEventData& EventData);
T Func(FEventData EventData);
```

| | |
| --- | --- |
| Signature | `const` or Pure. Not editor-only, replicated, or a delegate signature |
| Return type | matches the row's type. Nothing coerces, apart from a child struct sliced to its parent and a soft object reference resolved |
| Event data parameter | By value or const reference. **Create Binding** generates a const reference. Both use an owned reflected copy. Mutable references are refused. |

Row types are the twelve Niagara's own Blueprint writer covers: bool, int32, float, vector2D, vector,
vector4, quat, linear color, position, enum, spawn info and id. Any other channel variable shows as
unsupported and is skipped.

Event data fields may be **nested**, so a row can read `EffectContext.Origin`. A path stops at a
struct. A **static array** member cannot be bound at all: bind a getter returning the element you
mean.

## Reset to Default

Both Payload and Access Context show the standard arrow when the active source or value differs
from the default. Returning to that value manually hides the arrow. Each selected object uses
its own parent binder, and one undo restores the whole selection.

A payload row inherits the variable with the same name, logical type and enum definition,
regardless of array order. Without a matching parent row, reset restores a fresh unbound row
for that channel variable. It preserves the target and neighboring rows. Inactive values
remembered when switching sources do not affect the arrow. Conflicting rows keep their
explicit repair or discard action.

## Access Context

Only Niagara inputs marked `NDCAccessContextInput` participate. Editable persistent inputs use
native property widgets. A simple boolean `EditCondition` can put a persistent checkbox on its
field's row. Complex expressions stay with the property editor. Existing sources on otherwise
omitted inputs remain visible. The old project-level `HiddenContextFields` setting has been removed.

**Override Location** has its own checkbox and binding menu. It controls whether a supplied
location takes precedence over the owning component, including at the origin. Without an
owning component Niagara uses the location in either state. Clearing or breaking a location
binding leaves the flag alone. A checked override without a valid position can select the origin.

A transient boolean stores overrides in a sparse `FNDCContextBinding::MakeBool(Field, Value)`
row. A getter or event field replaces the constant. If there is no inherited source, returning
the checkbox to the native value removes its row. Existing constants equal to that default
are left untouched on inspection and show no reset arrow.

For native values the arrow uses a freshly initialized Niagara context when the parent has no
matching context type. A native value and its inline edit condition reset together. If a child
Blueprint turns off a switch enabled by its parent, the arrow stays clickable beside the
disabled value. A bound source still counts as a change, even when the displayed fallback
matches the default.
Resetting one input leaves neighboring inputs alone.

**Upgrading older data.** For projects with stored enable links, open the assets using the
intermediate plugin revision `6ec6c5c`. It understands both representations. For each linked
transient bool, add a true constant unless an explicit source already exists. Review conflicts,
leave persistent checkboxes alone, then resave and verify the assets before updating to this
revision. The native factories no longer take an enable-flag argument.

**Asset residency change.** When a soft reference drives a hard object field, preload the asset
and keep it resident for the lifetime of the effect. Writes never load the asset synchronously.
An empty reference is a null answer. An unresolved nonempty path warns once and preserves the
authored field, including on a required row.

Bound getters are ordinary: `USceneComponent* GetWeaponComponent(FGameplayCueParameters)` drives
Owning Component, `FVector GetImpactPosition(FGameplayCueParameters)` drives Location.

Transient inputs of other types, including `Owning Component` and `Location`, are binding only.

**Required** controls how an object input handles a valid null answer.

| Answer | Result |
| --- | --- |
| non-null | the field takes it |
| null, Required | the whole write is skipped |
| null, not Required | the authored value stands |

Only a genuine null answer declines a write. A broken binding never does: the row is skipped and the
authored value stands.

**Gated fields keep their checkbox.** A write never ticks `bOverrideSystemToSpawn` for you. Bind a
field whose checkbox is clear and the row is marked to say the channel will ignore it.

With nothing bound here, the write uses the access context as authored. A spatially bucketed channel
needs a location either set or bound.

## When a row goes stale

Rows store names, so renaming a getter or removing a channel variable leaves a row pointing at
nothing. Five things notice:

| Where | What it does |
| --- | --- |
| the bind menu | never offers a function that breaks a rule |
| the row | marked in the panel with the reason |
| **the Blueprint compiler** | **fails the compile of the asset holding the row** |
| Validate Assets, the commandlet | fails the asset, so a build stops |
| the write | skips the row and logs once per owner class and row |

Opening or refreshing Details leaves data unchanged. Assigning a channel populates its layout.
Choose **Sync channel rows** after editing the schema. Sync removes untouched orphans and
preserves authored conflicts, including a change of enum identity. Restore the original target
or discard the conflicting source and bind again. Clearing the channel retains the configuration.

## Benchmark

A benchmark ships with the plugin, so its costs do not have to be taken on trust. It measures a bound
row against the same work written by hand, a whole write against the parts it is made of, and one
write of several elements against the same elements written one at a time.

It runs in the editor as `NDCBinder.Performance.BindingOverhead`, and from a packaged game's command
line. See `NDCBinderBenchmark.h`.

## Modules

| Module | Type | Contents |
| --- | --- | --- |
| `NDCBinder` | Runtime | `FNDCBinder`, `FNDCVariableBinding`, `UNDCBinderLibrary` |
| `NDCBinderEditor` | Editor | details customization, compiler extension, asset validator |
| `NDCBinderUncooked` | UncookedOnly | the write node |
| `NDCBinderTests` | DeveloperTool | automation suite and benchmark |

## License

MIT — see [LICENSE](LICENSE).
