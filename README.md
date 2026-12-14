# GPU development platform

The current task is [four-drive compiled storage preparation](docs/storage-maintenance.md)
and application DMA integration. Preserve the source dataset and verified source
backups; power and additional BIOS optimization remain deferred.

The complete image-learning, data-loading and communication plan is in
[PLATFORM.md](PLATFORM.md). The [communication source review](docs/communication-review.md)
covers the cloned NCCL fork and its CUDA adapter, including the remaining Intel
ordering question. See `sources.lock.json` for the reviewed source revisions.
The [read-only NVMe-to-VRAM implementation](docs/storage.md),
[automatic diagnostic boot](docs/boot-test.md) and
[Btrfs storage assessment](docs/btrfs.md) describe the current next steps.
The [recovery review](docs/recovery-review.md) records boot safeguards, logging
limits and repeatable test controls. The [firmware review](docs/firmware.md)
includes 26 decoded BIOS settings and the guarded Linux BIOS editor. Fast Boot
was changed from Linux and verified after reboot on BIOS 1504.
The [desktop resume setup](docs/desktop-resume.md) logs Ryan in and reopens this
exact Codex conversation with a continuation message after desktop startup.
It now uses direct sudo/root execution; the original systemd handoff was blocked
by SELinux. Fresh desktop startup and continuation-message delivery are now
verified. The campaign keeps stock recovery selected during review and arms a
diagnostic entry immediately before each reviewed planned restart, until all
required checks pass. Power/BIOS tuning comes afterward.
The [completed write-only campaign](docs/native-write-campaign.md) records the
tested workaround for this CPU/PCH topology. All eleven bounded stages passed
together on the December 13 clean boot; stock remains the recovery default.

The acceptance target is **capture or storage payloads entering GPU VRAM without
staging in host RAM**. Pinned memory, ordinary `O_DIRECT`, an exported FD, and a
passing CUDA benchmark do not by themselves satisfy that target. Host command
descriptors and completion metadata are allowed; host payload staging is not.

The primary target is the RTX 3090 Ti at `0000:01:00.0`. The RTX 4070 SUPER at
`0000:09:00.0` drives the desktop. Physical drives remain attached to Linux.

## Prepared and tested

- NVIDIA NGC PyTorch 26.11, CUDA 13.5: immutable image fetched; complete FP16 and
  BF16 matrix-output checks passed on **both GPUs**, in the container and using
  its extracted binaries natively on Fedora. No framework compilation.
- Native CUDA and the existing `cplusplusloader` wrapper: both cards passed a
  complete 64 MiB patterned upload/readback. These are host-staged baselines.
- Current driver: CUDA DMA-BUF export returns `CUDA_ERROR_NOT_SUPPORTED` on
  both cards. Vulkan can export device-local VRAM, but cross-card import fails
  with the stock driver. Use one NVIDIA ICD to avoid duplicate GPU enumeration.
- Minimal VRAMShare `nvidia-drm` built against the exact installed driver and
  kernel; dependency symbols, version and vermagic checked. A pinned boot helper
  enables exporters for both cards during diagnostic boots. It loaded
  successfully on December 13 and the desktop returned using it.
- Small USB-to-VRAM importer and receiver passed 32 direct transfers into
  non-host-visible 3090 Ti VRAM: 512 KiB changed, zero guard errors, 32 plausible
  UVC headers. This qualifies the bounded raw transfer, not full video frames
  or sustained throughput. The helper now uses the device's UVC 1.00 control size.
- Latest packaged NVIDIA 620.85.02 RPMs downloaded and signature-checked;
  installed/running driver remains the matching 620.73.04 stack.
- Prebuilt experimental NCCL VRAMShare 2.32.7/CUDA 13.5 downloaded and its
  published SHA-256 verified. It is not injected into any normal process.
- Its matching release source is now cloned. The small CUDA/NVML forwarding
  libraries and upstream NCCL integrity probe are built; no transport is enabled.
- vLLM and Ollama release images are digest-pinned candidates with scoped launch
  plans. They have not been fetched or model-qualified.
- Btrfs aligned host-buffer I/O passed for two new 8 MiB scratch files, one
  checksummed and one NOCOW. This does not establish storage-to-VRAM DMA.
- Small read-only NVMe-to-VRAM importer and receiver passed two 4 KiB physical
  reads per drive on all four drives, with complete payload/guard verification.
  This is raw-device DMA, not Btrfs file loading or sustained qualification.
- Diagnostic boots returned to graphical login, including a stock-driver
  fallback after a preparation failure. CUDA checks passed; the 3090 tensor
  benchmark reached 148–149 TFLOPS with zero sampled errors. Disk DMA passed
  its small read probe on the third and fourth boots; corrected capture DMA
  passed an on-demand retry and the following boot. GPU peer reads still fail in
  both directions. New, separately validated write-only native direct and copy-engine
  paths passed all five bounded collectives on demand, with no host payload staging.
  All eleven stages then passed together on clean boot
  `d4ca19a3-88fe-498b-bea0-9f7f3d47e820`. Desktop and direct-root automatic resume
  also returned. The completed campaign is recorded; power/BIOS review is next.

