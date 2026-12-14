# Read-only NVMe-to-VRAM implementation

The first physical storage test is implemented and built for the installed
**7.3.6-200.fc44.x86_64** kernel. On December 13 at 19:30 UTC, all four drives
passed two physical 4096-byte reads into non-host-visible 3090 VRAM. Every
payload byte matched, guard errors were zero, and independent reference reads
were stable. No disk was detached or written. Evidence is in
`state/storage-nvme-helper-20261213T193036.140926Z/`.

An earlier attempt stopped before DMA because of a relative checksum path.
The builder now records an absolute path and the runner anchors legacy checks
to the repository. This pass qualifies the small raw-read probe only; it does
not establish Btrfs file loading, sustained throughput or GPU-to-disk writes.

## Current-kernel backend

`harness/nvme_vram.c` is a small importer using the installed `nvme`/`nvme-core`
drivers. It attaches the exported GPU DMA-BUF to the selected NVMe PCI device,
maps it for device writes, and places that GPU DMA address in a single READ
command. Linux retains the controller, its queues, command IDs, completion and
error recovery. There is no driver takeover or full kernel/framework build.

The fixed ioctl permits one aligned **4096-byte read**. It requires root's
`CAP_SYS_RAWIO`, a read-only whole-namespace `O_DIRECT` descriptor, a Samsung
980 PRO controller, and the 3090 Ti at `0000:01:00.0`. It rejects partitions,
regular files, writable handles, integrity metadata, host-backed scatterlists,
multiple mapped segments, out-of-range offsets and unverified translated DMA
addresses. The mapped range must lie inside the 3090's BAR1. There is no raw
write, discard, format, reset, arbitrary-command or host-payload-pointer ioctl.

The implementation depends on a reviewed private helper contract: in stock
7.3.6, `nvme_submit_sync_cmd(queue, command, NULL, 0)` creates a passthrough
request without host data; `nvme_setup_cmd()` preserves the supplied command,
and `nvme_prep_rq()` maps data only when the request has physical segments.
Consequently the supplied PRP is retained. This is not a stable external API.
The builder rejects other kernels, pins module/input hashes and checks vermagic.
A kernel update requires reviewing these functions and rebuilding the small
module before another test; it does not require rebuilding CUDA or PyTorch.

Sources: [NVMe core, 7.3.6](https://github.com/gregkh/linux/blob/v7.3.6/drivers/nvme/host/core.c),
[PCI NVMe driver, 7.3.6](https://github.com/gregkh/linux/blob/v7.3.6/drivers/nvme/host/pci.c).
Downloaded source hashes and the reviewed contract are recorded in
`state/storage-source-review.json`.

## Evidence collected by the receiver

`probes/nvme_vram_read.cpp` allocates 2 MiB of strictly non-host-visible,
device-local VRAM on the 3090 and exports it through the patched DRM module.
It uses `VK_EXT_queue_family_foreign` to release ownership before NVMe access
and reacquire it afterward. The USB receiver now uses the same ownership helper.

For each device, it runs two reads into the allocation at offset 65536, with
different GPU-written sentinels. After each completed read, it copies the arena
to a separate host verification buffer and checks every payload byte plus every
guard byte. Independent host `O_DIRECT` reference reads must remain unchanged.
Those reference/readback operations are verification traffic; the submitted
NVMe command has no host payload buffer and does not upload the reference.

A pass requires both rounds, 4096 matching payload bytes per round, zero guard
errors, changed sentinel bytes, successful controller status and a stable source.
The runner also checks kernel errors and stops after the first failed device.
It removes only the helper it loaded. Wrapper cancellation reaches the child
probe; a timeout or failed cleanup prevents subsequent GPU tests.

This establishes only a tiny **raw namespace read into VRAM**, if it passes.
It does not qualify Btrfs file loading, GPU-to-disk writes, throughput, sustained
operation, image decoding, CUDA consumption or application integration. The
host verification traffic also makes these measurements unsuitable as a DMA
throughput benchmark. A controller fault can still stall live filesystem I/O
while Linux recovers; user-space timeout limits cannot repair kernel/device hangs.

## Commands and build inputs

```sh
./scripts/build-storage-harness
./build/storage-candidate/nvme-vram-read --self-test
./build/storage-candidate/nvme-vram-read --abi-check
sudo ./scripts/run-storage-test /dev/nvme0n1 /dev/nvme1n1 /dev/nvme2n1 /dev/nvme3n1 --plan
```

`--plan` queries identity and geometry only. It does not read disk payloads,
access a GPU, load modules or detach anything. Metadata checks passed for all
four current 980 PRO namespaces, with 512-byte logical blocks and namespace ID 1.
The automatic boot runs two 4 KiB reads at disk offset 0 on each of them, subject
to the overall test budget and stop-on-error rules.

After a clean boot with the prepared exporter active, the same runner without
`--plan` performs the physical experiment. Do not load or replace desktop DRM
manually to satisfy its preflight. Use the already prepared diagnostic boot.

The build compiles only one module and one C++ receiver. It reuses the installed
Vulkan/liburing runtime and cached prebuilt liburing-devel headers. The signed
`liburing-devel-2.13-2.fc44.x86_64.rpm` was downloaded into
`cache/liburing-devel/` and its headers extracted under `root/usr/include/`.
It was not installed. Later installation of firmware-review utilities
invalidated a pre-existing offline package transaction; restage that update
after the driver campaign, as recorded in [the firmware review](firmware.md).
Build logs, input/dependency hashes and CPU self-test evidence accompany the
candidate under `build/nvme-vram-*/`. A changed input produces a new cached build.

## New io_uring backend and Btrfs boundary

The receiver also implements extended DMA-BUF fixed-buffer registration and
`io_uring` reads for the newer storage ABI. Its ABI-only probe returned
`-EINVAL` on this kernel, so the diagnostic boot uses the small NVMe helper.
The alternative backend is compiled but has not been exercised on a supporting
kernel. Its timeout path requests cancellation and waits for both completions;
unresolved I/O exits with a stop-tests result instead of claiming success.

[Upstream registration code](https://github.com/torvalds/linux/blob/v7.4-rc6/io_uring/rsrc.c)
and [DMA-BUF handling](https://github.com/torvalds/linux/blob/v7.4-rc6/io_uring/dma-buf.c)
describe the newer block-device interface. Neither adding this interface nor
setting NOCOW implements Btrfs file-to-GPU loading. That still needs file
registration, mapping against the actual NVMe device for each Btrfs extent,
and mapping lifetimes through splitting, relocation, completion and cancellation.
See [the Btrfs source assessment](btrfs.md). Cached FIEMAP offsets are not used
as a substitute for filesystem integration.

Reproducible review checks are `./scripts/check-syntax` and
`python3 -m unittest discover -s tests -v`; both make no GPU calls. Storage
metadata and ABI evidence are in `state/storage-preflight/`; actual future
hardware results go to `state/storage-nvme-helper-*/result.json` and device logs.
