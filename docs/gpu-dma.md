# Disk and capture DMA

[Wiki index](README.md) · [Current dataset format](datasets.md) · [Current camera transports](gpu-execution.md#live-camera-input)

**System Info** beside **Settings** shows the current package, selected
routes, actual reader and Live facts, GPU identities, storage checks and
training placement. The application has separate file, dedicated raw,
USB and desktop paths. Each requires its own admission. Application
qualification, sustained performance and training quality remain pending.

## What is established

| Path | Verified scope | Still required in the application |
| --- | --- | --- |
| NVMe → GPU | Two read-only 4 KiB transfers from each of four controllers into the 3090 Ti, with payload and guard checks | Regular-file `.bin` reads, sustained loading, tensor leases and all consumers |
| Elgato → GPU | 32 × 16 KiB raw USB transfers into VRAM, with guards and plausible UVC headers | Complete frames, continuous capture, GPU conversion and Live integration |
| GPU → GPU | Five float32 Simple collectives with writes on two GPUs in one process | Independent-rank training qualification and failure handling |
| Recovery | Desktop, direct-root conversation resume, persistent local logs and stock boot selection | Qualification of each new installed kernel/module package |

The checked platform is an ASUS ROG STRIX Z690-A GAMING WIFI D4 with an
i9-12900K, RTX 3090 Ti, RTX 4070 SUPER, Elgato 4K X and four Samsung 980 PROs.
Evidence uses Fedora kernel 7.3.6 and NVIDIA 620.73.04. These are evidence
identities, not a promise that arbitrary versions are interchangeable.

The local `build/validation/gpu-dma-integration/source-manifest.json` records
hashes for source copies, patches, the native communication source archive
and evidence. This ignored bundle is separate from the product's
[NVIDIA payload manifest](../docker/nvidia-payload.json).

## Install and use

Start with read-only inspection. See [Build](build.md) for wrapper bootstrap
and [Commands](commands.md#supervised-camera-capture) for camera custody.

```bash
./mmltk --gpu-dma status
./mmltk --gpu-dma preflight
./mmltk --gpu-dma storage
./mmltk --gpu-dma capture-prerequisite
```

Preflight checks pinned files. Reconcile the running kernel, NVIDIA driver,
GPU UUIDs and device permissions with the proposed package. Check each
filesystem and its available bytes. The capture prerequisite inventories
supported devices. It cannot establish HDMI signal, timing or VRAM access.

1. Prepare the package with `./mmltk --gpu-dma build` and the complete
   application with `./mmltk --build`. Use the current
   [kernel and communication pins](../platform/gpu-dma/sources.lock.json)
   and [container payload](../docker/nvidia-payload.json). The archived
   CUDA 13.4.3 evidence does not select the CUDA 13.5 build. Recheck actual
   driver, exporter, kernel and userspace identities after any replacement.
2. Review the manifest under `build/gpu-dma/<current selection>/manifest.json`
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
   entry. If a trial is needed, `./mmltk --gpu-dma trial` selects it once
   with stock still saved. Reboot requires a separate decision.
4. After a trial, use `./mmltk --gpu-dma verify` for live identity, desktop
   and resume checks. Reopen the application to refresh the projected
   endpoints. `./mmltk --gpu-dma qualify` runs a bounded memory fixture.
   Failure revokes live verification. Passing it grants no capture route.
5. Compile or verify a migration into dedicated outputs. Check strict
   reads and full-frame capture through the relevant application consumers
   before relying on automatic selection. Keep receipts for the exact boot,
   package, runtime, hardware and mode. See [Validation](validation.md).
6. Use `./mmltk --gpu-dma restore` with host authorization to disarm and
   revoke. Confirm the saved stock selection and restoration result. An
   interrupted installation or enrollment requires the same reviewed
   identity and verified stock recovery. Preserve the journal and failed
   restoration evidence. Never force-unload the desktop driver.

The unprivileged application and wrapper share the authenticated local
helper. **Check** also reads mount and publication recovery facts.
**Install**, **Verify** and **Restore** are explicit asynchronous actions.
The host enforces policy, including `org.mmltk.dma.modify` for protected
changes. Track the operation and its final result. The helper binds the
request, nonce, session, package and boot, then waits for acknowledgment
before publishing verification. Denial, cancellation, a failed exchange or
an interrupted publication cannot stand in for committed success. Durable
enrollment and recovery live under `/var/lib/mmltk-dma`. Live boot and
producer results under `/run/mmltk-dma` need fresh proof after reboot.
Opening the panel or reconnecting refreshes facts without replaying actions.
On stock, an installation still requires arming the one-shot trial and a
manual reboot. Check distinguishes an armed trial from one already running
and awaiting Verify. After Restore, a running trial still requires a reboot
to return to stock. The two capture confirmations are independent of boot
verification and of the current Live run.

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

The [storage profile](../platform/gpu-dma/storage-layout.json) records
four dedicated ext4 partitions, 1,980,340,633,600 physical bytes in total,
and a **1,975,000,000,000-byte object ceiling**. Count headers, indexes,
all payloads and padding. Check free space and working margin separately
on each volume. The existing Btrfs members, protected datasets and outputs
stay in place. An overlay, a loop image or a new directory on Btrfs cannot
substitute for a verified physical mount.

Raw authority is false in that profile. Only a separately approved,
exclusive dedicated target can use the administrator operation
`./mmltk --gpu-dma admit-raw-target PARTUUID`. It requires the exact host
allowlist, verified producer, ABI 3 controller, enrollment and media
identity. Only the admitted owner endpoint
`/dev/mmltk-nvme-<PARTUUID>` is eligible. Neither inspection nor ordinary
setup provisions storage.

Use `--source-transfer=Auto|DmaRequired|H2d|GdrCopy` to override compiled
input selection. Auto prefers verified DMA and can return to the migrated
H2D or GDRCopy preference before admission. Strict selection refuses an
unavailable route. An admitted failure terminates that work. Compare the
saved preference, override and active reader's actual route and reason.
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

After host verification, select **Verify next Live run** in System Info
and start the intended real source with a model. Use Auto or the matching
strict route. Wait for actual analyzed presentation, then stop Live cleanly.
This allows automatic acknowledgment after the required consumers and
final physical release settle. **Cancel** cancels verification. A failed
release, stale session, changed device, topology, mode or binary invalidates
proof. A new presentation session needs fresh verification. Recheck the
reported qualification run, active HDMI and verified route separately.

The setup worker waits up to ten minutes for the qualifying run and up to
30 seconds within that deadline for outstanding settlement after Stop.
Expiration refuses verification without changing graphics custody. The
helper marks only the authorized route pending, withdrawing its previous
proof. It rechecks the application, runtime and physical evidence after
automatic acknowledgment of the final delivery. Removing the pending
marker commits that route. Interrupted confirmation is recovered on service
stop or startup. The application checks the exact committed nonce and
receipt before displaying success. Withdrawal or replacement invalidates
the displayed confirmation when System Info refreshes.

Strict comparison selections are `--capture-usb=UsbVramDma` and
`--capture-desktop=DesktopVramDma`. Test qualification cannot authenticate
the application. Ordinary USB launch uses supervised ownership and skips
optional power and clock tuning. A clean, restored refusal before any GUI
child starts permits ordinary fallback. A launched child keeps its own
outcome. See [Camera transports](gpu-execution.md#live-camera-input) for
V4L2 and host USB comparisons and [screen input](gpu-execution.md#live-screen-input)
for PipeWire. Desktop verification uses the negotiated non-neutral frame.
An initial neutral surface alone provides no proof.

## Throughput targets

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
