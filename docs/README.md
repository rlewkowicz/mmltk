# Technical wiki

[Introduction](../README.md) · [Design system](../DESIGN.md) · [Architecture contract](../CONTRACT.md) · [Engineering policy](../AGENTS.md)

## Getting started and reference

| Guide | Use it for |
| --- | --- |
| [Build](build.md) | [Fresh Ubuntu setup](build.md#fresh-ubuntu-host), bootstrap, release CPU requirements, toolchains, packaging, generated files, and build/model caches |
| [Commands](commands.md) | Wrapper, application CLI, [camera diagnostics and supervised capture](commands.md#supervised-camera-capture), process inspection, and model tooling |
| [Studio templates and actions](studio.md) | [Add a layout to the installed GUI](studio.md#add-a-workspace-layout), edit typed components, pass inputs and events, compose slots and diagnose errors |
| [Studio CSS and layout](studio-css.md) | [Layout styles and exports](studio-css.md#layout-stylesheets), cascade, properties, text, responsive sizing and motion |
| [Workspace layout atlas](../layout.md) | Measured Dock, Sheet, Stage and overlay trees, scroll geometry, source owners and ASCII interaction diagrams |
| [GUI inspection](gui-inspection.md) | Native window resizing, PNG snapshots, measured Iced layout, focus and control input |
| [RF-DETR workflows](rfdetr-workflows.md) | Model selection, scratch/Transfer/Resume, [live pass counts and saved history](rfdetr-workflows.md#live-training-progress), evaluation, prediction and [deployment precision and calibration](rfdetr-workflows.md#deployment-precision) |
| [Collect and review Live samples](live-samples.md) | Class confidence, background regions, image assists, holding a frame, automatic collection, and corrections in Annotation |
| [Merging and continuation](model-merging.md) | Session formats, provenance, Resume, Transfer, averaging, and final selection |

## Architecture and frameworks

| Guide | Use it for |
| --- | --- |
| [Source ownership](architecture.md) | Systems, components, [training plots](architecture.md#training-plots), dependencies and source locations |
| [Reflection](reflection.md) | Canonical declarations, schema authoring, and native projections |
| [Application wire](application-wire.md) | Generated Rust, protocol records, [file-dialog observations](application-wire.md#file-dialog-observations), validation and transport |
| [GUI interaction](gui-interaction.md) | [Settings, layouts and navigation](gui-interaction.md#workflow-layout-and-navigation), [System Info](gui-interaction.md#system-info), [file selection](gui-interaction.md#file-and-folder-selection), [Status](gui-interaction.md#session-status), [training charts](gui-interaction.md#training-dashboard), [Train augmentation](gui-interaction.md#augmentation-controls), [gallery and filmstrip](gui-interaction.md#explore-gallery-and-displayed-geometry), [Explore export](gui-interaction.md#export-visible-classes), [Live crop controls](gui-interaction.md#live-capture-and-analysis) and [Live frame timing](gui-interaction.md#reading-live-ttd) |

## Data and backend systems

| Guide | Use it for |
| --- | --- |
| [RF-DETR training](rfdetr-training.md) | Encoder initialization, objectives, recipes, epoch schedules, [next-batch preparation](rfdetr-training.md#bounded-next-batch-preparation), native precision, compilation and [deploying the selected model](rfdetr-training.md#deploying-the-selected-model) |
| [Datasets](datasets.md) | Directory inputs, exported subsets and [Live training segments](datasets.md#live-training-segments), indexed compiled files, batch loading, keypoints, augmentation, and resampling |
| [Compilation execution](compile-execution.md) | Scheduling, pinned storage, cancellation, and file settlement |
| [Benchmark datasets](benchmark-datasets.md) | Recipe selection, mask recovery, progress, cache formats, repair, and compiler internals |
| [Benchmark performance](benchmark-performance.md) | Dataset compiler measurements and interpretation, [RTX 3090 Ti training and Tensor Core throughput](benchmark-performance.md#rf-detr-nano-on-the-rtx-3090-ti) |
| [GPU execution](gpu-execution.md) | [CPU and memory placement](gpu-execution.md#device-and-numa-placement), evaluation readback, [camera transports](gpu-execution.md#live-camera-input), screen ingress, [Live timing](gpu-execution.md#live-timing), and [graphics handoffs](gpu-execution.md#shared-workspace-interoperability) |
| [Disk and capture DMA](gpu-dma.md) | System Info, enrollment, recovery, [startup selection](gpu-dma.md#startup-selection), tensor storage, throughput targets and training quality |

## Validation and operations

| Guide | Use it for |
| --- | --- |
| [Test execution](validation.md#native-test-execution) | [ShiftLUT prerequisites](validation.md#shiftlut-reference-images), progress, batch receipts, privilege boundaries, focused retries, [storage](validation.md#device-and-storage-selection), [physical cameras](validation.md#live-camera-capture) and [opt-in timing benchmarks](validation.md#timing-benchmarks) |
| [Studio validation](validation.md#studio-parity) | Packaged reference capture, replay, [current and saved chart evidence](validation.md#training-chart-captures) and compiler fixtures |
| [Validation](validation.md) | Focused tests, tidy, deduplication, upstream and encoder checks, [deployment conformance](validation.md#deployment-conformance), [inference profiles](validation.md#rf-detr-inference-profiles), [packaged performance comparisons](validation.md#packaged-performance-comparisons) and [continuous capture latency](validation.md#continuous-dma-buf-capture) |
| [Headless Wayland](headless-wayland.md) | Private NVIDIA Weston setup, unattended screen capture, optional desktop consent, readiness, and shutdown |
| [Logging](logging.md) | Transcripts, opt-in diagnostics, [Firefox fault records and recovery](logging.md#firefox-sigsegv-recovery), log queries and artifact custody |

`CONTRACT.md` owns architectural outcomes. These guides own current commands,
formats, behavior, and procedures. `AGENTS.md` owns engineering policy.
