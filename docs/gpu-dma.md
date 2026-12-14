# Disk and capture DMA

The integration target is regular `.bin` files loaded directly into GPU tensor
storage and capture-card payloads received directly into GPU memory. Every
eligible compiled-data consumer should share these paths. Existing H2D,
GDRCopy, V4L2 and USB transpose modes remain available.

**Application integration is pending.** The platform probes passed, but the
current application build does not yet provide these two direct paths. The
active capture-performance validation finishes first; its action plan then
hands off to the prepared DMA implementation plan. This page records the
installation requirements and intended use without treating prototype results
as application acceptance.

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

Local source copies, patches, the complete native communication source archive
and evidence are hashed in
`build/validation/gpu-dma-integration/source-manifest.json`. That ignored bundle
also contains `next-actionplan.md`; it is local implementation material, not
an installed package or a dependency available in every checkout. The product's
current NVIDIA payload remains authoritative in
[the payload manifest](../docker/nvidia-payload.json).

## Storage and tensor layout

The existing compiled format is documented in [Datasets](datasets.md). Its
pixels are planar float32. A DMA read can expose them as a typed GPU view when
the consumer accepts their shape and strides. Shuffling or requiring contiguous
batches can need a GPU gather. Channel swaps, normalization and dtype changes
need computation; changing a pointer does not perform them. Safe in-place
conversion is preferred where possible; otherwise reusable GPU output keeps
the payload on the device.

A new aligned tensor format is required by the queued plan, provisionally
version 13. It stores uncompressed pixels in the augmentation/input pipeline's
native tensor layout, plus GPU-ready numeric target slabs. A small versioned
header/section directory and checked sample index preserve all current metadata
semantics and allow direct seeks for Explore, individual samples and batches.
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
The four NVMe drives retain the live Btrfs pool in separate existing partitions;
their four ext4 data volumes are now mounted and verified, with **1.975 TB
decimal available** at provisioning. Check the profile's UUIDs before use. `/boot`, an
overlay path or an ext4 loop image on Btrfs is not that target. A new directory
or disabling compression does not add the missing filesystem DMA integration.

The initial [storage profile](../platform/gpu-dma/storage-layout.json) targets
four physical data partitions totaling **1.980 TB decimal before filesystem
overhead**, preserving the user's completed 470.03125-GiB Btrfs members.
The requested **2 TB decimal payload does not fit this layout**; the profile
retains the requested budget separately from measured usable capacity.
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

## Performance and hardware limits

Every implementation phase reviews copies, memory traffic, CPU work, buffer
lifetimes and overlap against the current fast loaders and training lanes.
Use long-lived registered arenas and bounded high-water scratch; warmed
compatible work should not allocate, register or resize buffers repeatedly.
The first phase reviews using **one physical payload buffer** from disk/USB DMA
through CUDA and Vulkan/Firefox sampling. It must prove compatible allocation
handles/layouts, visibility and final-reader retirement. Several frame slots
inside one arena still count as several buffers. A strict single-payload mode
cannot silently allocate another slot. When overlap, held consumers or format
conversion requires more storage, report the exact reason and use the minimum
measured persistent depth. In-place work requires exclusive writable custody
and a measured benefit.

Current graphics interop accepts RGBA8, while compiled tensors are planar
float32. The review must qualify a compatible image view or direct typed-buffer
sampling before sharing the physical DMA destination with Firefox. Handle
types, GPU identity and synchronization must match the actual exporter/importer;
an opaque FD cannot simply be treated as a DMA-BUF. See the version-matched
[CUDA 13.4 interop guide](https://docs.nvidia.com/cuda/archive/13.4.3/cuda-programming-guide/04-special-topics/graphics-interop.html)
and [Khronos external-memory guide](https://docs.vulkan.org/guide/latest/extensions/external.html),
reviewed December 14, 2026. Mandatory compositor presentation surfaces and
model workspace remain accounted separately; sharing the input payload does
not prove a single allocation for the entire desktop or neural network.

Format 12 stores pixel tensors and packed annotation records. The current
target builder packs numeric fields into reusable tensor storage. Direct-mode
work includes compiling GPU-consumable numeric target slabs, with the same
boxes, classes, sparse masks, keypoints and augmentation math.
Small catalog/control metadata may remain on the CPU; payload copies and
control work must be reported separately.

The disk target is approximately **1.5 GB/s of useful tensors per drive**, or
**6 GB/s with four drives concurrently**, measured when DMA completes into
VRAM. This is an acceptance target, not a measured result. Padding, cached host
uploads and sums of isolated peak rates do not satisfy it. A hardware-limited
shortfall remains explicit. Also measure training steps/second and capture
latency. Measure each
drive and GPU, concurrent paths, CPU cost, warm allocation/registration counts,
peak memory, drops and latency tails. Keep the same global batch and optimizer
semantics when comparing DDP topologies. An isolated I/O result does not prove
an end-to-end training improvement.

The exact board supports PCIe 5.0 in its primary graphics slot; its four M.2
positions support PCIe 4.0, and the lower long slot is chipset-connected
PCIe 3.0 x4. Firmware settings cannot change those physical connections.
[ASUS board manual, revision V6](https://dlcdnets.asus.com/pub/ASUS/mb/LGA1700/ROG_STRIX_Z690-A_GAMING_WIFI_D4/E19937_ROG_STRIX_Z690-A_GAMING_WIFI_D4_UM_V6_WEB.pdf)
The installed 980 PRO 1-TB drives are rated up to **7 GB/s** sequential read
each. [Samsung datasheet, revision 2.1](https://download.semiconductor.samsung.com/resources/data-sheet/Samsung-NVMe-SSD-980-PRO-Data-Sheet_Rev.2.1_230509_10129505074622.pdf)
The Elgato 4K X negotiates **10 Gb/s**, or **1.25 GB/s before overhead**.
[Elgato specifications](https://help.elgato.com/hc/en-us/articles/23658118721421-Elgato-Game-Capture-4K-X-Technical-Specifications)
These references were checked against the installed models on December 13,
2026. Measure negotiated links under load and shared chipset traffic; do not
sum device marketing rates or mistake idle link speed for sustained bandwidth.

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
options. Existing GDRCopy is CPU-mapped GPU access, and the existing
`UsbDmaRows`/`UsbDmaChannels` names do not mean USB payloads arrive directly in
VRAM. Their host upload/transpose paths remain supported.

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
