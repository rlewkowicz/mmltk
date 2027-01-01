# GPU-local execution and image loading

Trace work from the selected physical GPU to its last reader. The compute
device, capture route and Wayland display can differ.

```text
disk, camera or monitor → source storage → model → paired pixels and metadata
                                ↓                            ↓
                       release after reads         presentation → Wayland
```

## Workflow device selection

Choose each workflow's GPU in [Settings](gui-interaction.md#gpu-selection).
Match UUID and PCI address across CUDA and NVML. A missing saved GPU blocks
that workflow. Desktop `--gpu` selects the native visual device. Live keeps
capture, preparation and inference on its selected GPU. Firefox follows
Wayland. Inspect TensorRT engines again after a device change.

## Device and NUMA placement

```bash
./mmltk --gui --gpu 0 --numa-node -1
```

Use `-1` for automatic PCI locality. If locality is unknown on a multi-node
host, specify a node. A known mismatch fails. For distributed training,
supply one node per GPU in device order, for example
`--device-ids 0,1 --numa-nodes 0,3`. Paired workers on one GPU share its node.

[Worker placement](../src/common/system/execution_policy.cpp) applies before
libraries create their own threads. [Host backing](../src/common/system/numa_memory.cpp)
is prefaulted and checked for residency. On admission failure check eligible
CPUs, node availability, memory binding, scheduler and I/O priorities,
capabilities and memlock limits.

## H2D and GDRCopy

