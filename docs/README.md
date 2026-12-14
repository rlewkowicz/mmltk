# Technical wiki

[Introduction](../README.md) · [Product context](../PRODUCT.md) · [Design system](../DESIGN.md) · [Architecture contract](../CONTRACT.md) · [Engineering policy](../AGENTS.md)

## Getting started and reference

| Guide | Use it for |
| --- | --- |
| [Build](build.md) | Bootstrap, toolchains, packaging, generated files, and build/model caches |
| [Commands](commands.md) | Wrapper, application CLI, [camera diagnostics and supervised capture](commands.md#supervised-camera-capture), process inspection, and model tooling |
| [GUI inspection](gui-inspection.md) | Native window resizing, PNG snapshots, measured Iced layout, focus and control input |
| [RF-DETR workflows](rfdetr-workflows.md) | Model selection, scratch/Transfer/Resume, [live pass counts and saved history](rfdetr-workflows.md#live-training-progress), evaluation, prediction and [deployment precision and calibration](rfdetr-workflows.md#deployment-precision) |
| [Collect and review Live samples](live-samples.md) | Class confidence, background regions, image assists, holding a frame, automatic collection, and corrections in Annotation |
| [Merging and continuation](model-merging.md) | Session formats, provenance, Resume, Transfer, averaging, and final selection |

## Architecture and frameworks

| Guide | Use it for |
| --- | --- |
| [Source ownership](architecture.md) | Systems, components, dependencies, and source locations |
| [Reflection](reflection.md) | Canonical declarations, schema authoring, and native projections |
| [Application wire](application-wire.md) | Generated Rust, protocol records, [file-dialog observations](application-wire.md#file-dialog-observations), validation and transport |
| [GUI interaction](gui-interaction.md) | Editor panes and navigation, [file selection](gui-interaction.md#file-and-folder-selection), [Status](gui-interaction.md#session-status), [training charts](gui-interaction.md#training-dashboard), [Train augmentation](gui-interaction.md#augmentation-controls), [Explore export](gui-interaction.md#export-visible-classes), [Live crop controls](gui-interaction.md#live-capture-and-analysis) and [TTD readouts](gui-interaction.md#reading-live-ttd) |

## Data and backend systems

| Guide | Use it for |
| --- | --- |
| [RF-DETR training](rfdetr-training.md) | Encoder initialization, objectives, recipes, epoch schedules, [next-batch preparation](rfdetr-training.md#bounded-next-batch-preparation), native precision, compilation and [deploying the selected model](rfdetr-training.md#deploying-the-selected-model) |
| [Datasets](datasets.md) | Directory inputs, exported subsets and [Live training segments](datasets.md#live-training-segments), indexed compiled files, batch loading, keypoints, augmentation, and resampling |
| [Compilation execution](compile-execution.md) | Scheduling, pinned storage, cancellation, and file settlement |
| [Benchmark datasets](benchmark-datasets.md) | Recipe selection, mask recovery, progress, cache formats, repair, and compiler internals |
| [Benchmark performance](benchmark-performance.md) | Current measurement methods and interpretation |
| [GPU execution](gpu-execution.md) | Devices, evaluation readback, [camera transports](gpu-execution.md#live-camera-input), screen ingress, [Live timing](gpu-execution.md#live-timing), and [graphics handoffs](gpu-execution.md#shared-workspace-interoperability) |
| [Disk and capture DMA](gpu-dma.md) | Platform probes, current transport choices, planned application integration, storage requirements, and recovery gotchas |

## Validation and operations

| Guide | Use it for |
| --- | --- |
| [Validation](validation.md) | Focused tests, tidy, deduplication, upstream and encoder checks, [deployment conformance](validation.md#deployment-conformance), [inference profiles](validation.md#rf-detr-inference-profiles), [packaged performance comparisons](validation.md#packaged-performance-comparisons) and [continuous capture latency](validation.md#continuous-dma-buf-capture) |
| [Headless Wayland](headless-wayland.md) | Private NVIDIA Weston setup, unattended screen capture, optional desktop consent, readiness, and shutdown |
| [Logging](logging.md) | Transcripts, opt-in diagnostics, [Firefox fault records and recovery](logging.md#firefox-sigsegv-recovery), log queries and artifact custody |

`CONTRACT.md` owns architectural outcomes. These guides own current commands,
formats, behavior, and procedures. `AGENTS.md` owns engineering policy.
