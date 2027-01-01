# Disk and capture DMA

Open [System Info](gui-interaction.md#system-info) beside Settings. Check
**Compiled inputs** and **Live capture** for the active route and reason.
File, dedicated raw, USB and desktop access qualify independently.

## Startup selection

The [parent](../src/frameworks/gpu/memory/device_dma_pool.cpp) selects source
storage per physical GPU before sharing it with workers. Match UUID and PCI
address across tools. If export fails before sharing and all backing retires
safely, the parent can select ordinary CUDA storage. Once readers join, a
failed import or uncertain release must stop admission to that backing.

| Evidence | What still needs verification |
| --- | --- |
| DMA buffer available | The actual reader or capture transport |
| Bounded NVMe transfer | File or raw admission, full tensor reads and sustained rate |
| Camera discovery | Complete valid frames, analysis and clean device release |
| Monitor permission | The selected transfer and return of borrowed images |
| Peer transfer | Both directions under the intended rank placement |

## Install and use

Start with read-only inspection. Keep the distribution kernel bootable
and recovery access available. The optional DMA boot uses `mitigations=off`.
Review CPU mitigation and DMA isolation implications on the target host
before selecting it.

```bash
./mmltk --gpu-dma status
./mmltk --gpu-dma preflight
./mmltk --gpu-dma storage
./mmltk --gpu-dma capture-prerequisite
```

For two GPUs, use `./mmltk --gpu-dma peer-path SOURCE_BDF DESTINATION_BDF`
in each direction. Check the GPU driver, host libraries, PCI topology,
active IOMMU domains, mounted filesystems and free space. Discovery starts
no camera stream.

### Package selection

1. Review the [host prerequisites](../platform/gpu-dma/README.md#host-prerequisites),
   [source pins](../platform/gpu-dma/sources.lock.json) and
   [container payload](../docker/nvidia-payload.json).
2. Run `./mmltk --gpu-dma build`. The separate `./mmltk --build` stages
   the application. Read the selection from `build/gpu-dma/current`.
3. In `build/gpu-dma/<selection>/`, compare `deployment.json` with the
   host and `manifest.json` with the artifacts. Review a fresh manifest
   whenever a [package input](../platform/gpu-dma/package-files.txt) changes.
   A selection mismatch blocks preflight on enrolled hosts.

### Enroll, activate and restore

Follow [the host procedure](../platform/gpu-dma/README.md#explicit-host-actions)
only with administrator authorization. Read the [replacement effects](#replacing-an-enrollment)
first.

1. Enroll the reviewed manifest digest. Production capture also needs the
   separately reviewed digest of the staged `bin/mmltk-browser-host`.
2. Run `./mmltk --gpu-dma check` and repeat `preflight`. Confirm the stock
   recovery entry, working desktop and persistent journal.
3. `./mmltk --gpu-dma install` stages a separate entry. `./mmltk --gpu-dma activate`
   changes the persistent default. Reboot separately.
4. Compare `uname -r` and `mmltk_dma=` in `/proc/cmdline` with the manifest
   release and [boot identity](../platform/gpu-dma/host/check). Restart the
   app and check the running driver and route. `verify` and `qualify`
   exercise the same GPU memory tests. Check [hardware skips](validation.md#device-and-storage-selection).
   These tests cannot establish the selected boot.
5. `./mmltk --gpu-dma restore` revokes live receipts and selects stock.
   Reboot separately to leave a running DMA kernel. For an interruption,
   preserve receipts and follow [recovery](../platform/gpu-dma/README.md#recovery).
   Never force-unload the desktop driver.

### Replacing an enrollment

A new manifest digest changes the saved boot selection. The
[installer](../platform/gpu-dma/host/install) verifies the prior package,
reconciles pending capture requests, restores stock selection, revokes
receipts and archives the prior DMA entry. The running kernel and loaded
modules remain in place.

Keep `/var/lib/mmltk-dma/predecessor.json` and both archives, using the
**previous** manifest digest in each path.

- `/var/lib/mmltk-dma/history/<digest>/` retains receipts, enrollment,
  boot entry and retired service configuration.
- `/usr/local/lib/mmltk-dma-<digest>/` retains the package. A preexisting
  destination blocks the rename.

Resolve fingerprint or boot-file mismatches before repeating check, install
and activation. On Ubuntu, if NVML or CUDA moves ahead of the running driver,
compare `/sys/module/nvidia/version` with the stock module and follow the
[driver pin procedure](../platform/gpu-dma/README.md#ubuntu-2604-amd64).
Rebuild the kernel package and application together.

## Storage and tensor layout

Compile from [Directory](datasets.md#compile-and-inspect) or migrate existing
format-12 splits to a separate destination.

```bash
./mmltk rfdetr compile --source-dir ./dataset --output-dir ./tensors \
  --resolution 432 --format Tensor13 --backend File
./mmltk migrate --source-dir ./compiled --output-dir ./migrated
```

Omit shard placement to use the local file profile. Otherwise supply
`--shards N` and one `--shard-destination` per independent volume. Keep
canonical shard directories separate from sources, cache and publication.
`--byte-budget` covers the [entire object](../src/backend/data/compiled/compiled_format_limits.h)
including metadata, padding and benchmark manifest. Check free space and
working margin on each volume. Preserve originals and pending generations
until the published coordinator, shards and payloads are verified.

### File storage profile

The [storage reader](../src/common/system/dma_storage.cpp) uses root-owned
`/etc/mmltk-dma/storage-layout.json`, schema 2. Set `default_shards` to the
number of devices, one to four, and a positive `test_budget_bytes`.
Each entry needs an independent physical NVMe controller, exact `serial`,
unique ext4 `filesystem_uuid` and canonical writable `compile_directory`.
Use private directories owned by the test account with mode 0700.
Run `./mmltk --gpu-dma storage` to check mounts and capacity.

### Dedicated raw storage

A file grant gives no raw access. Only a separately approved, exclusive
dedicated target is eligible for `./mmltk --gpu-dma admit-raw-target PARTUUID`.
Require the exact host allowlist, verified producer, enrolled media identity
and ABI 3 controller. Use only the admitted `/dev/mmltk-nvme-<PARTUUID>`
endpoint. Never substitute filesystem block offsets for an admitted route.
[Read/write test grants](validation.md#device-and-storage-selection) are separate.

### Select a reader

Use `--source-transfer` and compare the request with the
[active reader](../src/backend/data/loading/compiled_source_reader.cpp).

| Choice | When to use it |
| --- | --- |
| `Auto` | Prefer Tensor13 DMA. Allow a compatible gather route before submission for incompatible layouts or recoverable refusal. |
| `DmaRequired` | Require direct transfer and reject incompatible inputs |
| `H2d` | Gather in host storage and copy to the GPU |
| `GdrCopy` | Write into mapped GPU memory from the CPU |

Distributed training can exclude incompatible shards while probing each
GPU. A rejection on one shard can coexist with direct reads on another.
A failed qualification read on the selected route or a later data error
ends the operation.
File-backed DMA needs kernel registration and valid padded extents.

## Source views and edits

Each physical GPU shares [bounded backing](../src/frameworks/gpu/memory/dma_backing.h)
among workers, capture, preloads and clean cache entries. Full capacity
waits for release. Crops can borrow compatible views. Conversion, gathering,
normalization and display still consume GPU work and storage. Preserve clean
pixels for models and exports. Retain preimages before exclusive edits and
release readers only after physical completion.

## Camera and desktop admission

- **USB** needs [supervision](commands.md#supervised-camera-capture), active
  HDMI and an admitted mode for direct capture. Auto can select V4L2 at
  Start. Explicit `--capture-usb=UsbVramDma` requires direct USB and checks
  presentation at Start. Auto direct USB remains tied to its admitting
  session. Loss of the admitted USB route ends capture.
- **Monitor** Auto tries direct DMA, then a PipeWire GPU copy, then a
  shared-memory upload. A recoverable downgrade must first settle direct
  work and retain monitor permission. Strict `--capture-desktop=DesktopVramDma`
  ends on route loss. Permission loss, device loss and uncertain retirement
  end capture.

Keep capture and inference on one GPU. Never reset the shared xHCI controller.
Restore the video driver only after safe retirement.

## Throughput targets

Use [timing benchmarks](validation.md#timing-benchmarks). Count verified,
GPU-completed useful bytes once per extent, excluding cache hits and aliases.
Target 1.125 GB/s per NVMe drive singly and concurrently, 4.5 GB/s across
four drives. Report padding, queue depth, stalls, verification cost and
tail latency separately. Check shared PCIe and chipset paths under load.

## Interpreting Live measurements

For 1920 × 1080 at 120 fps, three-byte packed RGB requires 746,496,000
bytes/s before USB overhead. Recalculate from negotiated layout. Compare
capture, analysis and confirmed presentation separately using
[Live timing](gpu-execution.md#live-timing). At 120 fps ten frame intervals
span 83.33 ms. Check frame count and elapsed age independently.

## Heterogeneous training

Keep the global sample order and batch size fixed across placements.
Compare [supervision and update semantics](rfdetr-training.md#accumulation-optimizer-and-ema)
before throughput. Check empty ranks, overflow, running statistics and
Resume. Measure each GPU alone and together, including peer transfers,
memory and end-to-end step time.
