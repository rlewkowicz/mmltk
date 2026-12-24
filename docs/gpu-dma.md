# Disk and capture DMA

[Wiki index](README.md) · [Current dataset format](datasets.md) · [Current camera transports](gpu-execution.md#live-camera-input)

**System Info** beside **Settings** shows GPU identities, active readers,
Live capture, storage checks and training placement. The application
selects file, dedicated raw, USB and desktop paths independently.

## Startup selection

The [native parent](../src/frameworks/gpu/memory/device_dma_session.cpp)
checks each visible GPU by UUID and PCI address. The
[exporter probe](../src/frameworks/gpu/memory/dma_capability.cpp) checks
the running driver, peer memory support, addressable capacity and runtime
identity. The [source pool](../src/frameworks/gpu/memory/device_dma_pool.cpp)
then attempts the actual allocation and import. Auto needs no saved boot
or capture receipt.

When export is unavailable, the parent can use ordinary CUDA device
storage before sharing any allocation or accepting work. A failed export
attempt must first release its resources safely. Children import the
parent's chosen backing. A failed child import, later revocation or
uncertain retirement cannot switch it. **DMA buffer available** describes
the pool. Check **Compiled inputs** or **Live capture** for actual usage.

## What a successful check establishes

| Evidence | Scope | Additional proof needed |
| --- | --- | --- |
| System Info → Check | Current devices, storage and running kernel | Each selected application route and hardware mode |
| Bounded NVMe transfer | Checked bytes, GPU visibility and guards for the tested extent | File or raw layout, complete tensor read, leases and sustained throughput |
| USB transfer or camera discovery | Packet path or device visibility | Complete valid frames, actual analysis and presentation, clean release |
| Desktop capture | Negotiated stream and observed publication | Matching non-neutral source, analyzed display and verified return of all reads |
| GPU collective | Communication on the tested devices and process topology | Independent ranks, training behavior, completion and failure handling |

Check the active session in
[System Info](gui-interaction.md#system-info) and follow
[camera and desktop admission](#camera-and-desktop-admission).
The [measurement example](#interpreting-live-measurements) separates observed
throughput from eligibility. The [container payload](../docker/nvidia-payload.json)
and [host source pins](../platform/gpu-dma/sources.lock.json) have separate owners.

## Install and use

Start with read-only inspection. See [Build](build.md) for wrapper bootstrap
and [Commands](commands.md#supervised-camera-capture) for camera custody.

```bash
./mmltk --gpu-dma status
./mmltk --gpu-dma preflight
./mmltk --gpu-dma storage
./mmltk --gpu-dma capture-prerequisite
```

Preflight requires a GPU bound to the NVIDIA driver. On Ubuntu it checks
the pinned stock kernel configuration under `/boot` and the loaded driver
version against the [source pins](../platform/gpu-dma/sources.lock.json).
Fedora has its own stock kernel inputs. Check each configured filesystem
and its available bytes. The [capture prerequisite](../tools/runtime/capture_host_policy.cpp)
identifies a single supported card, its link and video node, and queries
HDMI status where supported. It starts no stream and establishes no VRAM access.

1. Prepare the package with `./mmltk --gpu-dma build` and the complete
   application with `./mmltk --build`. Use the current
   [kernel and communication pins](../platform/gpu-dma/sources.lock.json)
   and [container payload](../docker/nvidia-payload.json). Recheck actual
   driver, exporter, kernel and userspace identities after any replacement.
2. Read the selection from `build/gpu-dma/current`. Review
   `build/gpu-dma/<selection>/manifest.json`
   and the release's `bin/mmltk-browser-host` independently. The default
   stage is `build/release`. Under explicit administrator authority use
   `./mmltk --gpu-dma enroll MANIFEST_SHA256 [BROWSER_HOST_SHA256]` with
   the reviewed SHA-256 values. Include the second digest for production
   capture. An enrolled package alone cannot authenticate a live process.
3. Run `./mmltk --gpu-dma check` before install. Establish the exact saved
   stock boot, working desktop, persistent recovery logs and resume path.
   Experimental or unlock boot markers prevent stock admission. Resolve
   the reported blocker first. An optional Fedora policy must match
   exactly. When authorized, `./mmltk --gpu-dma install` stages a separate
   entry. `./mmltk --gpu-dma activate` selects the DMA entry as the persistent
   default with stock still available in GRUB. Reboot requires a separate decision.
4. Check the running kernel with `uname -r` and the current boot options
   with `cat /proc/cmdline`. The custom configuration uses `mitigations=off`.
   Ubuntu's normal kernel keeps its own options. Leave the stock entry
   available for manual recovery. The running kernel only changes at boot.
5. Reopen the application after changing drivers. Check actual devices and
   active transfers. `./mmltk --gpu-dma verify` and `./mmltk --gpu-dma qualify`
   both run the `[dma_slots][dma_memory]` GPU tests. Check for
   [skipped hardware cases](validation.md#device-and-storage-selection).
   The recovery service records interrupted operations. Neither tests
   nor service failures select a different kernel. Older installed
   helpers may still change the boot default on failure. Rebuilding the
   application leaves those installed helpers untouched.
6. Use `./mmltk --gpu-dma restore` with host authorization to select stock and
   revoke. Confirm the saved stock selection and restoration result. An
   interrupted installation or enrollment requires the same reviewed
   identity and verified stock recovery. Preserve the journal and failed
   restoration evidence. Never force-unload the desktop driver.

On Fedora, `./mmltk kernel --upgrade` resolves stable updates and prepares the
matching kernel and persistent boot. When the required stock request is already
frozen, `./mmltk kernel --activate` installs the built DMA package and selects
its verified entry without resolving new updates. `./mmltk kernel --status`
reports prepared boot integrity, `--restore` selects recovery, and `--reboot`
requires a verified prepared boot.

System Info reads device and storage state locally. Only **Install** and
**Restore stock** request host changes. The helper authenticates the caller
and checks ownership of the selected files and GRUB entry. Selecting another
kernel does not replace the running kernel. Do not force-unload a desktop GPU
driver. A host running an older helper needs a separately reviewed update
to pick up the read-only recovery service.

### Firmware checks

Keep a bootable distribution entry and record existing settings. Use the
board manual to identify the CPU-connected graphics slot, lane sharing and
firmware controls. Check negotiated PCIe width and speed under load, since
idle links can run at a lower speed. Confirm Above 4G Decoding and Re-Size BAR
using the PCI resource sizes. Firmware controls can be read-only from
Linux even for root. A firmware update or a change to variable protection is
not required for building MMLTK. Leave working clock and voltage settings
alone. Document reduced DMA isolation and disabled CPU mitigations for any
performance configuration. The OS checks are the running kernel command
line, active IOMMU domains, cpuidle states and actual transfer results.

## Storage and tensor layout

[Datasets](datasets.md) covers legacy inputs and Tensor13. Use
`./mmltk compile` for source data or `./mmltk migrate` for existing data.
Select the input with `--source-dir` and a dedicated publication directory
with `--output-dir`. For file storage use `--format Tensor13 --backend File`,
`--shards N`, one `--shard-destination` per shard and `--byte-budget` in
bytes. Use absolute host directories or their `/host` equivalents. Check
the resulting shard membership, payload identity and durable publication.
Preserve the original and any pending or previous generation until recovery
has been reviewed. System Info reports recovery state without reclaiming it.

The root-owned `/etc/mmltk-dma/storage-layout.json` uses
[schema 2](../src/common/system/dma_storage.cpp). Set `default_shards`
equal to the number of entries in `devices` (one to four). Each entry
needs a separate physical NVMe controller, its exact `serial`, a unique
ext4 `filesystem_uuid` and an absolute, canonical, writable host
`compile_directory`. Use a private directory owned by the test account,
mode 0700. Set a positive integer `test_budget_bytes` such as 4294967296
for 4 GiB. Each volume needs that much space plus the
[working margin](../src/common/system/dma_storage.h).
Run `./mmltk --gpu-dma storage` to compare the profile against
the mounted filesystems before choosing shard destinations. Count headers,
indexes, all payloads and padding against the object budget. Check free space
and working margin separately on each volume. Preserve existing datasets
and outputs. An overlay or a loop image cannot substitute for a verified
physical mount.

File storage grants no raw access. Only a separately approved,
exclusive dedicated target can use the administrator operation
`./mmltk --gpu-dma admit-raw-target PARTUUID`. It requires the exact host
allowlist, verified producer, ABI 3 controller, enrollment and media
identity. Only the admitted owner endpoint
`/dev/mmltk-nvme-<PARTUUID>` is eligible. Neither inspection nor ordinary
setup provisions storage. For the separate read/write test grant see
[device and storage selection](validation.md#device-and-storage-selection).

Use `--source-transfer=Auto|DmaRequired|H2d|GdrCopy` to override compiled
input selection. The [Auto reader](../src/backend/data/loading/compiled_source_reader.cpp)
uses the saved H2D or GDRCopy preference for format 12. It can also
fall back to that preference if export is unavailable or setup returns
a recoverable refusal before the first DMA probe read.
Tensor13 file DMA needs successful kernel registration. A failure after
submission ends the operation. `DmaRequired` refuses an unavailable route.
The [file reader](../src/backend/data/loading/file_dma_reader.cpp) refuses
a padded extent containing a file hole before submitting that extent and
settles any outstanding sibling reads. Compare the saved preference,
override and active reader's actual route and reason.
Control metadata, submission and compact integrity results involve the
CPU. Qualified image and numeric target payloads stay on the GPU.

## Source views and edits

Each physical GPU UUID has ten shared 11,059,200-byte source slots, or
110,592,000 usable bytes per GPU. Two GPUs have twenty slots. Workers,
workflows, preloads and cache entries share them. Registration and padding,
model inputs and outputs, result retirement, graphics scratch and final
display allocations have separate costs. Progress through bounded waves
and wait for physical release. A full source pool cannot spill to a second
payload queue. Treat the capacity as a byte limit independent of geometry.

A typed view retains clean generation, device, offset, extent, pitch and
channel order. Crops and compatible channel interpretation can use views.
Materialized conversion, resizing, normalization and gathers need GPU work.
Explore retains progressive sizing and independent display products.
An edit can be accepted before it completes. Keep pending, ready and
failed revisions distinct. Capture preimages before overlapping writes
and retain physical readers through completion. Final composition uses
persistent scratch and publishes completed revisions. Display overlays
stay out of clean model inputs and exports.

## Camera and desktop admission

New Live settings use **Auto** for both sources. Saved explicit choices
persist. Check the current transport, negotiated format, rate and any
refusal reason under **System Info → Live capture**.

- **Camera.** An ordinary GUI launch can request [supervision](commands.md#supervised-camera-capture)
  when the USB producer and a supported card are visible. The wrapper can
  retry without supervision only after a cleanly restored refusal before
  the GUI child starts. At Start, Auto can choose V4L2 if supervision,
  the exporter, USB producer or a suitable uncompressed mode is unavailable.
  A direct stream needs active HDMI. The 4K X can report input timing
  through its USB control interface. [Camera formats](gpu-execution.md#live-camera-input)
- **Monitor.** Auto can select ordinary PipeWire at admission. If the
  first buffer uses shared memory, Live retires the unused direct transfer
  and keeps the same portal session. Strict desktop DMA requires DMA-BUF.
  An ordinary PipeWire stream can also carry DMA-BUF.
  [Screen transfers](gpu-execution.md#live-screen-input)

Explicit `--capture-usb=UsbVramDma` and `--capture-desktop=DesktopVramDma`
require the requested path. An explicit USB start checks the presentation
session once and continues receiving across browser replacement. Auto
direct USB and desktop DMA track the admitting session and exporter.
Loss of an admitted direct route ends capture. Readers retain their
buffers through physical completion.

## Throughput targets

Select the [timing benchmarks](validation.md#timing-benchmarks) explicitly
to measure completed reads, loaded peer paths, USB acquisition or packaged
workloads. Ordinary capture and storage checks establish correctness.

Measure useful GPU-completed bytes once per verified extent. The NVMe goal
is **1.125 GB/s per drive** alone and with four concurrent drives, **4.5 GB/s**
aggregate, with a **1.75 GB/s per drive** stretch goal. Use decimal units.
The latency column divides useful bytes by the baseline rate and serves
only as a reporting reference.

| Packed RGB/BGR equivalent | Stored planar float32 fixture | Useful bytes | Reference ms |
| --- | --- | ---: | ---: |
| 1280 × 720 | 3 × 480 × 480 | 2,764,800 | 2.4576 |
| 1920 × 1080 | 3 × 720 × 720 | 6,220,800 | 5.5296 |
| 2560 × 1440 | 3 × 960 × 960 | 11,059,200 | 9.8304 |

These are transfer-only file reads. Exclude resize, inference, cached
reuse and aliased completions. Report physical chunk and padding bytes,
depth, waits, submission through matching completion and GPU visibility,
whole-extent SHA-256 cost, verification and publication. Include maximum,
p50, p95, p99, exceedances and observation overflow before attributing
any shortfall. Compare actual tensor throughput separately.

The camera target is full 1920 × 1080 at 120 fps, or 746,496,000 bytes/s
for packed three-byte pixels before USB overhead. Calculate other layouts
from negotiated bytes. Track capture, newest-only analysis and confirmed
presentation rates separately. Distinguish replacement before work starts
from missing observation, corruption or capture loss. Check both ten newer
source frames and 83.3333 ms elapsed independently. The first participating
USB timestamp observes request completion. The earlier first-byte arrival
and card buffering are unmeasured. Report userspace reap, assembly, GPU
visibility and terminal tail separately. Display refresh alone cannot
establish transfer failure. Measure the 3090 Ti single-crop 2.8 ms soft
reference at 312 and 384 from visible input through all detections. Report
three-crop completion independently, including timing quality, actual
dispatch and matched provider settlement.

## Interpreting Live measurements

Measure source arrival, completed analysis and **distinct** confirmed images
separately. Use [Live timing](gpu-execution.md#live-timing) and the
[packaged comparison procedure](validation.md#packaged-performance-comparisons).
Match the model, crop count, GPU placement, timing origin, source mode,
tracking, assist load, output size and tracing. Keep all windows and all failed
criteria. Timing from GPU-ready source to confirmed presentation excludes
earlier USB buffering and panel scanout.

Keep the [audit result](validation.md#capture-and-display-qualification)
alongside the raw populations. A five-second 120 fps source window with
599 distinct arrivals misses the 600-frame target even if the rounded rate
reads 120. A matching count with corrupt requests still fails integrity.
A slower detector can analyze fewer frames while capture continues.
Check [replacement before checkout](gpu-execution.md#live-inference-and-retained-results)
and pending analysis replacement separately from capture loss.

Group redraws by source sequence and presentation revision. Count repeated
draws and distinct Wayland confirmations independently. A canvas submission
cannot certify screen presentation. Inspect the per-window medians and tails
for the same GPU, engine, resolution and ordered crops. Only compare dispatch
latencies for [fully matched populations](validation.md#matched-host-and-device-dispatch).
Performance evidence cannot authorize a new session.

## Heterogeneous training

For shared gradients, B is the global microbatch, L the logical lanes,
A accumulation and K = L × A. Independent and periodically averaged models
use K = A per model. Each attempt consumes B × K samples. A four-worker
placement with two workers on each card and batches [10, 10, 5, 5] consumes
30 samples at L = A = 1 and 60 at L = 2, A = 1. Keep complete training
windows, inference tails, empty ranks and the same logical draw schedule.

Use each logical microbatch's global denominators, apply the reference
1/K² factor once and SUM scaled gradients once. Agree overflow globally,
unscale and clip once. A finite-loss overflow advances the attempt,
schedule, scaler and EMA age while skipping the optimizer, decay and
successful-image credit. Fatal nonfinite loss remains fatal.

Trainable BatchNorm uses global forward and backward statistics by
default. Preserve LayerNorm and frozen layers and report zero applicable
layers when appropriate. Merge counts, means and centered sums of squares
with actual element counts. Experimental `alternate-card-global` uses
per-card statistics on zero-based even epochs and global statistics on
odd epochs. Keep separate state banks and checkpoint the absolute epoch.
Recalibrate canonical evaluation after local scope and include the cost.
Optimizer updates remain global.

Four workers use bounded same-card IPC, write-only inter-card publication
and local distribution. Measure GPU stores and transfer engines against
the loaded, encoding-adjusted path limit independently of storage.
Balance at fixed B within combined peak memory and compare end-to-end
speed against the faster solo GPU and both measured solo capacities.
Require numerical and optimizer-state parity before interpreting quality.
The fixed Atto/380 campaign uses 8,192 training and 2,048 held-out images,
20 epochs and three paired seeds. The one-sided 95% paired Student t upper
bound on box AP loss must be at most 0.2 points on the 0–100 scale.
Inconclusive evidence leaves qualification open. Full-dataset and other
task quality remain separate.

## Hardware limits

Check the motherboard manual for PCIe lane sharing between graphics slots,
M.2 sockets and chipset devices. Compare each endpoint's negotiated width
and speed with the upstream port under load. Measure shared chipset traffic
when drives and capture devices run concurrently.

Confirm that the running kernel has the required regular-file registration
hooks for the selected filesystem. A raw NVMe transfer exercises a different
path. Real file reads must retain
filesystem ownership of extents and cancellation. Cached FIEMAP offsets plus
raw reads are not a safe substitute.

NVIDIA classifies ext4/XFS as native GDS filesystems and Btrfs as a compatibility
filesystem. Its GPU matrix places cards outside the listed Data Center/Quadro
families in compatibility mode. Check both matrices for the selected release
and verify the active transfer route independently of cuFile installation.
[Filesystem matrix](https://docs.nvidia.com/gpudirect-storage/release-notes/filesystem-classification-matrix.html)
· [GPU support matrix](https://docs.nvidia.com/gpudirect-storage/release-notes/support-matrix.html)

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
- Qualify peer reads and writes separately for each GPU pair. Repeat the
  measurement with the intended rank placement before enabling distributed
  training. Scope communication settings to the qualified job.
- Keep stock boot/recovery available, retain uncertain mappings and never
  force-unload the desktop driver. Local persistent logs may miss the final
  messages of a complete bus/kernel lockup. The watchdog reset itself has not
  been destructively qualified.
- Check firmware settings on the target board and retain a recovery path.
  GPU-unlock source and notices accompany the locally generated artifacts.
  Check the NVIDIA firmware terms before redistribution.

Implementation acceptance must report actual route, CPU payload bytes, GPU
conversion/gather work, whole tensor/frame parity, throughput, latency tails,
drops and resource retirement. Small platform probes remain useful diagnostics;
the full application paths need their own passing results.
