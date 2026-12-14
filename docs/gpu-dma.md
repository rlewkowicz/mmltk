# Disk and capture DMA

[Wiki index](README.md) · [Current dataset format](datasets.md) · [Current camera transports](gpu-execution.md#live-camera-input)

**Direct file-to-GPU and capture-card-to-GPU DMA are planned.** The
application reads format-12 datasets using existing loaders and defaults
to V4L2 for cameras. The optional usbfs routes receive requests in host
memory before uploading pixels or writing through GDRCopy. Physical
qualification of isolated capture and those routes requires successful
[host admission](commands.md#supervised-camera-capture). Desktop PipeWire
DMA-BUF ingress has its own [GPU transfer path](gpu-execution.md#live-screen-input).

## What is established

| Path | Verified scope | Still required in the application |
| --- | --- | --- |
| NVMe → GPU | Two read-only 4 KiB transfers from each of four controllers, with payload and guard checks | Regular-file `.bin` reads, sustained loading, tensor leases and all consumers |
| Elgato → GPU | 32 × 16 KiB raw USB transfers into VRAM, with guards and plausible UVC headers | Complete frames, continuous capture, GPU conversion and Live integration |
| GPU → GPU | Write-only native collectives and CUDA adapter; two GPUs in one process | Independent-rank training qualification and failure handling |
| Recovery | Desktop, direct-root conversation resume, persistent local logs and stock boot selection | Qualification of each new installed kernel/module package |

The checked platform is an ASUS ROG STRIX Z690-A GAMING WIFI D4 with an
i9-12900K, RTX 3090 Ti, RTX 4070 SUPER, Elgato 4K X and four Samsung 980 PROs.
Evidence uses Fedora kernel 7.3.6 and NVIDIA 620.73.04. These are evidence
identities, not a promise that arbitrary versions are interchangeable.

The local `build/validation/gpu-dma-integration/source-manifest.json` records
hashes for source copies, patches, the native communication source archive
and evidence. This ignored bundle is separate from the product's
[NVIDIA payload manifest](../docker/nvidia-payload.json).

## Storage and tensor layout

The existing compiled format is documented in [Datasets](datasets.md). Its
pixels are planar float32. A DMA read can expose them as a typed GPU view when
the consumer accepts their shape and strides. Shuffling or requiring contiguous
batches can need a GPU gather. RGB/BGR channel interpretation can use a view
descriptor when the reader supports it. Materialized reordering, normalization,
resampling and dtype changes need computation. Safe in-place
conversion is preferred where possible; otherwise reusable GPU output keeps
the payload on the device.

The proposed aligned tensor format, provisionally version 13, preserves
uncompressed planar float32 pixels and adds GPU-ready numeric target slabs.
A versioned header, section directory and checked sample index preserve the task data and
allow direct seeks for Explore, individual samples and batches. Metadata is
redesigned for reads; it need not mirror legacy fields or storage bookkeeping.
Uniform tensor slabs use fixed-stride addressing; variable extents use compact
offset/length entries. No database traversal or per-image header decoding is
needed for the hot path.
Offsets are object-relative, so the same layout can live in a regular file or
an explicitly dedicated raw partition region. Alignment padding is separate
from useful tensor bytes. The normative byte format will be implemented and
documented before it is advertised as available.

Compilation will expose split count, per-drive destinations and a byte budget.
The default is four shards balanced by tensor bytes, with one object manifest
preserving train/validation/test membership. Migration verifies the new output
and durable publication before changing references; originals and format-12
reading remain available. GPU integrity checks return compact results without
downloading the tensor payload.

The implementation will qualify a real ext4 or XFS data filesystem first.
The four NVMe drives retain the live Btrfs pool in separate existing partitions.
Check the profile's UUIDs and actual mounted free space before use. `/boot`, an
overlay path or an ext4 loop image on Btrfs is not that target. A new directory
or disabling compression does not add the missing filesystem DMA integration.

The [storage profile](../platform/gpu-dma/storage-layout.json) records four
provisioned ext4 data partitions totaling **1.980 TB decimal before filesystem
overhead**, preserving 470.03125-GiB Btrfs members. Available space at
provisioning was **approximately 1.975 TB decimal**. The profile's
1.975-TB object ceiling includes tensor data, indexes, labels and alignment;
actual compilation must also satisfy per-volume free-space/headroom checks.
The compiler will distribute raw tensor shards across verified target mounts
and publish one object manifest; budgets and shard counts remain configurable.
Resizing is a separate host operation and will never run during compilation.
Missing mounts must fail instead of filling the root filesystem.

Literal raw-region access is a separate planned backend. Its host admission
must establish exclusive ownership of a dedicated target before the compiler
can write bounded object extents. Selecting DMA or a split count never converts
the existing ext4 volumes or grants access to a whole system disk. The new
format supports raw storage; current raw-volume admission remains disabled.

Capacity admission includes temporary output, tensor padding, indexes and
integrity data on each target. A smaller object must fit both the total and
each individual shard's available capacity. Rebuilding requires space for the
old and replacement output until publication. The compiler must
refuse an unsafe replacement without deleting the existing object or source
`dataset`.

## Planned heterogeneous training

The requested execution profile is four DDP worker processes, two per GPU,
with per-GPU memory and compute admission. The existing two-rank topology with
two local training/input lanes per GPU remains a comparison and supported mode;
four independent jobs are a separate option. Current application placement
rejects duplicate physical GPU ranks, and the tested custom transport accepts
only two distinct GPUs in one process. Both boundaries need implementation and
qualification before four-worker DDP can be enabled.

The pinned native NCCL source includes experimental multiple-rank-per-GPU
support. Its current documentation requires separate processes, sufficient
GPU resources and a compatible collective configuration. This is a candidate
for implementation, not a switch already proven safe with the custom transport
or pinned LibTorch. The queued plan also permits local GPU aggregation with
one inter-GPU representative when needed, retaining exact four-worker gradient
and optimizer semantics. [NCCL constraints](https://docs.nvidia.com/deeplearning/nccl/user-guide/docs/env.html#nccl-multi-rank-gpu-enable)

Unequal local batches can preserve the single-device objective. For a
sample-mean loss, let `g0..g3` be the four local mean gradients:

```text
local batches = [10, 10, 5, 5]          global microbatch = 30
global gradient = (10*g0 + 10*g1 + 5*g2 + 5*g3) / 30
```

The two larger workers each contribute one third; the smaller workers each
contribute one sixth. Averaging four local means equally would be wrong.
The actual RF-DETR losses also use object/valid-element denominators, so the
implementation must preserve each loss term's global numerator/denominator,
not apply image-count weights indiscriminately. The current custom reducer
already uses SUM with globally resolved target counts. Standard DDP's
rank-average compensation must not be applied a second time.

The review includes [Ultralytics' trainer](https://docs.ultralytics.com/reference/engine/trainer/),
which splits its global batch evenly and compensates rank averaging through
loss scaling. Its nominal-batch accumulation, decay and loss denominators are
different; copying its multiplier does not establish RF-DETR equivalence.
References were checked December 14, 2026 against the local July 31, 2026
Ultralytics checkout and the app's pinned Torch 2.14.0a0 payload.

Keep the same global samples, accumulation windows and optimizer updates.
Globally agree AMP overflow/skip decisions, unscale and clip the reduced
gradient, and advance moments, decay, EMA and schedules once per successful
update. Repartitioning must not change learning rate or duplicate samples.
Gradient accumulation preserves its original logical normalization windows;
it does not turn several BatchNorm forwards into one larger forward.

**SyncBatchNorm will default on for applicable trainable BatchNorm layers,
with global scope every forward and matching backward.** Merge per-channel
counts and stable statistics, rather than averaging worker means/variances.
The current RF-DETR graph uses LayerNorm, so it needs no BatchNorm collective;
the plan preserves that architecture and qualifies a separate BN fixture.
Existing running-statistics rejection must be replaced by explicit ownership
before such a model can use parallel lanes. The release documentation guides
review; the pinned native implementation still needs verification.
[PyTorch 2.14 SyncBatchNorm](https://docs.pytorch.org/docs/2.14/generated/torch.nn.SyncBatchNorm.html)

Alternating per-card statistics in even epochs and global statistics in odd
epochs is a proposed experiment. Gradients still synchronize globally every optimizer update.
Changing normalization groups changes training behavior, so this mode needs
its own quality result, explicit running-statistics ownership, epoch-aware
resume and evaluation/export calibration. It cannot substitute for the
default global-statistics parity check.

The proposed P2P route aggregates each card's workers locally, exchanges one
combined result between GPUs, then publishes locally. Reuse registered
gradient/statistics buffers and the qualified write-only transport. Report
GPU-store versus DMA/copy-engine publication honestly. This reduces transport
work; it does not pool VRAM, fix incorrect weighting, or eliminate BatchNorm's
dependency on current statistics. Same-GPU and independent-process paths
still require qualification.

Automatic balancing minimizes the slowest worker's measured completion time
at a fixed global batch, within each card's combined memory limit. Account for
both model/optimizer replicas, activations, communication, DMA scratch and
desktop reserve. Measure both workers together: twice the RAM does not mean
twice the compute rate. Retain manual counts/caps, persistent high-water
storage and the two-process topology as a comparison. Count changes occur at
agreed drained boundaries and are saved for resume.

Acceptance requires single-device numerical and optimizer-state parity, then
at least three matched-seed quality runs. The provisional quality margin is
at most **0.2 absolute AP points on a 0–100 scale**, with per-task/per-class
results and paired uncertainty; inconclusive results remain unqualified.
Measure end-to-end speedup over the faster single GPU at equal work/quality
and efficiency against the sum of the two measured solo capacities. Neither
twofold speedup nor a benefit from four processes is assumed. These are planned
requirements, not completed application results.

## Performance and hardware limits

The proposed pool has **ten persistent source slots per physical GPU** for
acquisition, preload and caching across workflows and workers. Each slot is
capped at 11,059,200 bytes (2560 × 1440 RGB8 or BGR8), totaling 110,592,000
bytes per GPU. Pitch, padding, headers and any co-resident data count toward
that limit. These are future allocation requirements. Existing loaders and
Live use their own storage.

Each input range would land once on its consuming device. Readers would
share checked generation, offset, shape and stride facts until the last
physical read. A larger batch could use multiple ranges or ordered waves.
For example, 432 × 432 planar RGB float32 occupies 2,239,488 bytes before
alignment, or 2,240,512 bytes at 4 KiB alignment. At most four such padded
samples fit per slot before other reservations. Fifteen require at least
four slots. Model execution storage, GPU conversions and copies still need
separate accounting.

Current graphics interop accepts RGBA8, while compiled tensors are planar
float32. Sharing the physical DMA destination with Firefox requires a
qualified image view or direct typed-buffer sampling. Handle
types, GPU identity and synchronization must match the actual exporter/importer;
an opaque FD cannot simply be treated as a DMA-BUF. See the version-matched
[CUDA 13.4 interop guide](https://docs.nvidia.com/cuda/archive/13.4.3/cuda-programming-guide/04-special-topics/graphics-interop.html)
and [Khronos external-memory guide](https://docs.vulkan.org/guide/latest/extensions/external.html),
reviewed December 14, 2026. Mandatory compositor presentation surfaces and
model workspace remain accounted separately; sharing the input payload does
not prove a single allocation for the entire desktop or neural network.

## Planned source views and edits

The proposed capture path negotiates geometry, format and rate with an
explicit override. Payloads must fit the slot limits. A source generation
stays leased while readers use it. Explore keeps its own gallery and detail
sizing, progressive atlas, thumbnail cache and final display allocation.
It releases borrowed inputs after their last gather or rendering read.

| Operation | Intended storage and work |
| --- | --- |
| Crop | Offset, extent and source pitch over the same backing; retain source-coordinate mapping. |
| RGB/BGR interpretation | Channel offsets/order in the view; specialize the reader or use a supported sampled-image swizzle. No separate reorder image. |
| Detection | Borrow the source/crop; reuse result tensors and map coordinates back to the source. No copied image per detection. |
| Model preparation | Fuse required resize, normalization and dtype/layout conversion into the existing persistent model input. A view cannot turn RGB bytes into floating-point values. |
| Destructive edit backup | Bounded preimage patches/tiles; semantic edits usually need only the existing history journal. |
| Drawing | Merge bounded layers, restore the affected clean pixels, then publish one completed composition after the final write. Explore retains its separate output. |

Edit acceptance is asynchronous and does not promise a backup is ready or
durable. A valid pre-edit snapshot still requires capturing old pixel values
before overwriting them. GPU stream/event ordering or a fused capture-and-edit
kernel supplies that dependency without a CPU wait; later snapshot processing
can continue independently. Pending or failed snapshots cannot be advertised
as ready undo data. Preserve existing undo through semantic history, valid
preimages or reconstructible source. [CUDA asynchronous execution, 13.4.3](https://docs.nvidia.com/cuda/archive/13.4.3/cuda-programming-guide/02-basics/asynchronous-execution.html)

The final write waits for prior physical readers and becomes visible to new
CUDA/Vulkan/Firefox readers only at its completion boundary. That provides one
published image revision; it is not a hardware-atomic whole-image store.
Keep model inputs and clean exports free of rendered overlays. Recomposition
must retain/reconstruct the clean dirty pixels so old overlays do not burn in.
Neighbor-dependent filters may need reusable scratch even when pointwise
drawing can safely write in place. Vulkan channel swizzles also depend on image
usage; storage writes cannot assume sampled-image remapping. [Vulkan image-view rules](https://docs.vulkan.org/refpages/latest/refpages/source/VkImageViewCreateInfo.html)

## Throughput targets

Format 12 stores pixel tensors and packed annotation records. The current
target builder packs numeric fields into reusable tensor storage. Direct-mode
work includes compiling GPU-consumable numeric target slabs, with the same
boxes, classes, sparse masks, keypoints and augmentation math.
Small catalog/control metadata may remain on the CPU; payload copies and
control work must be reported separately.

The [Elgato 4K X](https://help.elgato.com/hc/en-us/articles/23658118721421-Elgato-Game-Capture-4K-X-Technical-Specifications)
negotiates 10 Gb/s, a theoretical ceiling of 1.25 GB/s before
overhead. At 240 fps, uncompressed 2560 × 1440 NV12 requires 1.327104 GB/s
and 1920 × 1080 BGR8 requires 1.492992 GB/s. Both exceed that ceiling.
At this rate one frame period is 4.17 ms. Cycling ten slots would give
41.67 ms between uses at a steady cadence. Actual reuse still depends on
the last reader. Measure distinct frames, analysis rate and end-to-end
display latency independently.

The disk target is approximately **1.5 GB/s of useful tensors per drive**, or
**6 GB/s with four drives concurrently**, measured when DMA completes into
VRAM. This is an acceptance target, not a measured result. Padding, cached host
uploads and sums of isolated peak rates do not satisfy it. A hardware-limited
shortfall remains explicit. Measure training steps per second, each drive
and GPU, concurrent paths, CPU cost, warm allocation/registration counts,
peak memory, drops and latency tails. Keep the same global batch and optimizer
semantics when comparing DDP topologies. An isolated I/O result does not prove
an end-to-end training improvement.

The exact board supports PCIe 5.0 in its primary graphics slot; its four M.2
positions support PCIe 4.0, and the lower long slot is chipset-connected
PCIe 3.0 x4. Firmware settings cannot change those physical connections.
[ASUS board manual, revision V6](https://dlcdnets.asus.com/pub/ASUS/mb/LGA1700/ROG_STRIX_Z690-A_GAMING_WIFI_D4/E19937_ROG_STRIX_Z690-A_GAMING_WIFI_D4_UM_V6_WEB.pdf)
The installed 980 PRO 1-TB drives are rated up to **7 GB/s** sequential read
each. [Samsung datasheet, revision 2.1](https://download.semiconductor.samsung.com/resources/data-sheet/Samsung-NVMe-SSD-980-PRO-Data-Sheet_Rev.2.1_230509_10129505074622.pdf)
Measure negotiated links under load and shared chipset traffic. Advertised
rates and idle link speeds give no guarantee of sustained bandwidth.

The inspected experimental kernel has regular-file registration hooks for
ext4/XFS; it has not been boot-qualified here. The stock kernel and the tiny
raw-NVMe helper do not implement this file path. Real file reads must retain
filesystem ownership of extents and cancellation. Cached FIEMAP offsets plus
raw reads are not a safe substitute.

NVIDIA classifies ext4/XFS as native GDS filesystems and Btrfs as a compatibility
filesystem. Its GPU matrix places cards outside the listed Data Center/Quadro
families in compatibility mode. Thus, installing cuFile on these GeForce cards
does not by itself establish direct DMA. These documents were updated
November 17, 2026 and checked December 13, 2026.
[Filesystem matrix](https://docs.nvidia.com/gpudirect-storage/release-notes/filesystem-classification-matrix.html)
· [GPU support matrix](https://docs.nvidia.com/gpudirect-storage/release-notes/support-matrix.html)

## Install and use

The ordinary application build and inspection commands are available now:

```bash
./tools/bootstrap/bootstrap_mmltk.sh --launch "$PWD" --build-tools
./mmltk --build
./mmltk --diagnose-gpu-environment runtime
./mmltk --diagnose-usb --video --device /dev/video0
./mmltk --logs --help
```

Choose the actual capture device path. Environment inspection reports facts;
it does not qualify physical DMA. See [Build](build.md),
[Commands](commands.md) and [GPU execution](gpu-execution.md) for current
options. [Supervised USB transports](gpu-execution.md#supervised-usb-transports)
use host memory even when the final write targets a GDRCopy mapping.

The queued implementation must provide and verify this installation sequence
through `./mmltk` before publishing DMA command examples:

1. Inspect the selected GPU, storage mount, USB source, IOMMU domains, BAR
   mappings, kernel/module identities and device permissions.
2. Build the pinned kernel/exporter/importers and coherent container payload.
   Install alongside stock with persistent logs and desktop recovery. Keep
   privileged host setup separate from ordinary GUI execution.
3. Verify the completed target mounts, then compile/migrate the new tensor
   format with the chosen split count and destinations. Raw targets need
   separate explicit host admission. Preserve original datasets.
4. Select a one-shot diagnostic boot when needed; check desktop/resume and
   module readbacks. Unsafe completion leaves stock selected and stops DMA.
5. Run strict real-file and full-frame capture acceptance, followed by every
   eligible application consumer. Skipped checks and host payload fallback
   cannot qualify the path.
6. Use automatic DMA preference for ordinary work. Retain explicit strict DMA
   and current transport selections for comparisons and unsupported systems.

The planned loading choices are automatic preference, DMA required, explicit
H2D and explicit GDRCopy. Automatic mode may explain an unavailable DMA path
and choose a legacy route before work starts. Strict mode must refuse it. An
admitted I/O failure must surface as a failure rather than silently retrying
through host memory. Final flag spellings will come from the implemented help.

## Capture and recovery gotchas

- The HDMI source is a separate PC/console and must be on. Negotiate and record
  the actual format, size and rational rate; a plausible packet is not a frame.
- Keep capture and inference on the same selected GPU. GPU packet assembly
  must reject incomplete/corrupt frames and retain every buffer until USB,
  conversion and all consumers finish. Slow inference or display must not
  stop capture progress.
- xHCI is shared with input/audio devices. Do not seize or reset the entire
  controller. Restore the normal video driver only after safe DMA retirement.
- A DMA-BUF handle does not prove device-local memory, physical transfer or
  correct visibility. Validate importer/addressability and GPU contents.
- Peer reads fail on this CPU/chipset path. The tested communication workaround
  uses writes; firmware flags do not turn its one-process result into DDP
  support. Communication settings must be scoped to the qualified job.
- Keep stock boot/recovery available, retain uncertain mappings and never
  force-unload the desktop driver. Local persistent logs may miss the final
  messages of a complete bus/kernel lockup. The watchdog reset itself has not
  been destructively qualified.
- Fast Boot was already disabled and verified. Do not replay that firmware
  transaction. BIOS tooling has a bounded reviewed setting allowlist, not
  arbitrary firmware or IPMI access. Optional GPU-unlock source needs license
  provenance resolved before redistribution.

Implementation acceptance must report actual route, CPU payload bytes, GPU
conversion/gather work, whole tensor/frame parity, throughput, latency tails,
drops and resource retirement. Small platform probes remain useful diagnostics;
the full application paths need their own passing results.
