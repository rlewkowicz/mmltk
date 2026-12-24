# Generated Rust and application CBOR

[Wiki index](README.md) · [Declaration authoring](reflection.md) · [Generation and artifacts](build.md#generated-bindings-and-dependency-maintenance) · [GUI interaction](gui-interaction.md#typed-application-boundary)

Protocol **17** requires matching native host, generated bindings, Iced bundle
and cross-language fixtures. This page defines schema projection, records and
connection admission. Graphics ABI, saved settings and annotation documents
have independent formats.

## Canonical declarations and generator ownership

[ApplicationSystems](../src/controller/contracts/application_systems.h) names
nonowning system pointers. Their annotated methods, snapshots and event variants
define native vocabulary; the shell owns the systems, Rust owns presentation.
[Schema validation](../src/controller/browser/application_schema.h) and
[materialization](../src/controller/browser/application_materializer.h) derive
request decoding, direct dispatch, snapshots, replies, events and compact
interactions through C++26 reflection. [Reflection authoring](reflection.md)
defines declaration syntax; there is no source scanner or parallel inventory.

The compiled [binding generator](../src/controller/browser/application_binding_generator.cpp)
emits:

- Objects, enums, variants, named/transport codecs, bounds, defaults,
  settings/catalog relationships and presentation metadata.
- Stable system/endpoint/event/field IDs, request builders, interaction opcodes,
  the lookup from each intent or interaction endpoint to its owning system,
  and the schema fingerprint.
- Exhaustive [outer routing/projection traits](../src/controller/browser/application_outer_routing_emitter.h)
  and Bootstrap completeness.
- [Visual observations](../src/controller/browser/application_visual_projection_emitter.h)
  and typed training/evaluation scalar selectors.
- The separate data-only [Firefox graphics ABI](../src/controller/browser/application_workspace_abi_emitter.h).

Booleans, fixed-width integers and floating-point values retain typed Rust
equivalents. Native strings and paths project to `String`; static catalog text
can use `Cow<'static, str>`. Optionals become `Option`, fixed arrays retain their
length, and variable/fixed-capacity sequences use `Vec` with generated bounds.
Byte buffers and byte arrays use distinct byte-string wrappers. Structs and
variants get generated codecs, including inherited reflected members. Unsupported
shapes and projected Rust symbol collisions fail generation.

The canonical [model selection key](../src/controller/contracts/model_selection_types.h)
contains workflow, source, input kind, preset, resolution, scratch mode and
class-layout path. [Member relations](../src/controller/contracts/model_selection.h)
cover every reflected key field exactly once. Train projects `from_scratch` from
its request; the other workflows supply a typed constant false. Native projection,
generated Rust selection, settings field identities and dialog derivation consume
that same relation. Constants have no invented editable settings field. Artifact
path and inspection device remain separate projected facts; a draft projection
does not authorize a prepared model. Iced compares the complete generated identity
when retaining preparation, continuation and pending actions.

Training records carry the pass purpose and evaluated weights. A reflected
member relation projects record scope, model ID and weights into the same
metric source in C++ and generated Rust. Live progress and chart history use
that identity independently. [Metric contract](../src/backend/models/rfdetr/contract/training_metrics.h)
· [Pass records and history](rfdetr-workflows.md#live-training-progress)

The generator also derives workflow-specific loading and Output controls from
their native settings groups. Each bound field carries its value, constraint
and typed edit. The Output binding borrows values from an available settings
draft. Its field identity also selects the matching file dialog before a draft
is installed.
Train, Validate, Predict, Export and Explore use the same Output component.
[Generator](../src/controller/browser/application_binding_generator.cpp) · [Output component](../src/frontend/iced/src/view/workflow/output.rs)

The source-kind annotations on Predict's compiled dataset, image and video
paths supply both native path selection and the generated Rust field and
dialog identities. Iced uses those bindings for editing and browsing the
selected source. [Source declarations](../src/controller/contracts/source_selection.h)

The generator derives color-range members and HSV channels from the native
annotation types. Annotation and image-assist controls use those selectors
to edit values. The annotation scene carries the class palette used by the
viewer and its properties editor. [Annotation declarations](../src/controller/contracts/annotation.h) · [Binding generator](../src/controller/browser/application_binding_generator.cpp)

The generated deployment settings expose optional build and calibration
presence separately from their descendant fields. Reading an absent parent
projects native defaults. A descendant edit materializes missing parents from
those defaults. Enabling an existing parent preserves its values. A calibration
file-dialog result is accepted only while its workflow still has the selected
source and parent. These bindings let the shared Iced card use the native
choices and constraints. [Settings relationships](../src/controller/contracts/settings_vocabulary.h) · [Dialog admission](../src/controller/services/settings/settings_system.cpp) · [Deployment controls](gui-interaction.md#precision-selection)

Schema validation checks endpoint signatures, projectable types, field
constraints, defaults, catalog and settings relationships, visual projections,
and identity collisions. An endpoint is an annotated public ordinary instance
method, with zero or one by-value request and a by-value result. An interaction
requires one request and a void result; it cannot also be an intent. Snapshots
have declared bounded payloads. Each event belongs to its owner's reflected
variant and has exactly one supported delivery policy; latest-state events
require a state revision. Fixed-text rules include their declared capacity,
termination/tail, and character constraints.

Stable identities derive from canonical owner/member names; request field IDs
derive from the endpoint and field name, and settings IDs from their paths.
The two-word schema fingerprint covers more than the protocol integer: it
includes types, field order and constraints, defaults, endpoint and event
policies, compact opcode order, catalogs/settings relationships, and visual
projections. A declaration rename or reordered positional layout can therefore
change compatibility even while the package protocol remains 17.

## Generation and consumption

[Browser CMake](../src/controller/browser/CMakeLists.txt) compiles the generator
against declaration-only schema/composition and serialization dependencies.
Canonical declarations and emitters are custom-command inputs. The generator
writes temporary files, flushes, then atomically renames each graphics projection,
bindings file and package marker. The three replacements are not one transaction.
Exceptions report `application binding generation failed` and exit unsuccessfully.

[Frontend CMake](../src/frontend/iced/CMakeLists.txt) sets
`MMLTK_APPLICATION_BINDINGS_PATH`; [generated.rs](../src/frontend/iced/src/generated.rs)
includes it. Native fixtures emit server records; the generated-boundary
[Rust fixture](../src/frontend/iced/src/bin/protocol_v17_client_fixture.rs) emits
client records. Both wrapper generation commands use
`mmltk_protocol_v17_generation`. [Build generation](build.md#generated-bindings-and-dependency-maintenance)
owns commands, paths, fixtures, packaging and Firefox invalidation. Generated
Rust stays in build output: change canonical inputs and regenerate through
`./mmltk`. Generation alone does not establish runtime acceptance.

The [Studio compiler](build.md#studio-site-compiler) generates a second Rust
module for local views. It uses the application projection through typed
[inputs and capabilities](studio.md). Template actions, local state, widget
IDs and style names add no wire fields. Extend the native declaration for
a new domain fact or command.

## Record shapes

[client_record.h](../src/controller/browser/client_record.h) owns the outer
vocabulary and budgets;
[client_record.cpp](../src/controller/browser/client_record.cpp) owns its codec.
Ordinary records use the named CBOR envelope
`{"kind": "RecordName", "payload": {...}}`. The writer emits `kind` before
`payload`, and the Rust server-record preflight requires that prefix. Payload
members use their canonical snake_case names. The notation here describes CBOR
values, not JSON bytes.

| Record | Direction | Named payload members and meaning |
| --- | --- | --- |
| `Intent` | Client → native | `protocol_version`, nonzero `correlation`, nonzero `endpoint_id`, `fields`; each field is `{field_id, value}` with a unique nonzero ID |
| `Bootstrap` | Native → client | `protocol_version`, two-word `schema_fingerprint`, nonzero `input_epoch`, and `snapshots` containing unique `{system_id, value}` records |
| `IntentReply` | Native → client | `protocol_version`, `correlation`, and exactly one of `result` or `error`; absent optional members are omitted |
| `SystemEvent` | Native → client | `protocol_version`, `system_id`, `event_id`, `delivery`, `state_revision`, and `value` |
| `InteractionRejected` | Native → client | `protocol_version`, `endpoint_id`, and `error` |
| `IntegrationControl` | Both, with direction checks | `protocol_version` and the canonical integration `receipt`; handled by the installed acceptance integration gate |

An error is `{category, detail}`. Categories are the declared
`InvalidIntent`, `Busy`, `Unavailable`, and `Failed` values. A successful void
intent returns an empty object as its result. A reply's pending correlation
identifies the generated result type; the reply does not carry another endpoint
inventory. Unknown request fields, duplicate identities, missing required
values, unknown record members, invalid constraints, or incompatible types are
rejected.

Inside snapshot/event `value` and reply `result` fields, reflected domain objects use
**positional arrays in canonical member order**, including a null slot for each
absent optional. Generated decoders enforce the exact number of members and
their constraints. Nested structs follow that projection; enums use their
canonical symbol as CBOR text, and variants use named `kind`/`payload` maps
with the canonical alternative name. Opaque relation storage retains
its defined named representation. Ordinary intent field values use the named
request projection. This distinction is implemented by
[reflected_cbor.h](../src/frameworks/serialization/reflected_cbor.h), rather than
by handwritten field lists. Transport positions do not change persisted files.

Interactions use a different top-level form: `[opcode, payload_bytes]`.
`opcode` is the zero-based interaction position derived from canonical endpoint
order; the byte string contains the generated compact request encoding.
Bootstrap already established protocol/schema identity, so this envelope does
not repeat either the protocol version or the stable endpoint ID. The native
codec resolves the opcode back to the endpoint and decodes a borrowed byte
view. Its owned fixture/diagnostic route uses that same ingress decoder.
A named `Interaction` envelope is deliberately rejected at ingress.

Within the compact request, reflected objects are exact-length member arrays,
optionals are null or their value, enums use their declared underlying integer,
and variants are `[alternative_index, value]`. Fixed arrays and bounded
`inplace_vector` sequences remain arrays; numeric/boolean scalars retain CBOR
scalar encodings. This restricted shape excludes strings, arbitrary vectors,
byte-sequence members and opaque relations. Schema generation rejects an
unsupported interaction request rather than providing a dynamic fallback.

Workspace mouse fields retain fractional coordinates, optional coordinates for
an empty workspace, modifiers, buttons, click counts, wheel units/deltas, and
source/peer/document identity. Replaceable interaction scheduling is local
queue policy, not an extra wire bit. The [GUI input reference](gui-interaction.md#shared-immediate-workspace-input)
owns ordering and retained component behavior.

## File-dialog observations

`FileDialogOpen` identifies a declared settings field or a workflow-specific
model artifact target. The native catalog resolves its mode, title and filter.
An active snapshot carries the target, generation, revision and page state.
Once loaded, the page identifies its root and current directory, up to 48
entries and the available paging actions. It also reports pending loads,
overwrite confirmation and errors. Entry names are UTF-8 with a 255-byte limit.
A browse request names the displayed generation and revision. Stop names the
generation and remains available while a browse request is outstanding.
[Dialog declarations](../src/controller/services/file_dialog/file_dialog_types.h) · [Catalog](../src/controller/services/file_dialog/file_dialog_catalog.cpp)

The native worker resolves and validates paths within the launch root. It
checks the selected object and access mode, or the writable parent for a
new destination. Workflow output folder targets also accept an as-yet uncreated
directory tree. The worker applies ordinary settings paths, checks calibration
against its captured source, and returns custom model paths to the initiating
workflow for its selection edit. Cancellation settles the generation without
applying a new path. [Directory operations](../src/controller/services/file_dialog/file_dialog_directory.cpp) · [Selection settlement](../src/controller/services/file_dialog/file_dialog_system.cpp)

`FileDialogChanged` publishes the latest page. Completion and failure are
critical events with terminal snapshots. Bootstrap, replies and events share
one frontend reduction path. It ignores stale observations, checks the target
and restores an active picker on reconnect. Iced owns the location, filename
and new-folder drafts, Back history, focus and selection. [Snapshot and event types](../src/controller/services/file_dialog/file_dialog_system.h) · [Rust reduction](../src/frontend/iced/src/view_model/file_dialog.rs) · [Picker controls](gui-interaction.md#file-and-folder-selection)

## Live capture and frame geometry

`LiveStart` carries the source, requested extent and rational rate cap. A zero
numerator leaves cadence with the source. `Screen` takes its dimensions from the
authorized stream. An empty `VideoDevice` extent selects the native capture
configuration. Explicit dimensions must be positive and fit its capacity. Start
reads the GPU ordinal, video device path and preferred crop layout from the same
settings snapshot. An omitted preference loads with its declared native default.
[Live settings](../src/controller/contracts/view_state.h) · [Workflow GPU settings](gpu-execution.md#workflow-device-selection)

`RefreshVideoDevices` returns `LiveVideoDevicesChanged` with an inventory
revision, a `refreshing` flag and the latest inventory. Completion publishes the
same type as a critical event. `VideoDeviceInventory` holds up to 64 entries with
path, name, availability and [USB link facts](../src/backend/media/capture/video_device_link.h)
(device path and optional speed in Mb/s), plus an inventory error string
and truncation flag. Rust installs only a newer inventory revision,
independently of image arrival.
[Inventory declaration](../src/backend/media/capture/video_device_inventory.h) · [Live endpoints and events](../src/controller/subsystems/live/live_system.h) · [Rust reducer](../src/frontend/iced/src/view_model/workflow.rs)

`LiveSnapshot` reports source and negotiated cadence separately.
Its capture facts include Selecting, WaitingForSource, Editing, Processing and
Failed modes, the session and coordinate generation, oriented source extent,
maximum crop size and count, the centered default rectangle, the committed
bounding rectangle, ordered default and committed regions, and the previous
layout available for Undo. The snapshot also
reports pending edits, model phase and preparation progress. A ready model
identifies the admitted selection, engine, task, generation and mask/keypoint
capabilities. Persisted model, rate and overlay edits use Live's own settings
fields. `BeginCropEdit`, `ApplyCrop`, `CancelCropEdit` and `UndoCrop` are
ordinary intents. Apply carries the geometry identity and an ordered list of
regions. An empty list requests the full source when it fits. A single region
uses the same list. The committed bounding rectangle is an observation.
Undo carries the geometry identity and consumes the previous layout.
A stale identity or out-of-bounds rectangle preserves the committed crop.
[Capture declarations](../src/backend/media/live/live_capture.h)

`ReadCatalog` uses a revision, row and offset to page named class/joint meaning
or raw output slots. A background page request can expire as the model or held
selection changes. Iced handles that `Busy` response quietly and keeps other
failures visible. `EditPolicy` carries the expected version and a typed
class, region, layer, seed, gain or reset mutation. Preview, commit, cancel and
apply are distinct delivery choices. Spatial bindings include source, session,
geometry generation, source extent and sampled rectangle. A pixel pick or seed
also identifies the held frame, layer and policy/edit revision.
[Policy declarations](../src/backend/media/live/live_detection_policy.h) · [Spatial binding](../src/backend/media/live/live_capture_geometry.h) · [Live endpoints](../src/controller/subsystems/live/live_system.h)

The graphics channel pairs each completed image with `LiveImageMetadata`.
Its `analyzed` flag distinguishes completed analysis with zero detections
from raw capture. The model generation identifies the analysis attached to
the image. Its `capture` member records which source, session, coordinate generation and
source rectangle supplied those pixels. A preview samples the full source;
screen previews can fit it into a smaller output. A processed capture frame has
crop-sized `VisualFrame.extent` and zero-origin content. Labels, masks,
keypoints and receiver geometry use those local coordinates. The source origin
stays in `capture.sampled`. The native and generated Rust extent/region types
derive checked scaling from the same reflected imaging declarations. Upscale
carries the original Live metadata alongside its own output metadata. Iced
matches the drawable image with these facts before accepting picker gestures
or imports.
[Pixel geometry](../src/backend/imaging/visual_geometry.h) · [Image metadata decoder](../src/frontend/iced/src/presentation_surface/metadata.rs)

The paired metadata also carries capture frame identity, decision revision,
background clip rectangles and the applied assist view. Following images
include display-admitted decisions with original region and candidate
indices. Region candidate counts preserve the original ordinal, and
`complete_decisions` identifies a full projection for held-view updates.
The native retained analysis always owns the complete candidates and policy
decisions. Its document identity is assigned at publication and the annotation
scene is materialized on the first exact document read. The native
`LiveOutputObservation` carries frame and document facts
to the source reader. The control snapshot omits these image fields.
Transient `LiveTelemetry` events carry revisions, completed-frame count
and performance, with a 100 ms minimum interval for publication to the peer.
Capture and graphics can advance between events. Settings and timing can
also change while the same image remains drawable.

The active peer sends typed `ObservePresentation` interactions for Live.
They identify the capture session, product revision, browser peer, canvas
surface and texture, with a timestamp and a presentation outcome. Receipt
delivery yields to ordinary input and resumes on socket capacity. Live accepts
the current peer's observations during capture and updates telemetry when
the exported timing changes. The local averaging and compact-view
checkboxes belong to the browser. [Live endpoint](../src/controller/subsystems/live/live_system.h) · [Socket delivery](../src/frontend/iced/src/transport.rs) · [Timing semantics](gpu-execution.md#live-timing)

`LiveHoldRequest.frame` selects the exact drawn native analysis. Omitting
the frame requests the next eligible result. The [Live receiver](gpu-execution.md#live-inference-and-retained-results)
can still match a recently offered frame while the displayed buffer advances.
Expired requests return `Busy`. [Hold and annotate](gui-interaction.md#hold-and-annotate)
uses the next-result request and waits for acceptance, a new held selection
and its matching drawn image before submitting the ordinary Annotation open.

`LiveCollectionChanged` is a critical event with its own revision, pending
receipts, published/failed counts and segment path. The Live snapshot carries
collection, save geometry and hold state for reconnect. Annotation's
`Refine` identifies the held frame, hold selection and receiving document
epoch. Assist operations identify the review target and drawn frame. Saving
captures a specific document revision and returns progress via Annotation's
training-save receipt. [Live state](../src/controller/subsystems/live/live_system.h) · [Review endpoints](../src/controller/subsystems/annotation/annotation_system.h)

## Dataset operation snapshots

[artifact.h](../src/controller/contracts/artifact.h) declares
`ArtifactCompileState` with `revision`, `generation`, `active`, `progress`, and
`terminal`. `ArtifactUiState` structurally extends it with `inspection`.
The generator emits both the borrowed projection and `apply_to` conversion;
handwritten Rust retains no second member inventory.

[DatasetSystem](../src/controller/subsystems/system/dataset_system.h) publishes
`DatasetProgress { snapshot: ArtifactCompileState }` as LatestState, using its
native revision for transport coalescing. `DatasetChanged` remains a critical
full snapshot. Bootstrap and operation replies also carry full state; progress
does not copy inspection products. Dataset revisions advance for accepted
compile, changed progress, cancellation request, and terminal settlement.

Explore exports advance their own operation revision. `ExploreExportChanged`
carries the export state as LatestState. The Rust reducer admits export and
visual revisions independently when a full Explore snapshot arrives. This
keeps newer export counts and retains the displayed preview during updates.
[Explore events](../src/controller/subsystems/explore/explore_system.h)
· [Reducer](../src/frontend/iced/src/view_model/reduction.rs)

[DatasetCompileTrack](../src/backend/data/compiler/dataset_compile_progress.h)
includes its canonical `DatasetCompileUnit` (`Items`, `Bytes`, `Images`, or
`Rows`), projected into generated Rust with the counters and known-total flag.
The unit determines presentation; the track's position does not imply bytes or
images. Native admission still checks enum bounds, completed work against a
known total, and compatible active/complete state. The
[progress reference](benchmark-datasets.md#reading-compilation-progress) owns
row/component accounting, unknown totals, and display rules.

Both native and Rust pending queues replace an older latest-state record by
appending the newer record after intervening discrete events. Older/equal
queued revisions are discarded. The
[Dataset reducer](../src/frontend/iced/src/view_model/reduction.rs) additionally
checks operation generation, revision, and terminal rank: late progress cannot
revive a finished operation, undo Stop, or overwrite a new generation. Conflicting
facts at one revision or incompatible final outcomes are protocol errors.
A full snapshot at the same compile revision can still refresh inspection.
Reconnect admits current Bootstrap state through the ordinary schema boundary.

The [compiler observer](compile-execution.md#progress-delivery) coalesces ordinary
updates before snapshot copying and serialization. Native state revisions are
product identity; trace sequences and rendering receipts remain diagnostics.
These declaration changes affect the schema fingerprint while retaining protocol
17, so native host and generated client must be packaged together.

## CBOR encoding, limits and decoding

The native [CBOR implementation](../src/frameworks/serialization/cbor_wire.cpp)
and Rust [record codec](../src/frontend/iced/src/protocol/cbor.rs) support null,
booleans, signed/unsigned 64-bit integer domains, finite floating-point values,
UTF-8 text, byte strings, arrays, and maps with text keys. They use definite
lengths, minimally encoded integers/lengths, and the smallest exactly
representable half/single/double float. Nonnegative signed values encode as
unsigned CBOR integers. Declaration-order maps do not imply lexicographic map
sorting.

Decoders reject nonminimal forms, indefinite containers, tags, unsupported
simple values, nonfinite floats, invalid UTF-8, duplicate keys, overflow,
trailing bytes, and budget violations. Typed decoding additionally enforces
declared scalar ranges, collection limits, enums and object shapes. The native
reader accepts up to two input segments and can borrow payload spans; owners
must preserve that input lifetime. Ordinary control records are measured
before reserving storage. Rust preflights record structure and budgets before constructing the
owned value graph, then performs typed projection.

| Boundary | Ceiling |
| --- | --- |
| Complete codec record | 32 MiB encoded bytes; at most 33,554,432 items |
| Individual output value | 8 MiB bytes and 8,388,608 items, further restricted by its declared schema |
| Individual intent field / compact request | 65,536 bytes; decoded input values at most 1,024 items |
| Nesting | Maximum depth 64, with the root at depth zero |
| Intent fields / Bootstrap snapshots | 64 fields / 32 snapshots |
| Error detail | 512 bytes |
| Native WebSocket inbound message | 8 MiB, nonempty binary messages only |

The shell sets outbound capacity from the 32 MiB ceiling. Per-system snapshot
bounds and aggregate Bootstrap bounds are checked at generation; they do not
preallocate maximum-sized payloads.

Generated failures retain type/member context and array indexes. Bootstrap and
event projection add system/event context. The low-level native codec retains
error code, offset and path where applicable; the outer native record API
returns its bounded `RecordCodecError` code. Native application error mapping
normalizes detail to printable ASCII, replaces other bytes with `?`, truncates
at its limit, and provides a fallback failure message.

## Connection, compatibility and failure behavior

[BrowserServer](../src/frameworks/transport/browser_server.cpp) listens on an
ephemeral loopback port. The local page receives the WebSocket URL
`ws://127.0.0.1:<port>/mmltk?session=<token>`; upgrade checks the session token
and exact expected local Origin. Invalid admission receives HTTP 403. One peer
is active; replacement closes its predecessor, and connection-generation
checks keep stale callbacks from acting on the replacement.

On open, [ApplicationBrowserHost](../src/controller/browser/application_browser_host.cpp)
publishes a critical Bootstrap with current snapshots, schema identity, and a
new nonzero input epoch. Visual input peers activate after that Bootstrap is
accepted for output. The Rust [connection owner](../src/frontend/iced/src/transport_connection.rs)
holds outgoing application work until Bootstrap establishes the epoch and
stamps mouse input from it. [Record decoding](../src/frontend/iced/src/protocol/records.rs)
checks protocol equality, exact fingerprint, known unique snapshots and record
constraints; generated completeness is checked before native state is installed.
There is no version negotiation or old-schema translation route.

Ordinary intent domain failures return a correlated `IntentReply.error`.
An interaction protocol failure rejects the message and closes the peer with
WebSocket code 1002. A valid interaction rejected by its owner publishes
`InteractionRejected`; essential workspace mouse rejection also loses continuity
and closes the peer. Unknown or malformed outer records and loss of
continuity retire the connection. A new Bootstrap authorizes the next peer.
Once a correlated reply envelope has been accepted, an invalid typed endpoint
result becomes a failed application reply in the
[Rust transport owner](../src/frontend/iced/src/app/transport.rs).

The [visual event queue](../src/controller/browser/visual_control_delivery.cpp)
holds up to 64 pending operations for a peer generation. Native source
notifications bypass it. A worker encodes logical events for the same peer
and discards obsolete generations. Transient events may be dropped under
output pressure. Critical output must
retain continuity; latest-state output may coalesce by its declared identity
and revision. Failure to encode or publish required output closes the peer so
the next connection obtains authoritative snapshots. Closing retires native
input peer state and pending control work. The independent graphics connection
retains its selected image through control loss.

The independent [graphics ABI](../src/controller/presentation/abi/workspace_surface_import_abi.h)
uses `WithdrawVisible` to withdraw a source session and instance through an
inclusive product revision, even across allocation changes. Newer products
remain eligible while outstanding physical reads settle. The arena receipts
`Presented`, `Completed` and `Available` identify the exact layer, slot,
logical content and presentation revision. They report an offer to the page,
final sample release and restored capacity respectively. `Presented` alone
cannot establish compositor display time.

Completed images travel on the separate FD graphics channel with immutable
`WorkspaceImageMetadata`: fingerprint, paired visual frame geometry, product
snapshot and optional source snapshot. The [materializer](../src/controller/browser/application_materializer.h)
checks the observed frame and streams positional reflected CBOR into reusable
native storage. Borrowed product and optional source values are encoded within
that read. A failed encode clears unpublished bytes while keeping capacity.
The [frame mapping](../src/controller/presentation/abi/workspace_frame_signal.h)
reserves up to 16 MiB plus 4,096 bytes for the CBOR payload. A linear source
also carries a sampling and identity prefix in separate graphics capacity.
Firefox takes its own opaque copy under the acquired generation before
allowing native reuse.
Rust copies the exact payload into reusable bounded receive storage and
decodes one complete CBOR value. Typed projection and retained product
storage have separate lifetimes.
The Iced [metadata decoder](../src/frontend/iced/src/presentation_surface/metadata.rs)
validates schema, image identity and product/source pairing before installation.
Its custody and retained-image behavior belong in the
[presentation reference](gui-interaction.md#typed-application-boundary).

## Boundary coverage

[Record](../src/controller/browser/tests/client_record.test.cpp),
[schema](../src/controller/browser/tests/application_browser_contract.test.cpp),
[host](../src/controller/browser/tests/application_browser_host.test.cpp),
serialization and Rust protocol tests cover encoding, budgets, constraints,
interactions, Bootstrap, delivery and continuity. Native/Rust fixtures cross the
generated boundary. [Validation](validation.md) owns execution and acceptance.