Evidence lives in ignored `state/`; binaries and build logs in ignored `build/`.
`state/candidate.json`, the extracted prefix's `READY.json`/`TESTED.json`, and
`state/container-tested.json` record the exact donor and validations.

## Native and container updates

```sh
./gpu-stack refresh             # discover candidates; change no active driver
./gpu-stack update              # fetch, extract, test both modes, activate prefix
./gpu-stack native python3.12 path/to/program.py
./gpu-stack native nvcc --version
./gpu-stack build-drm           # cached, only the DRM module; never installs it
./scripts/build-capture-harness # one small kernel module and receiver
./scripts/build-vb2-guard       # guard for the observed UVC import failure
./scripts/build-communication   # small adapters and probe, using prebuilt NCCL
./scripts/build-storage-harness # tiny read-only importer and receiver
sudo ./scripts/run-storage-test /dev/nvme0n1 --plan # metadata only
./scripts/check-syntax          # Python/Bash/embedded syntax, ShellCheck, units
./scripts/qualify-communication direct --plan # print only; no module changes
sudo ./scripts/arm-test-boot     # pin builds; schedule one test boot, no reboot
sudo ./scripts/arm-test-boot --prepare-only # repin without scheduling a trial
sudo ./scripts/arm-test-boot --reverse-pair-probe # include reversed GPU-pair diagnosis
sudo ./scripts/restore-normal-boot # cancel scheduled test boot, no reboot
sudo ./scripts/check-reboot       # audit pinned trial, stock fallback and logs
sudo ./scripts/inspect-firmware-settings --snapshot # read selected BIOS settings
sudo ./scripts/firmware-settings list # reviewed plan/apply/verify BIOS controls
sudo ./scripts/run-dma-test capture --plan # inspect repeat-test command
sudo ./scripts/run-dma-test storage --plan # inspect repeat-test command
./ml-platform status            # independent serving image candidates
./gpu-stack status
```

The installed `optimize-drivers-update.timer` runs the user-space update
pipeline daily as Ryan. It cannot install kernel modules, detach devices, or
reboot. Inspect runs with `journalctl -u optimize-drivers-update.service`.
It is skipped during a diagnostic boot so its GPU checks cannot race the tests.

An update switches only `active`, after native and container checks pass for
the same image, kernel and driver. Failure preserves the prior active prefix.
CUDA compatibility stubs and donor host-driver libraries are not used as the
machine's driver. Fedora's Python library is selected for Fedora's interpreter.
Kernel/driver upgrades remain a coordinated operation: exact matching RPMs,
headers and small module builds, then a planned test. Never mix different
NVIDIA core and user-space driver releases.

The app's canonical extractor is reused from
`/home/ryan/Repos/win/cplusplusloader/docker/`, including its dependency and
license selection. The generated `state/mmltk-payload-candidate.json` is ready
for a separate app dependency upgrade. Its current manifest and unrelated
working changes were not edited. Replacing the libraries beneath an already
compiled LibTorch application is not an ABI-safe upgrade. The app's own build
and checks continue through `./mmltk`; there is no need to rebuild PyTorch,
cuDNN, NCCL or TensorRT from source.

## Physical capture experiment

`harness/usb_vram.c` owns only Elgato 4K X streaming interface 1 when explicitly
released by UVC. It leaves the xHCI controller, keyboard, mouse and disks with
their existing drivers. It has no autoload alias; only the explicit diagnostic
test loads it temporarily, including during the scheduled diagnostic boot.

The receiver allocates non-host-visible device-local VRAM on the 3090 Ti,
fills it with a GPU sentinel, and exports it using the patched DRM exporter.
The importer attaches to the USB controller's DMA device and requires one
page-less scatterlist range lying entirely inside that GPU's BAR1 window.
It submits bounded bulk-IN URBs with `URB_NO_TRANSFER_DMA_MAP`, the mapped
GPU DMA address, and **no host payload pointer**. Only small UVC control
messages and transfer metadata use host allocations. Each transfer fits one
64 KiB window. URBs are killed before mappings are released on every exit.

The receiver performs readback **after** DMA, solely for verification: received
lengths, changed sentinel bytes, untouched guards and plausible UVC headers.
Even a successful raw-transport test would not establish complete-frame
correctness, sustained performance, or `cplusplusloader` integration. A
production backend must parse UVC payloads on the GPU, assemble frames, import
the same allocation into CUDA, and keep leases until DMA and CUDA work finish.
Those stages are not implemented yet.

The first test requires a clean boot and a controlled driver-loading window
before the desktop takes ownership. Do not force-unload the active desktop's
DRM modules. The scheduled **Fedora DMA diagnostic** entry uses the same checked
kernel and initramfs, with DRM autoload suppressed and **graphical.target** as
the final target. Its service prepares both exporters and runs bounded checks
before the display manager starts. The capture test is included automatically.
Logs remain available after graphical login:

```sh
journalctl -b -u optimize-drivers-prepare-test.service
# Detailed results: /optimize-drivers/state/boot-tests/<boot-id>/
# Capture details: /optimize-drivers/state/capture-test-*/
```

