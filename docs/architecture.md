# Architecture and source guide

Start with the [ownership matrix](CONTRACT.md#ownership). Find the system
that can accept or reject the change. Follow the data across a boundary
only when the change affects a consumer.

```text
CLI ────────────────────────────────┐
                                    v
Iced ── request ──> native system → backend → artifact
  ↑                     │
  ├── reply or event ───┤
  └── paired image ← Presentation ← retained product
```

## Entrypoints and application construction

| Start here | To change |
| --- | --- |
| [Repository wrapper](../tools/mmltk.cpp) | Containers, cache selection and [build commands](build.md) |
| [CLI](../src/entrypoints/cli/cli.cpp) and [RF-DETR CLI](../src/entrypoints/cli/rfdetr_cli.cpp) | Which requests a command admits and how it starts work |
| [Desktop entry](../src/entrypoints/desktop/browser_runtime_entry.cpp) | Packaged browser host, process launch and shared storage lifetime |
| [Shell](../src/controller/shell/application_shell.cpp) | Startup, browser replacement, shutdown and failure barriers |
| [Iced application](../src/frontend/iced/src/app.rs) | Browser-side initialization, input and reduction |

[System storage](../src/controller/shell/application_system_storage.cpp)
constructs the live systems. [Composition](../src/controller/application_systems.h)
borrows them so dispatch, events and generated bindings share one set of
owners. When adding a worker, register its position in the
[shutdown order](../src/controller/shell/application_shutdown_order.h).
The compile-time check catches omissions and duplicates.

On exit, close admission and signal stops before joining. After Firefox
exits, mark the peer lost and settle settings setup and capture. Presentation
must release its image reads before Live releases their backing. A closed
window alone tells you nothing about the last GPU read.

## Native domain work

Use a [controller subsystem](../src/controller/subsystems) to admit requests,
retain state, cancel work and publish outcomes. Put reusable computation in
[backend](../src/backend) so both desktop and CLI can use it. Share
[services](../src/controller/services) for persistence, files and external
processes. Keep the workflow's decision to accept or reject a result with
the system that requested it.

### Dataset owners

```text
source → acquire and normalize → compile → publish an index and payloads
                                         ↓
                      Explore ← open a generation → training and validation
```

Follow [compilation](../src/backend/data/compiler) when samples are missing,
[compiled data](../src/backend/data/compiled) for index and payload meaning,
[loading](../src/backend/data/loading) for reader scheduling and
[storage](../src/backend/data/storage) for transfer and retirement. An open
reader needs a consistent generation even during repair. See
[compilation](compile-execution.md) and [dataset formats](datasets.md).

### Model and media owners

| Decision | Owner |
| --- | --- |
| Which class or checkpoint a selection means | [Model system](../src/controller/subsystems/system/model_system.h) and [model catalog](../src/backend/models/catalog) |
| How to train, validate and resume | [Training](../src/backend/models/rfdetr/training) and [workflow decisions](rfdetr-workflows.md) |
| How an admitted artifact becomes predictions or deployment output | [Inference](../src/backend/models/rfdetr/inference) and [export](../src/backend/models/rfdetr/export) |
| How to preserve frame order, timestamps and audio | [Video input and output](../src/backend/media/video) |

### Live capture

```text
screen or camera → complete source generation → inference crops → joined analysis
                            │                                       │
                            └─────────── clean image ──────> review and samples
                                                                    │
                                                    paired display product
```

#### Source admission

[Live](../src/controller/subsystems/live) owns the run and its capture GPU.
[Capture](../src/backend/media/capture) acquires input. Check permission and
the selected [transfer route](gpu-dma.md) first. A source change can invalidate
a saved crop. Keep the original region editable until the user commits
a valid mapping.

#### Frame processing

[Live processing](../src/backend/media/live) can replace waiting frames.
Once a consumer has acquired an image, keep it until the last read completes.
All crops for a result share one generation. Join in source coordinates
before tracking or display. To diagnose delay, separate source arrival,
analysis, optional pacing and [presentation](gui-interaction.md#reading-live-ttd).

### Sample collection and review

[Automatic collection](../src/backend/media/live/samples) and
[reviewed edits](../src/controller/subsystems/annotation) publish clean
pixels with corresponding labels through the
[Directory writer](../src/backend/data/directory_writer.cpp). Keep the
sample's geometry and original model evidence available even when overlays
change. See [collection and review](live-samples.md).

## Workflow output and media handoffs

Freeze the destination and saving policy at admission. Keep draft settings,
the reserved directory and actually published artifacts distinct. Check the
[workflow output declaration](../src/controller/contracts/workflow/workflow_output.h)
and [run reservation](../src/controller/services/training/run_output.h) if the
UI reports a different destination from the writer.

A prediction pass can feed preview, samples and a movie. Keep source timing
through decoding and encoding, and retain borrowed reads until the writer has
copied or consumed them. A partial output and a successful run are separate
outcomes. See [prediction output](rfdetr-workflows.md).

## Shared native facilities

- Use the existing [worker pool](../src/common/concurrency/worker_pool.h)
  when a system owns one. For a standalone pass, use
  [parallel ranges](../src/common/concurrency/parallel_range.h). Keep borrowed
  state alive through every callback, including after an error or cancellation.
- Put common [I/O](../src/common/io) and [host policy](../src/common/system)
  below workflows. Use the [GPU framework](../src/frameworks/gpu) for
  placement and completion. A notification can wake a consumer without
  proving the underlying work has retired.
- Keep diagnostics optional. Use [logging](logging.md) to follow existing
  identities across a handoff. An observation never transfers ownership.

## Reflected value and persistence boundaries

Define a value and its admissible range at its [native owner](reflection.md).
Registration supplies the information used by validation, serialization
and code generation. Keep file naming, compatibility and repair with the
[persisted format](../src/controller/contracts/settings/gui_settings.cpp).
A change to a wire projection must leave saved files interpretable.

For an edit that appears to work until relaunch, follow the setting from
[admission](../src/controller/contracts/settings/gui_settings_mutation.cpp)
to persistence, then reopen it. For a stale control, check the
[generated projection](application-wire.md#generated-replies-and-constraints)
and the reducer first.

## Native/Rust boundary

[Browser transport](../src/frameworks/transport) carries logical state.
The [Rust model](../src/frontend/iced/src/view_model) owns drafts, selection,
focus and pending requests. A reducer can accept a newer snapshot before an
earlier request settles. Keep the request's correlation until its reply.
See [connection and recovery](application-wire.md).

### Studio and the Iced view tree

[Studio](studio.md) compiles [templates](../src/frontend/iced/site)
and [styles](studio-css.md) into Iced. The
[view owner](../src/frontend/iced/src/view) supplies state and allowed
actions. Use a layout for moving a group, a typed template for adding
a control and a native declaration for changing what an edit means.
The [workspace atlas](layout.md) maps rendered regions to those owners.

### Training plots

Follow [data sources](../src/frontend/iced/src/view/metrics/sources.rs),
[history](../src/frontend/iced/src/view/metrics/history.rs) and the
[chart](../src/frontend/iced/src/view/metrics/chart.rs). The selected run
supplies measurements. The current pass supplies progress. Check the
[dashboard](gui-interaction.md#training-dashboard) before changing telemetry
to solve a visibility or scaling problem.

## Presentation and browser integration

```text
product → Presentation → graphics connection → Firefox → Wayland
   ^                                              │
   └─────────── reuse after final GPU read ────────┘
```

[Presentation](../src/controller/presentation/presentation_system.h)
selects the foreground and coordinates graphics access. A separate
[import channel](../src/controller/presentation/workspace_surface_import_channel.cpp)
carries graphics resources. Firefox can redraw the last completed image while
new work runs. If controls update but pixels stall, check the selected
source, publication, browser draw and final presentation separately.
See [graphics handoffs](gpu-execution.md) and [GUI inspection](gui-inspection.md).

## Tests and vendor changes

Test a value rule at its owner, a cross-language change at the
[protocol boundary](application-wire.md#boundary-coverage) and an interaction
in the [packaged workspace](validation.md). Check vendor changes through
their first-party consumers and keep application policy in this repository's
own systems.
