# GPU-local execution and image loading

[Wiki index](README.md) · [Commands](commands.md) · [Datasets](datasets.md) · [Validation](validation.md)

[CONTRACT.md](../CONTRACT.md#execution-failure-and-shutdown) owns architectural
resource rules. This reference owns device/placement/transport and physical
allocation details; [GUI interaction](gui-interaction.md#native-gpu-custody-and-completion)
owns producer/raw/display inventories, redraw, and presentation settlement.

## Workflow device selection

Train, Validate, Export, Predict, and Live share the [GPU selector](gui-interaction.md#gpu-selection)
and retain independent persisted choices:

| Workflow | Reflected settings field |
| --- | --- |
| Train | `workflows.train.request.device_ids`, ordered ranks |
| Validate | `workflows.validate.request.device_id` |
| Predict | `workflows.predict.request.device_id` |
| Export | `workflows.export_state.device_id` |
| Live | `workflows.live.request.device_id` |

[CudaDeviceFact](../src/frameworks/gpu/cuda/device_inventory.h) supplies CUDA
ordinal/name/total VRAM. Shell discovers process-visible inventory once;
`SettingsSystem` retains immutable `SettingsUiState.cuda_devices` outside saved
settings, projected to Rust. CUDA ordinals may differ from NVML/`nvidia-smi`;
compare physical identities across tools. Missing saved devices fail admission.
[CLI device flags](commands.md#native-cli) and
[test fixture ordinals](validation.md#device-and-storage-selection) select
devices independently of the saved workspace.

[Request materialization](../src/controller/subsystems/system/compute_intent_materializer.cpp)
captures workflow selection: Validate/Predict use saved NUMA overrides; Export
uses automatic locality. Validation source compilation uses its selected device.
`DirectComputeConfiguration` retains admitted placement/worker policy. Model
preparation/inference/ONNX export/TensorRT building use that compute device.
Device-dependent TensorRT inspection requires reinspection after device change;
weight/ONNX inspection remains reusable.

Train preserves rank/device/NUMA order in child commands, including one remaining
rank. Remote-provider requests retain their own policy. [Training lanes and global batch](rfdetr-training.md#logical-lanes-and-global-batch)

Desktop `--gpu` (`--device-id`) selects the desktop visual device. Live reads its
own saved ordinal at Start. If it matches the desktop device, Live keeps the
desktop NUMA setting. For another GPU it resolves that GPU's locality. Capture
transfers, model acquisition, engine preparation, Native/ONNX/TensorRT inference
and Live receiver buffers use that device for the run. Firefox's graphics device
follows the Wayland session. [Native Live adapter](../src/controller/subsystems/live/native_live_algorithm.cpp) · [Workspace interoperability](#shared-workspace-interoperability)

## Device and NUMA placement

```bash
./mmltk --gui --gpu 0 --numa-node -1
```

`-1` resolves PCI identity, eligible local CPUs, and memory node. Single-node
hosts may resolve unknown locality; multi-node unknown locality needs an explicit
override. Conflicting known GPU/node locality fails. Single-device train exposes
`--numa-node`; distributed uses `--device-ids 0,1 --numa-nodes 0,3`, one override
per rank (`-1` automatic). Scalar overrides fail for multiple devices. Consult
`./mmltk rfdetr train --help` for required training arguments.

Existing CPU eligibility constrains node placement. Independent systems own
pools and may overlap eligible CPUs. The [execution policy](../src/common/system/execution_policy.cpp)
keeps the full eligible local CPU group for context and model construction
so library threads can inherit it. This applies to the
[compute runtime](../src/controller/subsystems/system/compute_runtime.cpp),
image and visual runtimes, Predict and Live analysis. An individually
placed worker selects one CPU by index within its allowed group. Workers
verify affinity, strict `MPOL_BIND`, high normal-scheduler priority and any
required storage I/O priority.
Wrapper capabilities/nice/memlock limits support admission; denied policy fails.
Transfer host pages are page-rounded, prefaulted, residency-checked, then CUDA
registered with reusable capacity. [Compiler arenas](compile-execution.md#fixed-pinned-arenas)
use `NumaMemory`/`mlock` without CUDA. Foreign/file-cache pages retain actual
ownership. Stream priority does not establish DMA-engine priority. Sources:
[common/system](../src/common/system), [frameworks/gpu](../src/frameworks/gpu).

Each training rank resolves/preloads independently. [Loader ownership](rfdetr-training.md#logical-lanes-and-global-batch)
owns sharing/cancellation; [compiled loading](datasets.md#loading-a-compiled-file)
owns physical reads/upload/consumer retirement. Runtime prefault/gathers use
existing reader pools with per-stream task ceilings, never compiler class floors.

## H2D and GDRCopy

Compiled readers default to [Auto](gpu-dma.md#startup-selection).
[H2D](datasets.md#default-h2d-path) is the initial comparison preference
when direct file access is unavailable. Select [GDRCopy](datasets.md#gdrcopy-path)
explicitly where exposed.

```bash
./mmltk --gui --gdrcopy
./mmltk bench --compiled ./compiled/train.bin --gdrcopy
```

Desktop transport applies to Train/Validate/Predict/Explore for the session
without rewriting settings. Explore recreates runtime on relevant saved device/
placement/transport changes. Unsupported GDRCopy fails without fallback.
Prepared slots retain pixel and descriptor capacity across reads. Workflows
that consume labels stage each record's indexed extent. Pixel-only GDR reads
can gather an optional CPU view on demand. [Prepared batch storage](datasets.md#prepared-batch-storage)

The private static library builds from `third_party/gdrcopy`; notices install at
`/opt/mmltk/share/mmltk/licenses/gdrcopy`. Mapping can use `/dev/gdrdrv` or CUDA
DMA-BUF mmap. Wrapper exposes an existing node without installing a module.
`GDRCOPY_USE_DMABUF_MMAP=1` explicitly selects DMA-BUF; an allocation's backend
cannot change. `MMLTK_GDR_TRACE_FILE` enables mapped-buffer JSONL with wrapper
path rewriting; `MMLTK_NUMA_TRANSFER_TRACE_FILE` is separate. [Logging](logging.md)
owns correlation.

## Workflow runtime retirement

[Training lifetimes](rfdetr-training.md#attempt-execution-and-target-lifetime)
separate pinned metadata/mask DMA from targets consumed through backward.
Count/gradient work joins metric completion before optimizer mutation.
Augmentation parameter upload and final image/donor consumption also retire
separately; submission alone proves no physical completion.

Validate/Export/Predict reuse only identical captured configurations.
[CudaRuntimeResources](../src/controller/subsystems/system/detail/cuda_runtime_resources.cpp)
retires actual sessions/streams: bind owner device → prove completion → close
session → destroy stream → restore caller device. Successful retirement is
idempotent and seals that session; ordinary settled failures allow safe retry.
Unproved completion/release/context restoration retains the exact aggregate in
bounded terminal custody and seals workflow admission, including partial
construction. Terminal leases reserve before work; destruction/diagnostics do
not prove safety.

Session close retires count/readback/annotation storage.
[PinnedHostBuffer](../src/frameworks/gpu/memory/pinned_host_buffer.cpp) shares
terminal authority across owner/output/tensor views; explicit or last-borrower
unregister/context failures retain storage at that authority.
[PredictionCountStorage](../src/backend/models/rfdetr/inference/prediction_count.cpp)
shares one registered batch allocation; compatible unborrowed storage retains
capacity, while borrowers/device changes require independent writable storage.

[ValidationSampleOutput](../src/controller/subsystems/validate/detail/validation_sample_output.cpp)
shares retirement authority across receivers, flushes saved-image writes before
changed headless replacement, and keeps valid graphics receivers fixed. Frames
retain context/storage independently of pools; [sample lifecycle](rfdetr-workflows.md#evaluation-metrics-and-retained-samples)
progresses without rendering.

Live's visual worker creates its image runtime on the admitted GPU and reuses it
when restarting on the same GPU. When the GPU changes, the worker stages a new
runtime, copies any retained image into its pool and updates the paired metadata.
Only a successful startup installs the replacement and admits new frames. A
cancelled start with settled cleanup preserves the previous output. Existing
readers can finish on the old GPU while capture proceeds on the new one. The
worker retires the old storage when physical use and borrowed reads settle.
[Live startup](../src/controller/subsystems/live/live_system.cpp) · [Visual runtime owner](../src/controller/presentation/visual_runtime_owner.cpp)

## Inference lanes and borrowed inputs

[InferenceLanes](../src/backend/models/rfdetr/core/inference_lanes.h) bounds streams,
lane-local storage, and ordered completion. Validate/Predict/training validation
own independent settings. Admission respects source population/backend batch
capacity; single-image prediction uses one lane. Physical capacity does not
multiply logical batch.

Work can finish out of order, but callbacks/saves deliver in source order;
pressure waits for oldest result. Native weights may share tensor storage while
execution caches stay lane-local. ONNX bindings are per lane; TensorRT shares
engine with independent contexts/streams. Reuse requires artifact, weight kind,
shape, precision, batch, and capacity match. Training models remain independent.

Compiled Predict and Validate use one reusable pixel-only ring per backend
pass, with a default depth of two batches. Its slots read ahead and deliver
complete logical batches in order. Depth is independent of inference lane count.
Pixel copies requested for preview and lane-local normalization run on the consumer stream. The
loader records an event after those reads so a slot can refill while inference
continues. The final batch contains only the remaining source rows. For example,
an effective batch size of 100 and a limit of 103 produce reads of 100 and 3.
A fixed-shape backend can pad its forward input and delivers only real rows.
[Compiled loader](datasets.md#loading-a-compiled-file) · [Validation settings](rfdetr-workflows.md#evaluation-metrics-and-retained-samples)

Video frames borrowed until decoder advance copy
into lane input; decoder stream waits before advancing. Pause stops admission;
Stop/errors/partial setup/callback failure drain work before release.

## Evaluation readback and matching

A training-session forward lane normalizes a pixel batch, runs the model and
postprocesses its final predictions. A separate CUDA stream waits on prediction
readiness and copies selected outputs to a reusable pinned slot. The slot keeps
the source tensors until copy completion. Once the readback has its dependency
and the forward lane has settled its own work, another forward can run while
CPU workers match the previous batch. Rebinding a different source, parameter
version or weight kind drains outstanding work and prepares inference clones
for the new weights. Hungarian assignment and other objective workspaces stay
with training. [Evaluation runtime owner](../src/backend/models/rfdetr/training/evaluation_run_owner.cpp)

Readback slots retain counts, scores, labels and boxes. Mask evaluation also
copies bit-packed masks. OKS matching transfers only the joint coordinates
into reusable device and pinned host buffers. A selected sample retains the
full task output it needs for display. Capacity follows admitted batches,
forward lanes and CPU matching workers. Reuse waits for both transfer
completion and the last CPU reader. A failed CUDA settlement seals the pool
and retains the unsettled storage with its first failure. [Prediction staging](../src/backend/models/rfdetr/training/evaluation_runtime.cpp)

Standalone Validate copies each delivered prediction's metric fields into a
bounded set of reusable CPU buffers before its borrowed callback returns.
Samples consume their paired pixels and annotations within that callback.
Both paths submit per-image matching to the evaluator and merge completed
results in submission and image order. When the queue fills, the caller waits
for the oldest batch. Cancellation and partial submission join outstanding
readers before releasing their inputs. Global score ordering, COCO limits
and OKS matching still apply across the evaluated images.
[Standalone Validate](../src/backend/models/rfdetr/inference/validate.cpp)
· [Evaluator and matching queue](../src/backend/models/rfdetr/core/evaluator.cpp)
· [Metric semantics](rfdetr-workflows.md#evaluation-metrics-and-retained-samples)

## Prediction preview storage

[PredictionPreviewPool](../src/controller/subsystems/system/detail/prediction_preview.cpp)
retains source representation: RGB8 uses three bytes/pixel in pinned/device
storage and [converts directly](../src/backend/imaging/raster/chw_image.cu) to
pitched opaque RGBA; CHW float retains its conversion. Box/run alignment survives
either layout. Admission checks the float-sized aggregate limit before compact
allocation. Reuse retains representation after decoded release; all owners
survive their copy/conversion completion. This is separate from model inputs and
[prediction-mask readback](rfdetr-workflows.md#incremental-prediction).

Replacement resolves execution before free-slot mutation; pre-submission refusal
preserves receiver allocation/source. Frames expose actual receiver device.
[Raster](../src/backend/imaging/raster/raster_cuda.cu) scans overwrite-only box/digit/
analysis-mask writers backward to the last matching writer; blended masks and
Validation additive GT/Det preserve forward composition.

## Live camera input

The camera worker probes single-plane V4L2 formats and frame intervals.
An exact size takes priority, with [format preference](../src/backend/media/capture/detail/v4l2_formats.h)
BGR3, NV12, then MJPEG (`MJPG`). If none matches exactly, V4L2 can use a
smaller supported size within both requested dimensions.
The driver-returned dimensions, strides, buffer sizes, color matrix and range
govern allocation and conversion. Source-controlled mode requests the maximum
advertised rate; explicit caps request a driver interval and retain arrival
limiting when the driver cannot change cadence while streaming.

The V4L2 USERPTR ring uses persistent NUMA-local, CUDA-registered host pages.
The UVC driver assembles USB payloads there. For MJPEG the
[capture worker](../src/backend/media/capture/capture_session_preview.cpp)
decodes each valid compressed payload into BGR in the same host slot and
discards undecodable frames. CUDA uploads from registered host pages.
One asynchronous 2D copy transfers a full NV12 frame. A
crop transfers luma and chroma rectangles separately, including the enclosing
chroma cells at odd origins and extents. A short NV12 frame must still
include the final visible chroma row.

The last upload from a host slot releases it for requeue. A separate completion
protects the pitched device staging while the GPU converts NV12 to BGR using
the negotiated matrix and range. Output readers retain only the completed BGR
slot. BGR3 can upload directly into the output slot, with staging available
when the preview needs resizing. The negotiated ring and bounded staging pool
survive crop edits. CUDA ingress streams use the highest priority supported by
the device. Camera cadence and transfer bandwidth depend on the camera, link,
driver and GPU. [Camera owner](../src/backend/media/capture/capture_session_device.cpp) · [Transfer and retirement](../src/backend/media/live/live_video_ingress.cpp) · [Conversion](../src/backend/media/video/video_frame_convert.cu)

Ordinary camera capture and ingress threads use `SCHED_RR` priority 10, within the
wrapper's `RLIMIT_RTPRIO` ceiling of 10. They take their eligible logical CPUs
from one physical core local to the selected GPU, using the Linux performance
core mask where available. Live selects a separate core for decisions and
excludes its siblings and the reserved camera CPUs from the analysis group.
[Analysis](../src/backend/media/live/live_analyzer_worker.cpp) retains that
group while constructing and running model providers. Required scheduling
policies are verified at admission and restored on exit.
[NUMA topology](../src/common/system/numa_topology.cpp) · [Session placement](../src/backend/media/live/live_session_controller.cpp) · [Wrapper limits](../tools/mmltk.cpp)

### Supervised USB transports

The [mode selector](../src/backend/media/capture/usb_video.cpp) accepts
Elgato 4K X product IDs `0fd9:009b`, `0fd9:009c` and `0fd9:009d`. It checks
bulk UVC descriptors and the measured link speed, including USB 2.0. Only
uncompressed BGR3 or even-sized NV12 can qualify. Within the requested
dimensions it favors the largest area, then the fastest cadence up to
120 fps for ranking, then BGR3. The actual rate comes from the eligible
frame intervals. A cap without an exact match leaves limiting to ingress.
See [route selection](gpu-dma.md#camera-and-desktop-admission).

[Supervision](commands.md#supervised-camera-capture) reserves four physical
cores. Only the readiness worker enters the isolated partition for V4L2.
The host USB comparisons also activate three writer threads, each pinned to a separate
reserved core. The supervisor verifies the actual workers, affinity,
`SCHED_RR` priority 10, locked working storage and controller IRQ placement.
Ingress and inference remain outside that partition.

The [direct VRAM session](../src/backend/media/capture/usb_vram_session.cpp)
uses a device request ring and GPU frame assembly. It validates negotiated
mode and source order and keeps physical custody through final release.
Auto can decline before admission. A strict or active failure surfaces
directly. [Full capture validation](gpu-dma.md#camera-and-desktop-admission)
requires a real model result and physical consumption.

One window in the existing GPU reservation stays with the USB producer.
Packed sources dedicate the otherwise unused conversion window to reception.
Each frame gets one attempt to acquire a publishable source and any required
conversion destination. If admission is busy or a reader still owns the space,
USB receives and validates the frame in its private window. That window never
becomes a discoverable image. A busy handoff also drops the offer immediately.
Valid arrivals still advance source order and cadence. Capacity drops and
corrupt frames have separate counters. The next frame retries publication
without replaying a backlog. Shutdown drains USB and GPU work before releasing
the private window.

The [usbfs owner](../src/backend/media/capture/usb_capture.c) reaps a bounded
**host** request ring for the comparison routes below. Frame IDs,
payload headers, error flags, end-of-frame and exact byte counts govern
assembly. Incomplete or corrupt frames are discarded.

| [Route](../src/backend/media/capture/capture_transport.h) | Transfer from the USB ring |
| --- | --- |
| `UsbDmaRows` | Asynchronous host-to-device uploads split by disjoint row bands, BGR3 or even-sized NV12 |
| `UsbDmaChannels` | Strided uploads for disjoint channels of interleaved BGR3 |
| `UsbGdrRows` | CPU writes to disjoint row bands through the GDRCopy driver mapping. Whole-buffer DMA-BUF synchronization cannot support these writers. |

The upload routes try CUDA registration of the request ring. Unsupported
registration can require pinned frame staging. The [USB session](../src/backend/media/capture/capture_session_usb.cpp)
separately records persistent USB memory and CUDA registration. Ingress
waits for the writers, then copies the selected device rectangle into its
output or conversion storage. Request reuse, frame reuse and output reuse
each wait for their last physical reader. Uncertain completion retains the
affected storage. None of these routes implements [card-to-VRAM DMA](gpu-dma.md).
Isolated and USB hardware performance remains unqualified where host admission
is unavailable. [Physical comparison requirements](validation.md#packaged-performance-comparisons)

## Live timing

The compact **Frame timing** rows use one capture session and the Linux monotonic clock.
A source arrival is a usable dequeued image before rate caps, occupied slots or
supersession. Each distinct arrival advances the source ordinal. CUDA stream
callbacks record the host clock immediately before and after each detector
operation. These boundaries include host callback scheduling jitter. The first
start and last completion cover all admitted crop lanes. A missing lane
measurement leaves that frame's detector interval unavailable.

The receiver timestamps the commit of the paired native pixels, assistance and
drawing. The browser carries that visual revision through the submitted canvas
texture to the matching Wayland surface commit. Direct `CLOCK_MONOTONIC`
feedback with both hardware-clock and hardware-completion flags supplies a
measured screen timestamp. If either flag is absent, the time is estimated.
Firefox also accepts `CLOCK_MONOTONIC_RAW` by bracketing a fresh raw-clock read
with two monotonic reads at most 1 ms apart. It translates the timestamp using
their midpoint and marks the result estimated. An invalid timestamp, unsupported
clock, failed or ambiguous clock reading, discarded commit or unmatched texture
leaves the screen duration unavailable. [Clock conversion](../third_party/firefox/widget/gtk/WorkspacePresentationClock.h) · [Wayland feedback](../third_party/firefox/widget/gtk/nsWaylandDisplay.cpp) · [Presentation-time protocol](https://wayland.app/protocols/presentation-time)

Frame budgets subtract the measured source-to-stage elapsed time from the mean
observed source interval. Each two-second average weights completed source
samples equally. An observation enters the half-open monotonic interval in
which its native collector accepts it. A late detector or screen receipt
therefore appears in the next readout with its original physical duration.
The browser reads the resulting native averages and counts on every delivered
snapshot. Independent feedback for older physical presentations contributes its
distinct source sample. The backlog subtracts the source ordinal shown at the
latest physical presentation from the newest observed ordinal, including when
a newly shown analyzed image came from an older source. Held frames can
accumulate backlog. Hidden or replaced surfaces require a fresh receipt.

Firefox may coalesce several ready canvas textures into one selected image.
Unselected texture keys expire silently. A returned compositor receipt whose
key expired makes its observation interval incomplete. Retiring the surface
clears current proof and preserves completed samples. Physical callbacks use
the active socket independently of Iced updates and repaint requests.

Compositor and browser receipts use bounded storage. Each browser connection
sends ordinary input first, then up to four scalar receipts when the socket
has byte capacity. A one-shot low-water callback resumes a blocked queue.
Overflow carries the first and last observed timestamps. The collector marks
its receipt interval incomplete, together with the still-visible preceding
interval when the missing observations overlap it. A good receipt can restore
current display proof immediately. The affected screen averages stay
unavailable while native capture and detector measurements continue.

The direct USB measurement starts at observed participating request
completion. Other capture measurements use the V4L2 monotonic timestamp
or PipeWire producer PTS. V4L2 **Source → host** ends immediately after
successful dequeue. Raw UVC device timestamps lack a verified translation to
this clock. USB measurements use matched request, writer and readiness
observations separately. **Host → GPU** includes scheduling, upload, conversion
and callback dispatch. Delay before the driver or producer timestamp lies
outside these measurements.

| Measurement | Endpoints |
| --- | --- |
| Capture → GPU | Source timestamp to completed GPU input, observed by the ingress callback |
| Model inference | Provider call, including preprocessing and output processing, through physical completion |
| Source → initial decision | Source timestamp through the first completed policy decision on that inference, including its required readback and assistance |
| Source → producer ready | Source timestamp through native receiver commit of the paired analyzed pixels and metadata |

Capture, initial-decision and producer-ready FPS each divide the number of
completed intervals by elapsed time across up to 15 completions. Two completions
establish the first rate. A valid completion can contribute to cadence even
when a missing or incompatible source timestamp prevents an age measurement.
The producer counts distinct inferred physical sources, including empty results
and the first **Hold next** commit. Re-evaluating a held source,
reusing a stationary frame after a crop change or redrawing the browser adds
no producer sample. The windows use fixed storage and constant work per event.
Model/crop changes reset the corresponding analysis measurements. Start resets
run counters. Consumer drops cover capture, ingress and model pressure and
exclude intentional rate-cap skips. Browser draw submission and physical
monitor presentation have independent timing.
[Timing windows](../src/backend/media/live/live_performance_window.h) · [Receiver commit](../src/controller/subsystems/live/live_system.cpp) · [Trace fields](logging.md#live-pipeline-timing-evidence)

## Live screen input

PipeWire inspects the authorized monitor's advertised rates. A cap can change on
the same running session. Each source first requests the rate and limits arrivals if the reported rate exceeds
the cap or remains unknown. The UI reports source and negotiated cadence
separately. [Live controls](gui-interaction.md#live-capture-and-analysis) · [Arrival rate handling](../src/backend/media/capture/detail/arrival_rate_limit.h)

PipeWire negotiates packed BGR/RGB formats, including formats with alpha or
padding. Auto offers DMA-BUF format/modifier pairs supported by the selected
Live device, followed by shared memory. [Strict desktop DMA](gpu-dma.md#camera-and-desktop-admission)
requires DMA-BUF. An unresolved modifier choice waits for the
producer's selected format on the capture worker; it does not restart negotiation
or block application input. Transient link bind/destroy races can settle while
the authorized monitor remains active. Explicit source removal and terminal
stream or link errors end capture. Each process callback drains up to the
source buffer limit, returns superseded buffers and applies the arrival cap to
the newest valid candidate. A borrowed frame stays readable while newer buffers
arrive. Both transfer paths sample the visible rectangle in its negotiated
orientation. Gap or empty frames produce black pixels.
[Stream negotiation and leases](../src/backend/media/capture/detail/pipewire_stream.cpp)

| Source and route | Transfer into Live's pitched image |
| --- | --- |
| DMA-BUF, direct desktop | EGL imports the source. A GL compute shader samples the crop or fitted preview into the reserved GPU source slot in the selected channel order. Cross-device publication requires an admitted peer writer. |
| DMA-BUF, ordinary PipeWire | A GL shader packs the sampled bytes into a reusable CUDA-registered RGBA8 texture. CUDA maps it after the draw, copies active row bytes into the pitched slot with `cuMemcpy2DAsync`, then unmaps it. Pixels stay on the GPU. |
| Shared memory (MemFd) | The transfer packs the requested samples into reusable NUMA-local pinned pages. Contiguous BGR rows use a row copy. Eligible four-byte layouts pack four pixels at a time with SSSE3 where compiled, with scalar tails. Other layouts use the negotiated pitch, transform and channel order. One asynchronous 2D upload fills the ingress slot. |

Each DMA-BUF producer allocation gets a GL input texture on first use. The transfer
reuses it while the weak allocation identity and exact EGL plane attributes
match, including dimensions, format, FDs, offsets, strides and modifier. The
weak identity allows PipeWire to recycle the buffer between frames. Each draw
holds its own frame lease through the physical read, with implicit DMA-BUF
fences ordering producer writes. Expired or replaced imports can retire after
prior reads settle. On the ordinary path an incompatible import can withdraw that
format/modifier pair and renegotiate on the same authorized remote. A completed
non-neutral replacement transfer resolves the failure.
[Frame lease](../src/backend/media/capture/screen_capture_session.h) · [EGL attributes and thread binding](../src/backend/media/screen_egl.h)

Screen capture owns a private CUDA context, a highest-priority nonblocking copy
stream and a highest-priority nonblocking stream and ready event per ingress
slot. Persistent events order the copy and slot streams. The slot callback
wakes the Live worker, which settles the transfer before publishing the slot.
The GPU framework maps device-local virtual memory for access by other contexts
on that device. A published slot retains its allocation, stream, event and
capture context through the last reader, including after the session closes.
Unproved completion or release retains the affected resources in terminal
custody. Camera ingress uses its own `cudaMallocPitch` storage.
[Screen transfer](../src/backend/media/live/screen_frame_transfer.cpp) · [Ingress](../src/backend/media/live/live_video_ingress.cpp) · [Device allocation](../src/frameworks/gpu/memory/virtual_device_allocation.cpp)

Applying a crop reserves the required output capacity before committing the
edit. Live then reacquires the newest frame with matching geometry. A
stationary monitor can supply its retained frame. Capture and inference feed
the existing GPU presentation path.
[Crop activation](../src/backend/media/live/live_processing.cpp) · [Display handoff](#shared-workspace-interoperability)

## Live inference and retained results

Ingress lends each immutable pitched BGR frame with its CUDA readiness event.
Capture replaces one waiting model input with the newest frame. A completed
result keeps the image the provider read, even when newer input is queued.
Replacement cannot reclaim an acquired read.

The [interactive adapter](../src/controller/subsystems/live/native_live_algorithm.cpp)
keeps one raw history slot. The delayed-reader fixture can request its
configured history. Held images, the display and Annotation have independent
reads. The [Live receiver](../src/controller/subsystems/live/live_system.cpp)
reserves one of its five output slots for replacement. While following,
it shares up to four recent analyzed results, counting the latest commit,
to cover the interval between offering image metadata and receiving a
**Hold frame** click. These references alias the existing pixels. An older
offer must match the capture and model generation during processing.
Capture progress, a new mapping, peer changes or output pressure can retire
unselected offers. Selecting an older offer republishes its exact analysis
on the held path. [Hold requests](application-wire.md#live-capture-and-frame-geometry)

There are two distinct places a newer input can win. On direct USB, an
already completed device publication can be replaced before Live checks
out its slot. [The audit](../src/acceptance/tests/wayland/performance_audit.cpp)
counts `replaced_before_live_checkout` only for a matching arrival with
no Live-ready sample or prior successor and a verified later ordinal in
the same session. Its timestamp cannot precede the displaced source.
A successor beyond the window needs a matching trailing observation.
The displaced image gains no artificial ready time. Separately, a newer
Live input can replace the pending model input before execution
(`PendingReplaced`). Keep both counts distinct from corrupt or dropped
capture and from repeated display of one retained image.

The model worker reserves collection capacity before forward execution. An ordered
decision worker reads one completed result while the model can execute the
next. If the decision is still busy, that next result waits in the model stage.
Composition and storage run independently. Bounded device-output and compact
pinned slots remain charged to the capture run across provider replacement
and healthy analysis-worker restart. Each reader keeps the exact source and
any device mask allocation through its last physical read. Compact readback
waits for a submitted transfer. A successful zero-byte batch can advance
immediately. Under storage pressure the collector delays new forwards and
drains admitted writes, while preview and capture remain available.
[Processing](../src/backend/media/live/live_processing.cpp) · [Analyzer](../src/backend/media/live/live_analyzer_worker.cpp) · [Compositor](../src/backend/media/live/live_compositor.cpp)

Retained Live allocations share the run's primary CUDA context lifetime. A
reader can release its last reference after the capture owner has detached.
Release selects that context, settles the owned handles, and restores the
caller's exact context, including an absent context or an isolated context on
the same device. Failed release retains the context alongside physical custody.

The Native provider uses the same RF-DETR inference lane as prediction.
For compatible final tensor bindings, the [Live GPU pipeline](../src/backend/media/live/live_gpu_pipeline.cpp)
writes each crop directly to normalized planar FP16 or FP32 model input.
It times nearest and bilinear sampling on the same leased source during
setup. With multiple regions it also compares combined and separate
launches. Automatic execution uses the fastest measured configuration.
Matched dispatch tests hold sampling at nearest and combine the crops.
A provider without an exposed destination retains its own preprocessing.
Boxes, keypoints and masks map back to the full crop. [Model input conventions](rfdetr-workflows.md#model-input-and-detection-selection)
[Input conversion](../src/backend/imaging/raster/image_operations.cu) · [Provider](../src/backend/models/rfdetr/inference/rfdetr_analysis_provider.cpp) · [Normalization](../src/backend/models/rfdetr/core/gpu_batch_preprocessor.cpp)

Native, ONNX and TensorRT use shared code to deliver selected boxes, classes,
confidences, mask planes and named keypoints into caller-owned storage.
The lane retains its engine and stream across frames. Reusable output slots
are sized for the admitted model heads. RF-DETR segmentation retains selected
logits at model resolution on the GPU, where the renderer samples them for
the crop. Reusable pinned buffers carry compact counts and object metadata
to the host. The ONNX lane reuses tensor descriptors and bindings for compatible
addresses and shapes, rebinding inputs when the provider requires a feed copy.
TensorRT retains its input shape and tensor addresses between compatible
submissions. Physical completion protects borrowed streams and output storage
through release and close, including partially admitted work.
[Native lane](../src/backend/models/rfdetr/inference/native_inference_lane.cpp) · [Selected outputs](../src/backend/models/rfdetr/inference/analysis_delivery.cpp) · [Retained product](../src/backend/media/live/live_analysis_product.h)

For a compatible fixed TensorRT profile, the provider warms the actual
preprocessor input and retained output bindings during installation. It waits
for that private submission to settle before reporting readiness. The first
real frame remains eligible for delivery even if a newer input is waiting.
A varying profile uses the caller's batch on ordinary submissions.
[Provider priming](../src/backend/models/rfdetr/inference/rfdetr_analysis_provider.cpp) · [First frame delivery](../src/backend/media/live/live_analyzer_worker.cpp)

When the complete Live graph is available, host submission can run it
directly. For an independently releasable source, installation compares
the source-triggered and host entry points on the same image and checks
selected output fingerprints. Automatic selection admits the matching
device entry only when its measured time is no greater than the host
entry's. The source must be independently retained, have a valid producer
generation and avoid overlap with model inputs. Only a waiting subscriber
can use this path. Already queued work uses host submission. Installation
and replay are distinct from
[measured frame dispatch](validation.md#matched-host-and-device-dispatch).

Each TensorRT lane owns its execution context on its worker stream. A fixed
profile on an explicit nonblocking stream can capture the model enqueue and
replay it while input shape and buffer addresses stay stable. New pixels can
use the same input allocation every frame. Preprocessing, postprocessing,
copies and completion stay outside the graph. Rebinding retires the executable.
A supported capture refusal returns to ordinary enqueue after the stream is
settled. Physical CUDA, allocation and TensorRT failures propagate to the
owner. [TensorRT lane](../src/backend/ml/runtime/backend_tensorrt.cpp)

Following capture copies clean and semantic planes independently into the
receiver and settles both before committing one immutable image. Sparse
drawing uploads the changed visible candidate indices, and skeleton drawing
clips work to projected bounds. Reusable storage grows with demand. Held
rendering writes directly when the receiver shares the creating CUDA context.
Otherwise it renders on the source device, transfers the completed result and
restores the caller's CUDA binding. [Candidate drawing](../src/backend/media/live/live_instance_drawing.cpp) · [Held renderer](../src/backend/media/live/live_held_renderer.cpp) · [Receiver copy](../src/controller/subsystems/live/live_receiver_copy.cpp)

Opening the retained image in Annotation reads the needed mask planes one
object at a time into reusable pinned scratch on the Annotation worker. It
samples them in the chosen image geometry and writes editable row runs.
The product keeps its GPU storage until these reads finish. Both explicit mask
readback and screen shared-memory upload use the shared pinned-buffer facility.
[Retained mask read](../src/backend/media/live/live_analysis_product.cpp) · [Document materialization](../src/controller/presentation/visual_document.cpp) · [Annotation worker](../src/controller/subsystems/annotation/annotation_system.cpp) · [Pinned storage](../src/frameworks/gpu/memory/pinned_host_buffer.h)

## Image assistance

Live and Annotation share one GPU implementation of HSV membership, edge
criteria, connected selection and morphology. Sobel and Scharr threshold
gradient magnitude. Canny uses Sobel derivatives and suppresses nonmaxima in
the gradient direction with a deterministic tie break. It labels surviving
low-threshold pixels with eight-connectivity, then retains components that
reach the high threshold. Connected selection labels eligible pixels inside the active
domain (inside or outside its rectangle), applies wand and brush Add/Subtract
operations in order, and can grow, shrink, close or feather the result. Color
membership and solid coverage produce fractional selection coverage; brush radius and
hardness control circular dabs. Optional boundary inclusion adds adjacent edge
pixels. NPP handles component labeling, morphology and box-filter feathering;
CUDA folds selection operations. Live preview and ordered mask refinement
share the decision worker and reuse the same completed forward. Live disables
confidence-evidence reductions and retains the model's original scores. Detection
and authored-region masks occupy compact ROIs in retained high-water GPU storage.
Preview and mask pools grow to the admitted readers' concurrency high water;
each slot becomes reusable only after its last retained reader releases it.
Optional class stacking resolves one device pixel-ownership map with two sweeps
of compact mask support, rather than pairwise mask intersections. It removes
covered pixels in place and reads back only fitted bounds through pinned storage.
The display resolves mask order in projected coordinates after smoothing, using
reusable device ownership storage shared across crop and authored-mask draws.
Workspaces reuse device scratch and pinned readback capacity. Scratch growth and
retirement use stream-ordered allocations on the owning worker, with completion
proved before resource release. Within an evaluation, identical consecutive
edge settings and processing areas reuse their edge map; an edge-only preview skips wand and cleanup
work. Refinement skips membership-output kernels when no output is requested.
When refinement and a cleaned selection preview are requested together, the
worker evaluates the same configured cleanup on the visible selection while
retaining the original membership for the ordered mask edit. It reuses the
selection field for direct color and edge criteria and reserves independent
scratch when a materialized membership aliases that field.
Edge filters use the layer or target rectangle with a filter halo, retaining
source coordinates in compact edge storage. Mask cleanup works on the target
ROI; outside-region selections retain the full source scope. Smart fill builds
three device histograms from the incoming mask, takes channel-wise trimmed means,
and labels fixed-color-range support bounded by separable hint dilation and the
edge map. Component selection uses overlap with the original hint. Optional
edge-gap closing precedes this traversal. Closing and hint dilation use NPP's
rectangular max/min filters, passing dimensions directly instead of a device
structuring mask. The final support constrains later
contour cleanup. Pixel processing and component choice stay on the GPU, with
reused workspace storage and no image download for the hint.
Component counting aggregates equal labels within each warp, and largest-island
selection reduces each block before updating the shared maximum. Refined-mask
drawing limits raster coverage to the transformed fitted bounds.
Opening an assist workspace preloads its own CUDA kernels and prepares NPP's
filter families on a private 32×32 tile before admitting frames. Initialization
storage is released on the worker stream before binding the source; the configured
byte budget bounds retained evaluation scratch. This moves first-use filter
initialization out of recipe changes while preserving the loading policy of model
runtimes such as TensorRT.
See [NVIDIA's lazy-loading concurrency guidance](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/lazy-loading.html).
Color picks, compact seed eligibility, fitted bounds and requested mask runs
are read from the exact source under the GPU owner's completion rules.
[Shared recipes](../src/backend/imaging/image_assist_settings.h) · [Workspace and NPP operations](../src/backend/imaging/raster/image_assist.cpp) · [GPU kernels](../src/backend/imaging/raster/image_assist.cu)

## Checkpoint and export readbacks

[TensorReadbackBuffers](../src/backend/ml/cuda/tensor_readback.h) reserves a complete
ordinal tensor inventory for each immutable snapshot. CUDA copies use pinned
GPU-local host storage/per-device streams and finish before CPU archive/export
reads; views release before reuse. Session drain precedes checkpoint staging;
readers finish before mutation. [Session/candidate identities](model-merging.md#artifact-layout-and-formats)
remain distinct and EMA updates stay on GPU.

[Torch stream scope](../src/backend/ml/cuda/detail/torch_cuda_scope.cpp) establishes
a driver context on new threads before pinned/tensor work, including reused
Torch stream tables. [Image context](../src/frameworks/gpu/image/image_buffer.cpp)
balances isolated-context creation's stack entry before normal binding/retirement.
Actual context/completion governs use, not device index alone.
[Perceptual resizing](datasets.md#optional-perceptual-downscaling) owns separate
CUDA scratch/custody.

## Shared-workspace interoperability

Firefox owns two persistent foreground slots, each a linear Vulkan
`R8G8B8A8_UNORM` image with independent memory, separate from raw-product pools.
Opaque memory/timeline FDs cross `SCM_RIGHTS`; matching-device CUDA imports a
pitched view. This differs from GDR CPU DMA-BUF mapping and compositor DMA-BUF.

[Firefox integration](../third_party/firefox/gfx/wgpu_bindings/src/server.rs)
checks actual device format/type/tiling/usage/export support. Direct sampling
also needs linear sampled-image/filter capability for exact external usage.
Negotiation supplies UUID/incarnation, capacity, pitch, image offset, allocation
size/alignment/type bits/dedicated requirement, rechecked on actual image binding.
Direct images retain tracked `GENERAL`; unsupported sampling uses a bounded
reusable GPU [sample arena](gui-interaction.md#native-gpu-custody-and-completion).

```text
Native capacity request on rendering device
→ Firefox layout negotiation / independent allocation / binding
→ initial external transition and exported memory/timeline FDs
→ producer imports full allocation / fills from authoritative raw data
→ Presentation publishes completed image with paired opaque metadata
→ browser binding acquires latest completed image locally
```

Initial `UNDEFINED` transition precedes filling and cannot preserve prior pixels.
First admission/replacement/growth prepares new storage while retaining last
completed product. Later source ownership exchanges use `GENERAL`; copied sample
storage returns to shader-read layout.

[ImageWorkspace](../src/frameworks/gpu/image/image_workspace.h) admits physical
access. [ImportedImageBuffer](../src/frameworks/gpu/image/imported_image_buffer.cpp)
checks CUDA UUID, retains backing FD, and passes a consuming duplicate to CUDA.
Full allocation maps at zero; image view is `base + image_offset` with negotiated
pitch. Release frees mapped base, destroys external memory, then backing/context.
Allocation size/offset/dedicated flags/Vulkan alignment differ from CUDA VMM
granularity, which is not mapping metadata here.

Owner-thread completion/settlement/cancelled writes wake display availability
after unlocking only when physical storage is available. Held reads retain custody;
next dirty render/admission resumes on real availability. Product/display wake
callbacks are separate; detach emits its wake independently. Exceptions are
contained and wakes grant no access. Backing survives browser retirement/exit
while aliases/work remain. Firefox partial-construction/registry/IPC/destruction
owners retain Vulkan devices. Exit proves neither completion nor reuse safety;
[presentation custody](gui-interaction.md#native-gpu-custody-and-completion)
owns final source/callback/draw/terminal settlement.

[SystemImageRuntime](../src/frameworks/gpu/runtime/system_image_runtime.cpp) binds
before model release and destruction; failed binding/incomplete release retains
model/context/stream with cause. Live [slot claims](../src/backend/media/live/detail/live_slot_state.h)
make at most one compare/exchange; callers still own waits/publication and must
prove CUDA completion.

Different raw/display devices use workspace-owned peer transfer or reusable
pinned staging/receiver storage; imported UUID still matches display device.
Clean-only same-device work may fill final storage directly; semantic planes use
controller fused raster. Late layout readiness finalizes retained raw work without
repeating domain operations. Same-GPU display stays on GPU. Host staging for
non-peer cross-device routes and explicit small pixel probes are separate paths.

### Explore atlas sampling

The [gallery geometry](../src/frontend/iced/src/presentation_surface/gallery.rs)
uses the layout paired with the displayed image. Both direct sampling
and the reusable GPU copy feed the same [WebGPU renderer](../src/frontend/iced/src/presentation_surface/renderer.rs).
It maps a preview point to a logical row and column, skips the gaps and
caption space and samples the square cell at physical row
`(row_origin + logical_row) % row_capacity`. The shader limits coordinates
to cell texel centers so linear filtering cannot blend adjacent samples.
Visible row count can be smaller than allocation capacity.

The filmstrip and its enlarged preview read from the same row. Changing
the featured sample changes that mapping without another atlas transfer,
per-card copies or host readback. The same rectangles place
[labels](../src/frontend/iced/src/presentation_surface/labels.rs) and
resolve [hits](gui-interaction.md#explore-gallery-and-displayed-geometry).
Native [tile residency](datasets.md#explore-thumbnails-and-atlas-residency)
and GPU custody continue to govern reuse and replacement.

### Browser canvas descriptors and submission custody

The compositor canvas uses separate DMA-BUF storage. Firefox retains the ordinary
wgpu-validated descriptor and HAL projection, including usage, zero initialization,
and view formats, without another handwritten mapping. Recycle requires same
Vulkan device and complete descriptor.

Canvas accepts `BGRA8Unorm`, 2D, one layer/mip/sample. Modifier selection intersects
compositor/driver support for exact extent, HAL usage, `ALIAS` creation flags,
and view formats; it requires DMA-BUF import/export and **1–3 planes**. Unsupported
capability returns a controlled API error; allocation retains Vulkan status.

Each handle retains signal semaphore/exported FD. Unsent signals may leave the
pending queue; accepted submissions retain a separate reference through their
exact fence. Completion worker services accepted work while idle/after later API
errors. Handle drop/recycle releases only its custody, without an empty submission
or dropping-thread wait. Timeline completion uses a second `VkSubmitInfo` after
canvas signals in the same `vkQueueSubmit`, not a second queue call. Fence
completion releases the submission reference; final owner destroys semaphore/
device custody without a reference cycle. [Signal diagnostics](logging.md#physical-presentation-evidence)
observe those boundaries.

### Display transfer coverage

`ImageWorkspaceDamage` retains **64 transitions**, each/query at most **8
rectangles**. Overlaps merge conservatively; touching rectangles merge if union
is rectangular. Overflow coarsens to enclosing rectangle, then extends it.
Empty partial changes retain an empty rectangle for finalizer validation.
Missing chains/owner changes/full damage require full coverage.

Workspace validates exact allocation, initialized extent, prior owner/revision;
missing/incompatible baseline forces full fill. Cross-device partial transfer
clips each plane, retaining coordinates/pitches. Pinned staging packs combined
region bytes. Raw borrows survive transfer; scratch survives final display.
[Raster finalizer](../src/controller/presentation/visual_runtime.cpp) uses the same
span with ≤8 submissions. Direct sampling needs no browser image copy.
In copy mode, native writes bounded to an unchanged active extent can retain
a padding generation. Firefox copies only that extent when the destination
layer already carries matching padding from the same physical source and
generation. Missing proof, a changed source or new extent requires a full
arena copy. This check is independent of native damage rectangles.

[Firefox](../third_party/firefox/gfx/wgpu_bindings/src/server.rs) reuses a
matching command recording. Re-recording waits for the prior accepted
release to complete. If the active recording cannot be used, an immutable
full-capacity command remains available. Device loss propagates as failure.
Source-read and draw completion stay independent. Public raw
`ImageProductBuffer::CopyFrom` still makes complete receiver-owned products.
Sources: [image_buffer.cpp](../src/frameworks/gpu/image/image_buffer.cpp),
[image_workspace.cpp](../src/frameworks/gpu/image/image_workspace.cpp).

The [standalone diagnostic](validation.md#standalone-cudavulkan-diagnostic)
covers allocation/descriptors/timelines/pixels/exporter exit without browser;
packaged Wayland acceptance remains separate.

## Upscale input preparation

[UpscaleSystem](../src/controller/subsystems/upscale/upscale_system.cpp) copies
clean/semantic source planes into receiver-owned storage before releasing borrows.
All methods use `restored_upscale_input_extent`:

| Native facts | Prepared geometry |
| --- | --- |
| Explicit Stretch, known source dimensions, no partial crop | Keep matching aspect; otherwise expand one axis using ceiling division, shrinking neither |
| Letterbox, including rounded content filling canvas | Keep canvas/content/padding |
| Missing provenance/source size, or separate partial content | Keep native geometry |

Methods scale prepared extent **4×**. A 432×432 Stretch frame from 16:9 prepares
768×432 then outputs 3072×1728, without allocating source resolution. Complete
extent/content/device bounds admit before work.

`UpscaleAlgorithm` reuses prepared clean storage on its context; changed extent
uses GPU bilinear, unchanged uses copied input. Identity includes clean content,
source extent/provenance/prepared extent. Methods share preparation; semantic-only
changes preserve clean work. Semantics use nearest sampling; continuous document
geometry maps native-to-actual output. Cancellation/completion retain all custody.

[UpscaleImageMetadata](../src/controller/subsystems/upscale/upscale_system.h)
pairs `input` native provenance, `prepared_extent`/`prepared_content`, and `frame`
completed 4× geometry retaining original source extent. Generated Rust
[decoding](../src/frontend/iced/src/presentation_surface/metadata.rs) validates
pairing/prepared/scaled bounds; [Original display/import](gui-interaction.md#original-view-and-annotation-import)
uses paired geometry independently of processing.

## Upscale warm execution

Controller admits one proactive warm per method with explicit
`ImageUpscalerPurpose::Warm`; it computes a complete image. Only
[ONNX](../src/backend/imaging/upscale/image_upscaler_onnx.cpp) adds executions to
reach three-inference graph readiness after tiling, reusing the last valid fixed
tile binding without preparation/stitch. Ordinary/graph-disabled work has no tail.
Basic/ONNX/TensorRT retain arithmetic/storage/cancellation rules. TensorRT records
final completion/consumer wait per touched lane, even preparation-only cancellation;
stream order protects repeated fixed-buffer use.

## Model backend precision

Native RF-DETR disables cuBLAS/cuDNN TF32. Native-weight runs use the explicitly
selected compute precision. CUDA admission requires compute capability 7 or
later for FP16 and 8 or later for BF16. Default SDPA remains accelerated.
[Precision admission](../src/backend/models/rfdetr/contract/precision.h) · [Execution precision](rfdetr-training.md#execution-precision) · [Selective compilation](rfdetr-training.md#native-selective-compilation)

TensorRT 11 derives precision from the graph. RF-DETR compiles the verified
graph with TF32 disabled, detailed engine profiling verbosity and TensorRT's
default workspace limit. A requested timing cache reuses compatible builder
measurements under a file lock. The resulting bindings are checked against the
prepared model before publication. The generic runtime defaults to permitting
FP16 and TF32. ONNX CUDA enables graph optimization and passes its TF32
permission to the provider as `use_tf32`. [RF-DETR builder](../src/backend/models/rfdetr/export/engine_build.cpp) · [Runtime defaults](../src/backend/ml/runtime/backend_factory.h) · [TensorRT controls](../src/backend/ml/runtime/tensorrt_runtime.cpp) · [ONNX runtime](../src/backend/ml/runtime/backend_onnx.cpp)

See [deployment precision](rfdetr-workflows.md#deployment-precision) for graph
types, [deployment conformance](validation.md#deployment-conformance) for actual
engine arithmetic, and [inference profiles](validation.md#rf-detr-inference-profiles)
for latency and held-out accuracy.

## ONNX capture and verification storage

Packaged ONNX CUDA captures on calling thread/stream, allowing independent workers
to allocate concurrently. Failed capture-end installation cleans unpublished raw/
executable graphs while retaining original cause. Replay remains enabled with
independent domain ownership. [Build inputs](build.md#toolchain-and-image-inputs)
own the pinned patch/fingerprint.

Inference and RF-DETR calibration share the [ONNX CUDA session owner](../src/backend/ml/runtime/onnx_cuda_session.cpp).
It retains the session's actual `CudaPinned` allocator. Close clears bindings and output values,
destroys the session, then settles its canonical CUDA stream before releasing
that allocator on the ordinary owner thread. Session destruction can enqueue
deferred CPU frees; their callbacks must finish before final pinned-host release.
Partial admission uses the same close path. If retaining the allocator initially
failed, close retries that acquisition before releasing the session. A borrowed
command stream stays owned by its caller. Failed release preserves the
resources needed for retry or terminal custody. Native trace logging observes
this sequence when enabled. [Release diagnostics](logging.md#onnx-session-release)

ShiftLUT storage persists across replay/fallback. Ordinary operators allocate no
counter state; verification can supply a scoped counter outliving the operator.
[shiftlut_onnx_ops.h](../src/backend/imaging/upscale/detail/shiftlut_onnx_ops.h)
declares these internals. Upscale tests own real-provider capture/replay,
counter-isolation, and independent raster-oracle cases. Capture/counter cases need
no external oracle and prove no full-oracle coverage. See [tooling](commands.md#shiftlut-model-tooling)
and [ShiftLUT reference images](validation.md#shiftlut-reference-images).

## Model artifact inspection

Use `./mmltk rfdetr info --onnx model.onnx --log-level info` for admitted ONNX
bindings, class width and the deployment record. For an existing serialized
engine, use `./mmltk rfdetr info --tensorrt model.engine --gpu 0`. Missing
deployment provenance is reported as unknown. [ONNX inspection](../src/entrypoints/tools/onnx_model_info_main.cpp) · [Native CLI](commands.md#native-cli)

The reusable [C++ model inspector](../tools/diagnostics/model_inspect.cpp) reads
ONNX graphs and native LibTorch archives without running model forwards or a
Python checkpoint loader. It can run while the GUI remains open:

```bash
./mmltk --diagnose-gpu-program --torch --onnx \
  --input ./model.onnx --input ./weights.pt \
  tools/diagnostics/model_inspect.cpp \
  /diagnostic/input/0 /diagnostic/input/1 \
  --match class_embed --match bbox_embed --match segmentation_head --channels \
  > build/validation/model-inspection.json
```

Inputs are mounted read-only in the supplied order. The existing development
image compiles the inspector and the validation image runs it. `--match` selects
initializer, tensor-attribute and archive details; repeated fragments are alternatives.
`--channels` adds per-axis absolute maxima without assuming which axis represents
an output channel. `--nodes` includes the complete top-level operator inventory.
The default report includes graph I/O, embedded metadata, recursive operator and
quantization counts, stored tensor types, selected tensor statistics and bounded
output-producer paths. External ONNX tensor payloads are reported but not loaded.
Python pickle checkpoints are unsupported; use an admitted native checkpoint.

To identify the actual model, use the admitted path and digest from the run.
Other workflows and acceptance fixtures can populate the same cache. The
inspector describes stored tensors and graph declarations. For TensorRT compute
types, consult the detailed engine inspector from [deployment conformance](validation.md#deployment-conformance).
Measure the saved engine's latency and task AP with the [inference profile runner](validation.md#rf-detr-inference-profiles).

## Read-only capability inspection

```bash
./mmltk --diagnose-io ./compiled/train.bin > io-capabilities.json
```

[I/O diagnostic](../tools/diagnostics/diagnose_dataset_io.cpp) uses existing
`MMLTK_BUILD_IMAGE` (default `mmltk-build:latest`) and read-only dataset mount,
without build/pull/payload read/benchmark. JSON covers CPU/GPU/driver/kernel/NUMA,
UUID/VRAM, DRM-to-PCI nodes, filesystems/block/PCIe paths, memlock, cuFile/GDRCopy,
`O_DIRECT` open, and `STATX_DIOALIGN`.

`cpu_topology` includes eligible CPU/package/core, SMT, available core-type/capacity,
frequency/governor/energy policy, and hybrid `cpu_core`/`cpu_atom` membership.
Missing fields mean unavailable, not homogeneous hardware. `filesystem_capacity`
is an instantaneous `statvfs` total/free/available/fragment sample, separate from
[compiler transactions](compile-execution.md#file-preparation-and-settlement).
Unrelated writers may immediately consume space.

Unavailable tools/metadata are explicit; Docker/image/GPU startup failures reach
stderr before JSON. Successful open/library discovery proves no direct storage
DMA, functional binding/pinning, or mapping capacity. Per-GPU DMA-BUF export and
CPU-mmap capabilities are separate.

For a bounded inventory without a dataset:

```bash
./mmltk --diagnose-gpu-environment runtime
./mmltk --diagnose-gpu-environment wayland-validation
./mmltk --diagnose-gpu-environment development
```

Default `runtime` requires its existing wrapper image/running daemon; no build,
pull, or network. Report contains image/kernel/GPU/driver/library/version/Vulkan
ICD/virtualization facts. Isolated library queries create neither CUDA context nor
Vulkan instance. Files/query loader resolution do not prove application-loaded
libraries; [runtime provenance](logging.md#vulkan-diagnostics-and-descriptor-provenance)
does. [Source](../tools/diagnostics/diagnose_gpu_environment.cpp) uses the
[tools closure](build.md#native-tools-and-checkout-bootstrap) mounted read-only;
only query children dynamically load libraries, not ordinary host-driver startup.

## Functional GDR checks

Choose available backend/device for functional, untimed checks:

```bash
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests -- '[gdr]~[hardware]'
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests \
  --env GDRCOPY_USE_DMABUF_MMAP=0 --env MMLTK_GDR_TEST_BACKEND=gdrdrv \
  --env MMLTK_GDR_TEST_DEVICE=0 -- '[gdr][hardware]'
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests \
  --env GDRCOPY_USE_DMABUF_MMAP=1 --env MMLTK_GDR_TEST_BACKEND=dmabuf \
  --env MMLTK_GDR_TEST_DEVICE=0 -- '[gdr][hardware]'
```

Unavailable capability explicitly skips, never implies successful transfer.
Common/GPU functional suites prove policy/allocation behavior that inspection
alone cannot establish.
