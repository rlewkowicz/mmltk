# MMLTK handbook

[Introduction](../README.md) · [Architecture contract](CONTRACT.md) · [Design system](design.md) · [Engineering policy](../AGENTS.md)

Use the guides to operate MMLTK, trace a decision or find where a change
belongs. Look up individual declarations in the [API reference](https://mmltk.github.io/api/)
or [build it from your checkout](build.md#documentation-site).

## Getting started and reference

| I want to | Start here |
| --- | --- |
| Install, build or run a command | [Build](build.md) · [Wrapper and CLI](commands.md) |
| Find a control or inspect a layout | [Desktop controls](gui-interaction.md) · [Workspace atlas](layout.md) · [GUI inspection](gui-inspection.md) |
| Train, resume, evaluate or deploy | [RF-DETR workflows](rfdetr-workflows.md) · [Model selection and averaging](model-merging.md) |
| Capture and label images | [Live controls](gui-interaction.md#live-capture-and-analysis) · [Sample collection](live-samples.md) · [Phone camera](phone-camera.md) |

## Architecture and frameworks

| I want to | Start here |
| --- | --- |
| Find the owner of a behavior | [Source guide](architecture.md) · [Ownership matrix](CONTRACT.md#ownership) |
| Change a native value or operation | [Reflected declarations](reflection.md) · [Application protocol](application-wire.md) |
| Add or style a control | [Studio templates](studio.md) · [Styles and layout](studio-css.md) |

## Data and backend systems

| I want to | Start here |
| --- | --- |
| Prepare or repair a dataset | [Formats and loading](datasets.md) · [Benchmark recipes](benchmark-datasets.md) · [Compilation](compile-execution.md) |
| Follow a training step | [RF-DETR training](rfdetr-training.md) · [GPU execution](gpu-execution.md) |
| Check a transfer route | [Storage and capture DMA](gpu-dma.md) |
| Measure throughput | [Performance](benchmark-performance.md) · [Timing benchmarks](validation.md#timing-benchmarks) |

## Validation and operations

| I want to | Start here |
| --- | --- |
| Select tests, inspect evidence or retry | [Validation](validation.md) · [Logging](logging.md) |
| Check a packaged workspace | [Wayland acceptance](headless-wayland.md) · [Studio comparisons](validation.md#studio-parity) |
| Update the reference | [Site build](build.md#documentation-site) · [Documentation coverage](validation.md#documentation-coverage) |