H2D transfers pinned host batches with CUDA. GDRCopy writes GPU mappings
from CPU workers. Compare [equivalent workloads](datasets.md#why-compiled-loading-is-fast)
on the same node. Check the [actual transfer](gpu-dma.md#select-a-reader)
before interpreting timing. Separate mapping setup from sustained writes.

## Add a CUDA operation

Follow the raster scaler from [host operation](../src/backend/imaging/raster/images/image_operations.cpp)
to [launch record](../src/backend/imaging/raster/detail/raster_cuda_abi.h)
and [kernel](../src/backend/imaging/raster/raster_cuda.cu).

1. Keep the launch record usable by CUDA C++23. Supply borrowed surfaces,
   byte pitches, dimensions, options and the caller's stream. Keep reflection
   in host code.
2. Declare the launcher beside its record. Derive the CUDA definition from
   that declaration. Validate format, dimensions and pitch before submission.
3. Use the [shared grid and bounds helpers](../src/frameworks/gpu/cuda/cuda_launch.cuh).
   Check products and apply grid limits before narrowing counts.
4. Submit on the supplied stream. Check launch status and retain storage,
   context and stream until completion.
5. Register sources in [CMake](../src/backend/imaging/raster/CMakeLists.txt).
   Compare independent edge pixels, odd pitches and invalid extents in
   the [raster suite](validation.md#native-and-browser-suites).

## Workflow runtime retirement

Stop new work, cancel pending inputs, join workers and prove the final
device reads complete before returning a slot. Keep the first failure.
A failed settlement can leave a pool closed with backing retained. Reusing
the pointer after a failed wait risks overwriting a live consumer.

### Local training workers

The [desktop](../src/controller/services/training/train_process_client.cpp)
sends Stop over the source-memory channel. Distributed workers still meet
at required count and gradient boundaries. Each borrower acknowledges
import and final release. A nested launcher settles ranks before returning
its own mappings. The [parent](../src/frameworks/gpu/memory/device_dma_session.cpp)
waits for process exit and verified release. After a refusal to start
another run, check the [first release error](logging.md#local-training-failures).

## Inference lanes and borrowed inputs

[Forward lanes](../src/backend/models/rfdetr/core/inference_lanes.h)
run independently but deliver results in source order. Each owns a stream
and mutable execution state. Lanes may share immutable weights. Source
copies have a separate completion point so loader slots can return before
the forward pass ends. When capacity fills, the oldest result gates reuse.

## Evaluation readback and matching

[Evaluation](../src/backend/models/rfdetr/training/evaluation/evaluation_runtime.cpp)
overlaps forward passes, readback and per-image matching. Keep host slots
until transfer and CPU use both finish. Merge matches in image order so
concurrency preserves [metric meaning](rfdetr-workflows.md#evaluation-metrics-and-retained-samples).
Before validating new weights, settle outstanding readers.

## Prediction preview storage

The [preview pool](../src/controller/subsystems/system/prediction/detail/prediction_preview.cpp)
converts RGB8 or planar floats to display pixels. It keeps each image paired
with its detections across decode-buffer reuse. Preview replacement must
leave a completed image available while the next one is in flight.

## Live camera input

Select a source and check the **negotiated** size, format, stride and rate.
The [iPhone path](phone-camera.md) feeds H.264 to NVDEC independently of
USB and screen transport choices.

### V4L2

The [camera worker](../src/backend/media/capture/session/capture_session_preview.cpp)
prefers an exact size, then a supported smaller size within both bounds.
It can receive BGR3, NV12 or MJPEG into registered host pages. MJPEG
requires decode before upload. Confirm actual cadence after applying a cap.

### Supervised USB transports

Use [supervision](commands.md#supervised-camera-capture) and check
[admission](gpu-dma.md#camera-and-desktop-admission). The [mode selector](../src/backend/media/capture/usb_video.cpp)
requires a supported device, suitable link and uncompressed BGR3 or even-sized
NV12 for direct transfer. Verify active HDMI and complete frames.

The [VRAM receiver](../src/backend/media/capture/usb/usb_vram_session.cpp)
continues receiving when readers hold every output. Count valid dropped
arrivals separately from corrupt packets and replaced waiting input.
Keep buffers until USB, conversion and all downstream reads settle.

## Live timing

Measure within one session on the common monotonic clock. Use
[Frame timing](gui-interaction.md#reading-live-ttd) and
[measurement records](logging.md#live-measurement-records).

| Input | Start of measured interval |
| --- | --- |
| Direct USB | First observed participating request completion |
| V4L2 | Driver monotonic timestamp |
| Monitor | PipeWire producer timestamp |
| Phone | Local WebRTC media arrival |

Earlier capture buffering and phone network transit fall outside those
measurements. Compare completed GPU input, first crop start to last crop
completion, first policy decision and native publication. A submitted graph
alone proves no detector call. For screen latency require matching Wayland
presentation feedback. Missing feedback leaves the interval unconfirmed.

## Live screen input

Authorize the monitor in the desktop prompt. [PipeWire](../src/backend/media/capture/screen/pipewire_stream.cpp)
negotiates rate and pixel layout. Live keeps the producer allocation through
the last GPU read and returns it on the original stream. If Auto downgrades,
check System Info for the failed step and current route. Losing monitor
permission ends capture.

## Live inference and retained results

A single complete source generation supplies every crop. Different model
slots may overlap. Crops sharing a slot must have disjoint interiors. Live
joins detections in source coordinates. Healthy models can continue through
a slot failure. Automatic collection needs complete analysis.

### Pipeline and provider lifetime

The [worker](../src/backend/media/live/analysis/live_analyzer_worker.cpp)
selects the newest ready input, preserving borrowed images while capture
replaces waiting inputs. Fixed-shape providers can warm their actual
bindings and replay work on subsequent images. Keep mutable contexts
separate across crops. Check completion before reusing a provider or
releasing its weights.

### Paced playback

Live normally shows the latest completed analysis. Initial admission allows
up to ten newer usable source frames. Optional pacing adds intentional delay
while tracked detections are visible, then removes it gradually. Smoothing
uses observations of the same object around the selected frame. Track
display delay separately from source freshness. [Training review](live-samples.md#collect-keep-or-review)
keeps original decisions and geometry.

## Image assistance

[Assist layers](live-samples.md#live-assists-and-selections) reevaluate
selection and mask edits on each frame. Keep source pixels and model scores
intact. Class stacking removes lower coverage while preserving holes.
Inspect the selected pixels before the final overlay when debugging a
selection. Preview visibility and edit enablement are independent.

## Checkpoint and export readbacks

Drain admitted work and freeze the selected weights. Complete CUDA copies
to device-local pinned host memory before serialization. Release CPU views
before reusing buffers. Keep [session and candidate identities](model-merging.md#artifact-layout-and-formats)
separate so a failed export leaves Resume available.

## Shared-workspace interoperability

```text
native producer → completed image + metadata → browser sample → Wayland
       ↑                                            │
       └────────── final GPU read and reuse signal ─┘
```

The [product pool](../src/frameworks/gpu/image/image_product_pool.cpp)
keeps writes separate from selected readable revisions. Presentation
publishes completed pairs in two mailboxes independent of physical source
slots. Firefox owns display storage and can sample compatible source ranges
read-only. A bounded GPU copy supplies sampling storage where required.
Retain the previous product while growing capacity or reconnecting.

### Explore atlas sampling

Each atlas update must preserve [thumbnail identity](datasets.md#explore-thumbnails-and-atlas-residency)
and matching metadata. Route selection, pan and crop through the displayed
revision. A newly requested viewport can precede its ready tiles.

### Browser canvas descriptors and submission custody

The browser's compositor canvas has separate backing from sampled native
images. Match the Vulkan device, full image description and supported
modifier before reuse. Keep synchronization objects alive through accepted
submissions, even after a later error. Check [presentation evidence](logging.md#physical-presentation-evidence)
when an image reaches the browser but fails to appear.

### Display transfer coverage

[Damage tracking](../src/frameworks/gpu/image/image_workspace.h) allows a
partial fill only against a known matching baseline. Changed ownership,
allocation, initialized extent, revision gaps or lost history require a
full fill. Preserve per-plane coordinates and pitch across device transfers.

## Upscale input preparation

[Upscale](../src/controller/subsystems/upscale/upscale_system.cpp) copies
clean and semantic planes before releasing the source. A complete Stretch
image with known source dimensions can expand one axis to recover aspect.
Letterbox retains its canvas and padding. Partial or unknown geometry keeps
native dimensions. All methods scale the prepared extent fourfold.

A 432 × 432 Stretch image from 16:9 prepares at 768 × 432 and outputs
3072 × 1728. Check device limits against those dimensions. Keep categorical
planes aligned with the result by nearest sampling.

## Model backend precision

Check [native precision](rfdetr-training.md#execution-precision) against
device capability. TensorRT uses the [verified deployment graph](rfdetr-workflows.md#deployment-precision).
For the engine's actual arithmetic use [deployment conformance](validation.md#deployment-conformance).
Measure latency and held-out quality on the saved artifact.

## ONNX capture and verification storage

The [CUDA session](../src/backend/ml/runtime/onnx/onnx_cuda_session.cpp)
binds the device and caller stream. A domain opts into graph replay.
Keep the pinned allocator through binding release, session destruction
and stream settlement. Preserve the original capture error if installation
fails and keep uncertain backing out of reuse.

## Model artifact inspection

```bash
./mmltk rfdetr info --onnx model.onnx --log-level info
./mmltk rfdetr info --tensorrt model.engine --gpu 0
mkdir -p build/validation
./mmltk --diagnose-gpu-program --torch --onnx \
  --input ./model.onnx --input ./weights.pt \
  tools/diagnostics/model_inspect.cpp \
  /diagnostic/input/0 /diagnostic/input/1 \
  --match class_embed --match bbox_embed --match segmentation_head --channels \
  > build/validation/model-inspection.json
```

Use the admitted paths and digests. The [inspector](../tools/diagnostics/model_inspect.cpp)
reads stored ONNX data and native LibTorch archives without a forward pass.
It reports external tensor references without loading them. Python pickle
checkpoints are unsupported. Treat missing deployment provenance as unknown.

## Read-only capability inspection

```bash
./mmltk --diagnose-io ./compiled/train.bin
./mmltk --diagnose-gpu-environment runtime
./mmltk --diagnose-gpu-environment wayland-validation
./mmltk --diagnose-gpu-environment development
```

These commands need the selected images already available. The [I/O check](../tools/diagnostics/diagnose_dataset_io.cpp)
reports topology, capacity and prerequisites without reading payloads.
Inspect Tensor13 shards individually because the split link resolves to the
coordinator. The [environment check](../tools/diagnostics/diagnose_gpu_environment.cpp)
reports driver and library inventory. Confirm the route with a real workload.

## Functional GDR checks

Run the software cases and the matching hardware backend on an eligible GPU.

```bash
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests -- '[gdr]~[hardware]'
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests \
  --env GDRCOPY_USE_DMABUF_MMAP=0 --env MMLTK_GDR_TEST_BACKEND=gdrdrv \
  --env MMLTK_GDR_TEST_DEVICE=0 -- '[gdr][hardware]'
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests \
  --env GDRCOPY_USE_DMABUF_MMAP=1 --env MMLTK_GDR_TEST_BACKEND=dmabuf \
  --env MMLTK_GDR_TEST_DEVICE=0 -- '[gdr][hardware]'
```

Check whether the hardware case actually ran. For throughput, use a
separate [timing benchmark](validation.md#timing-benchmarks).
