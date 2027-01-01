# Reflected declarations and authoring

Use reflection to describe a value once. Keep work, resource ownership
and cancellation with the ordinary system that acts on it.

```text
member + default + constraints
          │
          ├── admission and CLI parsing
          ├── saved settings
          └── browser schema → generated Rust → Iced control
```

## Declare once, project structurally

Put the declaration in a self-contained header beside its owner. Include
the [reflection surface](../src/frameworks/reflection/reflected_declarations.h).
Register the record or enum in its namespace so argument-dependent lookup
finds its metadata. Check the complete reachable shape, including bases
and nested values. Keep storage, worker handles and callbacks private.

| When you need | Reuse |
| --- | --- |
| A smaller record whose names and types match the source | [Record projection](../src/frameworks/reflection/record_projection.h) |
| One destination per choice | [Enum bindings](../src/frameworks/reflection/record_projection.h) |
| Different paths or fixed values | [Member paths](../src/frameworks/reflection/include/mmltk/frameworks/reflection/member_path.h) and [static relations](../src/frameworks/reflection/include/mmltk/frameworks/reflection/member_relation.h) |
| A genuinely different external representation | An explicit conversion at the format boundary |

## Short annotation syntax

Place [annotations](../src/frameworks/reflection/declaration_annotations.h)
on the member and keep its default there. Choose [bounds](../src/frameworks/reflection/field_policy.h)
for the input domain. Check finiteness for floats, bytes for strings and
paths, and capacity for collections. A collection of strings needs both
a count bound and a per-element byte bound.

When a [policy assertion](../src/frameworks/reflection/reflected_field_policy.h)
fails, check the underlying type, duplicate or reversed limits, fixed
capacities and defaults, including inherited values. A workflow destination
also needs the workflow to reserve the directory. A path limit alone
cannot check that it is writable.

## Add a bounded setting

Follow the gallery column count in [Explore view state](../src/controller/contracts/workflow/view_state.h).

```cpp
MMLTK_MINIMUM(int, 1) MMLTK_MAXIMUM(int, kMaxExploreGridColumns) int grid_width = 3;
```

1. Add the member to the owning record. Check that
   [settings traversal](../src/controller/contracts/settings/settings_vocabulary.h)
   admits it as editable and [projection](../src/controller/contracts/settings/settings_projection.h)
   supplies the right scope and constraints.
2. Check the [saved representation](../src/controller/contracts/settings/gui_settings.cpp).
   Preserve custom keys and cross-field repair there. For a filtered or
   overlaid projection, check that each required destination has one source.
3. Run `./mmltk --generate-application-bindings`. Inspect the
   [generated output](build.md#generated-bindings-and-dependency-maintenance).
   Bind the typed value in the [view model](../src/frontend/iced/src/view_model/explore.rs).
   The [gallery](../src/frontend/iced/src/view/explore/gallery.rs) can offer
   fewer choices than the full valid range.
4. Exercise both bounds and a rejected edit. Load settings without the
   member, save a change and reopen it. Inspect the
   [rendered control](gui-inspection.md).

## Add an endpoint and event

Choose a [boundary annotation](../src/controller/contracts/application_boundary.h)
on a public method of the owning system. Use an intent when the caller
needs a reply. Use an interaction for bounded, frequent input. Give the
system one budgeted snapshot so a new peer can obtain current state.

Choose event delivery by asking what a receiver can miss. Progress
can be transient. A state update can replace an older revision of the same
state. A transition that cannot be reconstructed in sequence needs critical
delivery. Leave local notifications unannotated.

### Extend a system following Train Resume

1. Compare the [Training declarations](../src/controller/subsystems/train/training_system.h)
   with their [implementation](../src/controller/subsystems/train/training_system.cpp).
   Preparation restores saved settings. Resume checks the selected checkpoint
   before handing the admitted run to the training path.
2. Regenerate bindings. In the [workflow controller](../src/frontend/iced/src/app/workflows.rs)
   wait for the preparation reply and restored settings before submitting
   Resume. This prevents a new start with a stale draft.
3. Follow the [reducer](../src/frontend/iced/src/view_model/workflow.rs).
   A change event may arrive before the reply. Apply valid state updates
   independently, and settle the pending request only with its reply.
4. Check rejection before dispatch, failure after admission and restoration
   on reconnect. See [boundary coverage](application-wire.md#boundary-coverage).

### Detection and schema identity

A rename can affect stable identity. Reordering a record can change its
positional encoding. Check [schema admission](application-wire.md#schema-admission)
and deploy both endpoints together. Keep saved-file compatibility with
the format owner.

## Compact CLI declarations

Let [CLI scopes](../src/frameworks/reflection/cli_declarations.h) carry the
request type and path. Bind the member once. Keep public spellings, help
and aliases on the option. Use the [descriptor factories](../src/frameworks/reflection/reflected_descriptors.h)
for parsing and emission.

### Root options

Start with [root commands](../src/entrypoints/cli/cli_options.h). Use the
derived flag name when the public spelling follows the member. Supply
an explicit name for an independent CLI contract. Give an intentionally
hidden option a reason.

### Nested training options

In [RF-DETR options](../src/entrypoints/cli/rfdetr_cli_options.h) the
training scope descends through the request to the recipe, lane and
supervision records. Extend the closest scope so the descriptor still edits
the original request. Keep special parsers local to unusual input syntax.

### Audit and placement

Check descriptor coverage, collisions, repeated inputs, required options and
help output. Exercise parse and emission together where commands must round
trip. Check defaults separately for records with nontrivial construction.

## Local repetition and aliases

A local alias can shorten a long type. If two consumers walk the same
members, put the shared projection with the declaration. Keep checks for
missing destinations there so a future field change fails at the owner.

## Safe mechanical formatting

Use the [declaration formatter](validation.md#raw-cpd-and-declaration-formatting)
in preview mode first. Review relative lookup, conditional includes,
comments and module boundaries by hand. Preserve the order and types of
annotations. A repetition report alone cannot establish equivalent behavior.
