# Generated Rust and application CBOR

Follow a control from a native declaration to a browser action. For a
missing image, start with [graphics delivery](#hand-off-a-completed-image).
The two connections can progress independently.

```text
native declarations → schema → generated Rust

Iced → request → CBOR → native admission → system
  ↑                                         │
  └─ reducer ← reply, event or snapshot ────┘

Iced ← paired image and metadata ← Presentation ← retained product
```

## Canonical declarations and generator ownership

Edit the [system](../src/controller/application_systems.h) that owns the
operation. Method signatures define payloads and results. Native members
define defaults, budgets and bounds. [Composition](../src/controller/browser/schema/system_members.h)
gives a system its identity. The [materializer](../src/controller/browser/application_materializer.h)
checks requests and calls the matching method.

| Change | Follow |
| --- | --- |
| Accept another edit | [Field policy and settings](reflection.md#add-a-bounded-setting) |
| Publish a request or state change | [System boundary](reflection.md#add-an-endpoint-and-event) |
| Change a projection for all systems | [Binding generator](../src/controller/browser/bindings/application_bindings.cpp) |
| Change local state, labels or arrangement | [Presentation model](../src/frontend/iced/src/view_model) and [Studio](studio.md) |

### Generated replies and constraints

The [pending map](../src/frontend/iced/src/view_model/pending.rs) records the
operation under its correlation. The [reply handler](../src/frontend/iced/src/app/transport.rs)
uses that context to decode the result. A system event can update the same
state first. Only the correlated reply settles the request.

For a changed limit, trace the native member through the
[binding writer](../src/controller/browser/bindings/binding_writer.h) and
[settings projection](../src/controller/browser/bindings/projections/settings_emitter.h).
Check absent and explicit zero bounds separately. Check units at both ends
before changing the UI.

### Selection and training identity

[Model selection](../src/controller/contracts/model/model_selection.h)
relates settings to the complete request key. If a prepared artifact is
unexpectedly discarded, compare that key, the source and the inspection
device. A matching display name cannot establish that two runs have the
same weights.

A delayed action must still target the original [Live slot](../src/controller/contracts/workflow/live_slot_target.h)
and its membership version. For [Train Resume](reflection.md#extend-a-system-following-train-resume),
check inspection generation and the admitted session. Transferable weights
alone do not restore optimizer state or history.

### Generated controls

Use the generated setting or request type in the
[controller](../src/frontend/iced/src/app). The native owner decides
editability and catalog membership. The component decides how to display
the choice, keep a draft and show validation. Use [Studio](studio.md) to
change presentation.

### Schema admission

The [schema](../src/controller/browser/schema/application_schema.h) checks
endpoint signatures, reachable values, snapshot budgets, event delivery
and identity collisions. Inspect the declaring owner first when generation
fails. For mismatched peers check the
[fingerprint inputs](../src/controller/browser/schema/schema_fingerprint.h).
A matching protocol version alone does not establish compatible schemas.

## Generation and consumption

Run `./mmltk --generate-application-bindings`. The
[generator](../src/controller/browser/application_binding_generator.cpp)
produces Rust, the protocol marker and graphics declarations. The
[Rust module](../src/frontend/iced/src/generated.rs) includes the build
output. Correct a wrong value in the native declaration or a wrong
projection in the emitter, then regenerate.
[Build paths and dependencies](build.md#generated-bindings-and-dependency-maintenance)

## Record shapes

Choose the delivery path by the guarantee the caller needs. The
[record declarations](../src/controller/browser/client_record.h) own the
payloads, directions and bounds. [Rust decoding](../src/frontend/iced/src/protocol/records.rs)
checks received values before the model applies them.

| Need | Path |
| --- | --- |
| Establish current state on connect | Install a complete set of validated snapshots |
| Start work or obtain a result | Send an intent and track its reply |
| Deliver a frequent pointer update | Send compact input and preserve required ordering |
| Report a change independently of a caller | Publish an event with the appropriate delivery policy |
| Render pixels | Publish an image paired with its own metadata |

### Choose the projection

[Serialization](../src/frameworks/serialization/reflected_cbor.h) supports
named data for persistence and intent values, positional data for
snapshots, events and results, and a compact projection for bounded
interactions. Named maps can omit an absent optional. Positional records
retain the slot so later values cannot shift.

For a decode failure, identify the projection first. Compare the source
members, order and optional handling against the generated decoder. Keep
saved-file evolution separate from transport changes.

## File-dialog observations

1. A [native picker](../src/controller/services/file_dialog/file_dialog_system.cpp)
   resolves the target and validates the selected path within launch scope.
2. Browsing uses the displayed generation and revision. Stop can settle
   that generation while a directory load is pending.
3. The [reducer](../src/frontend/iced/src/view_model/file_dialog.rs)
   rejects conflicting observations and ignores stale ones. Check the
   original target when a result arrives after focus changes. Cancellation
   leaves the path intact.

See [file and folder selection](gui-interaction.md#file-and-folder-selection)
for local drafts, overwrite confirmation and navigation.

## Live capture and frame geometry

### Start and inventory

Check the admitted device and source dimensions. Available modes describe
possibilities. The running session establishes the coordinate system for
[crops](gui-interaction.md#models-and-crops).

### Capture and routing

Follow the [Live owner](../src/controller/subsystems/live) from source
admission to the joined analysis. Each crop refers to the same input
generation. Keep source identity through rescaling and map results back
before merging or editing.

### Paired image and timing

Read displayed geometry and labels from the metadata attached to that
image. A newer logical snapshot may already describe another frame.
Separate [capture, inference and display timing](gui-interaction.md#reading-live-ttd)
when investigating a stale view.

### Hold and collection

Holding a result pins a selection while capture continues. Track the
selected source, proposal decisions and saved geometry through
[review and sample publication](live-samples.md).

## Dataset operation snapshots

[Compilation progress](../src/controller/subsystems/system/dataset_system.h)
can refresh counters without replacing a retained inspection. A full
snapshot can refresh inspection at the same compile revision. In the
[reducer](../src/frontend/iced/src/view_model/reduction.rs), check generation
before revision. A late update cannot undo Stop or revive a finished run.
Explore export and the displayed preview advance independently.

For totals that look wrong, compare the reported unit and whether the
total is known. A diagnostic sequence number cannot order product state.

## CBOR encoding, limits and decoding

Check both the [record codec](../src/controller/browser/client_record.cpp)
and [browser framing](../src/frontend/iced/src/protocol/cbor.rs). A valid
frame still needs a known endpoint, unique fields, admissible values
and a supported payload shape. For compact input, consume borrowed bytes
during the receive callback or decode an owned record for later use.

## Connection, compatibility and failure behavior

### Admit a peer

1. The [loopback server](../src/frameworks/transport/browser_server.cpp)
   checks the session and Origin. Replacing a peer retires the old one.
2. The [browser host](../src/controller/browser/application_browser_host.cpp)
   sends current snapshots and a fresh input epoch.
3. The [connection](../src/frontend/iced/src/transport_connection.rs)
   holds outbound work until the bootstrap passes validation. Workspace
   input uses the admitted epoch. Stale callbacks cannot act for a new peer.

### Handle failure and backpressure

| Symptom | Inspect |
| --- | --- |
| A request fails while the connection stays healthy | The correlated application error and typed result decoder |
| Progress skips values | Transient updates can drop. Newer revisions can replace queued state. |
| The peer reconnects | Invalid framing, rejected essential input or an undeliverable required event can break continuity. Install current snapshots on reconnect. |
| Input applies to the wrong image | Check source, peer and document identity against [workspace input](gui-interaction.md#shared-immediate-workspace-input). |

Follow [event publication](../src/controller/browser/application_event_publisher.h),
[visual delivery](../src/controller/browser/visual_control_delivery.cpp) and
the [transport queue](../src/frameworks/transport/browser_record_ring.cpp)
to locate where a pending update was superseded.

### Hand off a completed image

[Presentation](../src/controller/presentation/native_presentation_writer.cpp)
retains the source while the graphics connection exchanges storage and
synchronization. Firefox samples a completed image. Iced interprets
the attached metadata. Wait for the last GPU reader before reusing
storage, including during browser replacement.
[Graphics ownership](gpu-execution.md)

## Boundary coverage

Exercise a valid request and a rejected one, a stale observation after
reconnect and pressure on required output. Check
[record framing](../src/controller/browser/tests/client_record.test.cpp),
[dispatch](../src/controller/browser/tests/application_browser_contract.test.cpp)
and [peer handling](../src/controller/browser/tests/application_browser_host.test.cpp).
For a UI change also run `./mmltk --test browser-app` and verify the
[packaged workspace](validation.md).