The runner checks hashes and exact module dependencies, reuses the pinned boot
exporter, negotiates the Elgato's existing mode, releases only its UVC interfaces
for the bounded test, and attempts to restore UVC on exit. It leaves the boot
DRM module in place for the console and desktop. If invoked with no DRM module
loaded, it loads a 3090-only exporter and restores stock DRM afterward. It does
not detach any PCI controller. This is an unqualified hardware experiment: a
kernel hang can still require recovery despite user-space timeouts.

The rebuilt DRM candidate also accepts a comma-separated `peer_vidmem_target`
list. Its standalone default is only the 3090; the diagnostic boot explicitly
enables both cards so NCCL pair tests can follow capture checks. Tensor firmware
unlock remains restricted to the 3090 Ti.

## Capture failure and recovery

The stock Vulkan VRAM -> V4L2 import probe on December 12 caused a **kernel BUG**
in `dma_buf_vunmap`, during `vb2_vmalloc_unmap_dmabuf`. NVIDIA returned an
`iosys_map` with `is_iomem=true`; vmalloc's importer retained only the address
and reconstructed a normal-memory map at unmap. The mismatched map trips the
DMA-BUF invariant. The failed cleanup also blocked a subsequent capture query.
See `state/capture-vram-kernel-trace.txt`.

That contaminated boot has ended. The subsequent diagnostic boots recorded
no new Oops. The prepared vmalloc guard rejects I/O mappings and
unmaps them with the original map. It prevents this specific path; it does
**not** turn UVC into a direct-DMA producer. The separate USB harness avoids
that vmalloc path entirely. The unpatched import probe is now gated behind the
guard module's loaded version. No USB controller reset has been attempted.

## Storage and VM boundaries

All four NVMe drives form the live multi-device Btrfs filesystem. They must not
be detached or assigned to a VM. Ordinary files and scratch images are allowed.
Current GDS diagnostics report compatibility mode, not direct GPU storage.
The running 7.3.6 headers lack the io_uring DMA-BUF registration interface.
Upstream 7.4-rc6 adds the block path, while the inspected experimental branch
also adds ext4/XFS file paths. Neither has the required Btrfs registration hook
or complete multi-device importer. See [the Btrfs source assessment](docs/btrfs.md).
The small direct disk-to-GPU raw-read probe has passed on all four drives. It
does not install a newer storage kernel. It uses a small read-only
importer using the installed NVMe driver's queues: two 4 KiB reads per drive
directed at the 3090's exported VRAM, with complete payload/guard verification.
See [the implementation](docs/storage.md). A raw-device pass will not complete
the missing Btrfs file path.

Containers share the host's kernel modules. A VM can test a different kernel
but cannot prove physical disk/USB DMA using emulated NVMe or ordinary USB
forwarding. VFIO is presently blocked by absent IOMMU groups. The 3090's normal
reset was also refused because desktop clients hold it open. No GPU was
forcibly detached; no VM was created. The native capture harness is the smaller
route to testing actual hardware without taking over a whole USB controller.

## Normal boot and rollback

GRUB's saved default is the normal graphical 7.3.6 entry. Arming a **one-time next entry**
selects the automatic diagnostic boot, which runs bounded checks and then starts
the desktop. GRUB consumes that override before Linux starts; the test helper
also restores the normal selection before loading experimental drivers. The
patched DRM stays loaded for that diagnostic desktop session. Later normal boots
use the installed stock DRM. Cancel the trial with `sudo ./scripts/restore-normal-boot`.

Only the diagnostic 7.3.6 entry enables `gpu_unlock.targets=0000:01:00.0`; the
normal entry has no unlock target. The 4070's firmware stays stock.
The 3090 unlock logged success on both diagnostic boots. The 7.2.9
entry has matching NVIDIA modules and no unlock argument. Kernel/initramfs/firmware
and Secure Boot checks passed; these checks cannot guarantee experimental behavior.

If the default entry fails, select Fedora **7.2.9**. A full power-off may be
needed to clear GPU state. The old custom 6.18 “No GUI” entry references a
missing kernel and is not a recovery option.
Original boot backups and unlock rollback/verification scripts are under
`/home/ryan/gpu-unlock-20261212/`. The updated verifier checks the 3090 unlock
and treats the 4070 as the stock control. Actual boot results and remaining
limits are recorded in [the recovery review](docs/recovery-review.md).

## Sources

- [Tensor unlock](https://github.com/Zagitta/gpu-unlock)
- [P2P methodology](https://github.com/Cinderella-Man/how-to-enable-p2p-on-nvidia-gpus)
- [VRAMShare exporter](https://github.com/Cinderella-Man/vramshare)
- [NGC PyTorch](https://catalog.ngc.nvidia.com/orgs/nvidia/containers/pytorch)
- [Experimental storage path](https://knlp.io/io-uring-dmabuf-linux.html)

Cached upstream checkouts are ignored by this repository; record their exact
revisions with the artifacts before changing them. Applying a patch cleanly or
passing compilation never substitutes for real transfer and integrity tests.
