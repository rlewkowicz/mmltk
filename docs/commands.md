# Command reference

[Handbook](README.md) · [Bootstrap](build.md#native-tools-and-checkout-bootstrap) · [Tests](validation.md) · [Logs](logging.md)

Run examples from the checkout root. The wrapper manages containers and
mounts. Use [native commands](#native-cli) for data and model work.

| Path context | Resolution |
| --- | --- |
| Build or test | Checkout mounted at `/workspace` |
| Supported runtime argument | Relative to the caller, translated under `/host` |
| JSON request or test `--env` | Supply a path already visible in the container |

## Wrapper operations

Put the operation first. Run builds, tests, analysis and diagnostics as
separate commands. For current arguments use the operation's help.

### Build and launch

| Run | When |
| --- | --- |
| `./mmltk --build-tools` | Publish changed [standalone tools](build.md#standalone-tools-module-graph) |
| `./mmltk --build` | Refresh tools and package the [Release runtime](build.md#release-builds) |
| `./mmltk --build-gui` | Check the [browser bundle](build.md#studio-site-compiler) in its own graph |
| `./mmltk --runtime-id` | Record the local runtime image before a change |
| `./mmltk --gui` | [Replace the session](#gui-session-replacement) and launch the packaged desktop |
| `./mmltk --prepare-gui-container` | Prepare the runtime without starting the application |
| `./mmltk --exec [--no-gpu] PROGRAM [ARGS...]` | Run a program installed inside the runtime with normal mounts |
| `./mmltk --generate-application-bindings` | Regenerate [cross-language outputs](build.md#generated-bindings-and-dependency-maintenance) independently |
| `./mmltk --gpu-dma --help` | Review [DMA setup and recovery](gpu-dma.md#install-and-use) |

### Documentation

[Build the handbook](build.md#documentation-site) under `build/docs/site/`.
Use `./mmltk --docs --help` for all operations.

| Run after `./mmltk --docs` | Purpose |
| --- | --- |
| `preview`, then `serve` | Reuse available records and browse <http://127.0.0.1:8080/> |
| `scripts` | Replace preview records with script and platform declarations |
| `inspect` | Exercise the rendered site at mobile and desktop widths |
| `adapter`, then `inventory` | Prepare compiler graphs and count source locations |
| `build`, then `coverage` | Extract and render the reference, then inspect omissions |
| `check` | Require a fresh build with [complete coverage](validation.md#documentation-coverage) |
| `publish` | [Publish to GitHub Pages](build.md#publish-the-site) and update the submodule pin |

### Analysis and tests

```bash
./mmltk --tidy --format-only --file src/common/system/cpu_affinity.cpp
./mmltk --tidy
./mmltk --cleanup-report all
./mmltk --test list
./mmltk --test browser-app
./mmltk --test workspace-wayland --headless-compositor
```

**Starting `./mmltk --test all`, even with filters, replaces earlier tests
in this checkout.** Use [focused suites](validation.md#native-test-execution)
for retries. Check [image inputs](validation.md#shiftlut-reference-images)
and [physical cameras](validation.md#live-camera-capture) before a full run.
[Upstream tensors](validation.md#independent-upstream-diagnostic) and
[timing benchmarks](validation.md#timing-benchmarks) require explicit selection.

### Diagnostics

| Question | Start here |
| --- | --- |
| What failed? | `./mmltk --logs --help` and [transcripts](logging.md#wrapper-build-test-and-tidy-transcripts) |
| Which view owns this control? | `./mmltk --gui-inspect layout` and [snapshots](gui-inspection.md) |
| Which process is busy? | [Process snapshots](#process-snapshots) |
| Can the machine read this split? | `./mmltk --diagnose-io FILE` |
| Is the driver visible? | `./mmltk --diagnose-gpu-environment runtime` and [capabilities](gpu-execution.md#read-only-capability-inspection) |
| Which binary, symbol or link? | [Native diagnostics](validation.md#native-symbol-and-link-diagnostics) |
| Which model or device path? | [Model inspection](gpu-execution.md#model-artifact-inspection) and [GPU programs](validation.md#standalone-cudavulkan-diagnostic) |

### Native tool entrypoints

Use public operations for container setup, locks and transcripts. The
[driver](build.md#composition-and-fixture-isolation) dispatches internal
tools as `./mmltk --tool COMMAND -- ARGS...`. [Isolated build timing](build.md#isolated-build-timing)
uses this route. [Tool fixtures](validation.md#native-tool-fixtures) run separately.

### GUI session replacement

`--gui` retires this checkout's previous GUI and raw application sessions.
Save active work first. While the GUI owns the runtime, packaged CLI
commands including help, `--exec` and container preparation cannot start.

For a [local Studio preview](studio.md#add-a-workspace-layout) use a
canonical absolute directory without symlinks.

```bash
MMLTK_STUDIO_SITE="$PWD/src/frontend/iced/site" ./mmltk --gui
```

Directory checks precede replacement. The installed compiler checks source
after admission, so a syntax error can leave the old GUI closed. Fix the
source and relaunch or omit the override.

### Supervised camera capture

Inspect the actual device before opening a stream.

```bash
./mmltk --diagnose-usb --video --device /dev/video0
./mmltk --diagnose-usb --ports
```

Compare controller sharing, negotiated USB speed, V4L2 mode and delivery
rate. A fast link alone cannot confirm new frames at that rate.

**Supervision can temporarily change the host.** Close competing camera
users. Automatic selection can request supervision when the supported card
and direct producer are present. Choose **V4l2** in System Info for ordinary
camera capture. See [transport admission](gpu-dma.md#camera-and-desktop-admission).

| Option on `./mmltk --gui` | Use |
| --- | --- |
| `--capture-rt[=NODE]` | Isolate V4L2 readiness, optionally on a particular NUMA node |
| `--capture-usb=UsbVramDma` | Require direct USB to VRAM |
| `--capture-usb=UsbDmaRows` or `--capture-usb=UsbDmaChannels` | Compare row uploads with BGR3 channel uploads |
| `--capture-usb=UsbGdrRows` | Compare GDRCopy writes with `GDRCOPY_USE_DMABUF_MMAP=0` |
| `--capture-desktop=DesktopVramDma` | Require direct monitor capture separately |

The [supervisor](../tools/runtime/capture_isolation.cpp) needs the host
lease, a usable cgroup v2 cpuset partition, four complete local physical
cores and spare capacity. Check competing `irqbalance` and xHCI interrupt
routing on refusal. The [host policy](../tools/runtime/capture_host_policy.cpp)
can change CPU, IRQ, power and GPU controls. Direct USB may detach the
video driver. Wait for restoration on Stop. Preserve the
[lease and transcript](logging.md#capture-supervisor-custody) on conflicts.

### Process snapshots

```bash
./mmltk --diagnose-processes
./mmltk --diagnose-processes test --follow-log
./mmltk --diagnose-processes gui --backtrace firefox --comm firefox
```

The optional mode filters this checkout's running containers. Follow one
test from another terminal. Check the exit status and any
[batch receipt](validation.md#native-test-execution) for the outcome.
A successful stream only confirms log delivery.

Actions require one container. Snapshots report host PIDs. `--pid` selects
a **container PID**. Narrow ambiguous names with `--comm`. Backtrace
attaches GDB as root. `--read-file NAME --file PATH` reads a regular file
in the process root. `--terminate NAME` sends SIGTERM and can fail the job.

### Benchmark image geometry

```bash
./mmltk --diagnose-benchmark-image --image-id 2212 \
  --index .cache/benchmark-dataset/v1/indexes/coco/train2017.normalized.bin \
  --export-mask-runs
```

Use checkout-relative paths. Compare normalized rows with the source
image, archive or panoptic data. For compiled input use `--compiled PATH
--sample N` with the zero-based physical slot. Header geometry cannot
establish decodability. Exported evidence goes under
`build/validation/benchmark-image/`. [Helper builds](build.md#benchmark-diagnostic-builds)
leave source caches intact. [Mask recovery](benchmark-datasets.md#optional-dropped-mask-recovery)
is a separate operation.

## Native CLI

Close the GUI first. Use `./mmltk --help`, `./mmltk compile --help` or
`./mmltk rfdetr train --help` to list commands and option spellings. Help follows
the [dataset](../src/entrypoints/cli/cli_options.h) and
[RF-DETR](../src/entrypoints/cli/rfdetr_cli_options.h) declarations.
Use one spelling per option unless help permits repeats.

### Project or export a class

```bash
./mmltk project --source ./compiled-xbox/source640 --output ./compiled-xbox/scope --profile scope
./mmltk export-dataset --compiled compiled/train.bin --output output/person \
  --class person --boxes --masks
```

[Projection](datasets.md#projected-training-splits) reuses a Stretch Tensor13
source with both train and validation splits. Keep that source available.
[Export](datasets.md#directory-datasets-exported-by-explore) writes clean
images and selected annotations independently. Use exact class names and
new destinations.

### Predict and select a GPU

```bash
./mmltk rfdetr predict --gpu 0 --compiled compiled/val.bin \
  --weights checkpoints/model.pt --output predictions.json
```

Use a CUDA-visible index. For [multi-GPU training](gpu-execution.md#workflow-device-selection)
use `--device-ids 0,1` and omit the single-device selector. Tests have
[independent selections](validation.md#device-and-storage-selection).

### Common options

Choose [resize policy](datasets.md#compile-and-inspect) during compilation.
Existing splits retain their geometry. `--workers` controls a shared CPU
budget. Measure compilation with [data-profile](validation.md#data-compilation-and-resampling-profiles)
and loading with `bench`. Use [logging](logging.md#activation-and-quiet-execution)
for detailed diagnostics.

### RF-DETR deployment commands

Prepare a graph, compile its declared types, then validate against a
separate split at the model resolution. Create the output directory first.

```bash
./mmltk rfdetr export-onnx --weights checkpoints/model.pt \
  --precision MixedInt8Float16 --calibration-source CompiledDataset \
  --calibration-path compiled/train.bin --output output/model.onnx
./mmltk rfdetr build-engine --onnx output/model.onnx --as-supplied --output output/model.engine
./mmltk rfdetr validate --compiled compiled/val.bin --tensorrt output/model.engine \
  --eval-order tensorrt --batch-size 1 --report-json output/engine-validation.json
```

When requesting a build from Train, Predict or Validate, use
`--deployment-precision`. Their `--precision` governs native execution.
See [calibration and deployment](rfdetr-workflows.md#deployment-precision).

### Training request selection

```bash
./mmltk rfdetr train --from-scratch --preset rf-detr-atto \
  --train-compiled compiled/train.bin --val-compiled compiled/val.bin \
  --output-dir output/train/scratch
```

Choose one [initialization](rfdetr-workflows.md#training-initialization)
path. Scratch can download a verified base encoder. `--weights PATH`
starts from weights. `--resume PATH` takes a [whole-session manifest](model-merging.md#whole-session-resume)
and matching inputs, recipes and policies.

`--batch-size` counts global microbatch images. Check [effective batch](rfdetr-training.md#logical-lanes-and-global-batch)
before changing lanes or accumulation. List devices in placement order
and rank options in worker order, comma-separated without spaces. Use
`--request-json JSON` alone for complete model recipes, merge policy or
sparse sampling. Supply container-visible paths inside JSON.

### Benchmark cache selection

```bash
./mmltk rfdetr compile --compile-benchmark-dataset 432 \
  --output-dir ./compiled --cache-dir ./.cache/benchmark-dataset/v1
```

This selects COCO mix at the requested square resolution. The explicit
cache directory wins over the container's benchmark cache setting. For a
shared default see [cache locations](build.md#cache-and-output-locations).
Keep [source cache and output](benchmark-datasets.md#persistent-cache-and-publication)
separate. `--overwrite` replaces compiled output. Choose other recipes and
recovery in [Dataset](gui-interaction.md#dataset-compilation-controls).

## Desktop options and environment

Run `./mmltk --gui --gpu 0 --numa-node -1` from the active Wayland session.
The desktop device, saved workflow devices and Firefox's Wayland graphics
device have [independent roles](gpu-execution.md#workflow-device-selection).
Check `XDG_RUNTIME_DIR` and `WAYLAND_DISPLAY` if the desktop cannot open.
Live Screen also needs the session bus, ScreenCast portal and PipeWire.

The file picker starts at the checkout. Relative entries use the displayed
directory. [Phone pairing](phone-camera.md) uses private user storage.
Set `MMLTK_IMAGE` to select another runtime or `MMLTK_BUILD_IMAGE` to
select another build image.

## ShiftLUT model tooling

Use [verification](validation.md#shiftlut-reference-images) to prepare test
inputs. **Regeneration replaces the production model and updates its digest.**
Only for that purpose, run `./mmltk --export-shiftlut --source ../ShiftLUT --export-only`
with the [upstream checkout](https://github.com/Sailor-t/ShiftLUT) available
read-only to the [loader](../src/backend/imaging/upscale/export_shiftlut_lut_onnx.py).
