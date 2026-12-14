# Recovery and test readiness — 2026-12-13

This machine is Fedora 44, kernel 7.3.6-200.fc44, systemd 259.10, NVIDIA
620.73.04, ASUS ROG STRIX Z690-A GAMING WIFI D4 BIOS 1504 and i9-12900K.
The 4070 SUPER is the boot/desktop GPU; the 3090 Ti is the DMA target. All four
Samsung 980 PRO drives remain attached to the live Btrfs filesystem.

Latest review, 22:28 UTC: diagnostic boot `f5899ba8-edb7-4dfe-95c2-e3f0e5b79e89`
completed all selected stages and cleanup, returned the desktop, and automatically
resumed the exact conversation as root with its continuation prompt. Eight of
eleven required boot stages passed; capture and both peer-read NCCL modes failed.
The extra reverse probe also failed: GPU writes arrive in both directions,
but peer readback returns `0xffffffff` in both directions. The kernel remained
at taint 12288, with no new Oops/Xid/fatal AER detected.

Capture's normal four-frame preflight now works before login. Its helper stopped
with EPROTO during control negotiation, before any payload URB submission. The
device declares UVC 1.00, while the helper unnecessarily required GET_LEN.
The [matching Linux 7.3.6 UVC source](https://github.com/gregkh/linux/blob/v7.3.6/drivers/media/usb/uvc/uvc_video.c)
uses 26 bytes directly for that version. The corrected helper verifies the
descriptor version, uses that control size, and logs GET_CUR/SET_CUR results.
Checked 2026-12-13; the reference is version-pinned to this running kernel,
not an unmerged patch or a fix for the different Elgato Cam Link product.

The bounded retry at 22:25:56 UTC passed: 32 × 16 KiB USB transfers, 524288
changed bytes, zero guard errors, 32 plausible UVC headers. GET_CUR and COMMIT
both returned 26 bytes; format 5/frame 6/166666 interval matches the working
2560×1440 BGR3 at 60 fps negotiation. Payload went directly into non-host-visible
3090 Ti VRAM; host readback was allocated only afterward for verification.
UVC was rebound and GDM remained active. Evidence:
`state/ondemand-capture-20261213T222556.635002Z/`. This is raw transfer proof,
not full-frame image correctness or soak qualification. It does not rewrite
the failed boot-stage record or complete the campaign.

The next comparison enables Intel IOMMU with identity domains, keeping the
driver, BIOS and peer-read checks unchanged. The present kernel build has
`CONFIG_INTEL_IOMMU_DEFAULT_ON` unset and no GPU/xHCI/NVMe IOMMU groups.
The new read-only `inspect-iommu` gate records every relevant group and default
domain before driver preparation and refuses passthrough trials unless all
seven controllers report `identity`. It changes no runtime mappings. See
[kernel parameter documentation](https://docs.kernel.org/admin-guide/kernel-parameters.html)
and [IOMMU sysfs ABI](https://www.kernel.org/doc/html/latest/admin-guide/abi-testing.html),
checked 2026-12-13; this experiment's result is still pending.

Automatic resume now retains stock boot selection during the review session.
Only `campaign-next --select-reviewed REASON` arms the next planned trial.
An unplanned later crash therefore retains stock recovery. The campaign remains
enabled; Fast Boot's already verified EFI write is not repeated.

The pre-reboot kernel recorded a capture Oops on December 12. No further
capture/GPU probes or EFI writes were attempted in that contaminated session.
Three diagnostic boots have now returned to the desktop. The first exercised
stock-driver fallback after the custom DRM failed to resolve helper symbols;
loading its declared dependencies fixed that failure. The second loaded the
patched DRM successfully. Neither boot recorded a new kernel Oops.

On the second boot (`e3bc5bbf-bbd3-4fc1-bdd6-cd577df5626c`), Fast Boot was
verified disabled after the Linux EFI write: all 3359 bytes matched the planned
candidate and the immutable flag was restored. Native compute, Btrfs host I/O,
baseline NCCL and the CUDA adapter passed. The 3090 tensor benchmark produced
148.15/149.31 TFLOPS for FP16/BF16 with zero sampled errors, about 72–74% above
the saved baseline. Its wrapper falsely classified the unsigned-module warning
as an unlock error; that specific warning is now excluded.

Physical DMA was still unqualified after the second boot. Capture returned EACCES before transfers,
consistent with its invalid runtime-PM request (the exact return site was not
instrumented); the helper has been corrected against Linux 7.3.6
sources and rebuilt. Disk testing stopped at a relative checksum path before
DMA; the corrected metadata-only preflight passed from `/` for all four drives.
VRAMShare's GPU pair check reported successful writes but incorrect cross-card
readback (`0xffffffff`), so direct transport was rejected. This is observed
failure, not evidence that a particular BIOS flag will fix it.

The capture retry at 19:23 UTC timed out in ordinary UVC frame negotiation;
the new DMA helper was never loaded. The process exited, UVC remained bound,
GDM stayed active and kernel taint remained 12288 (unsigned/out-of-tree only).
The retry quarantine is retained until reboot. The user reported the TV was
off and has now turned it on. The corrected trial runs capture last, after
disk/communication checks, and keeps the stock default as its recovery path.
Actual watchdog reset behavior has not been tested.

The third boot (`2b7218dc-13ca-45ee-bd4e-495dbe86a768`) completed the corrected
storage test on all four drives: two 4096-byte reads per drive directly into
non-host-visible 3090 VRAM, all payload bytes correct, zero guard errors and
stable references. This qualifies the small raw-read probe only. Tensor unlock
also passed after the warning filter correction. Both direct NCCL modes still
rejected incorrect cross-card readback. Capture again timed out in normal UVC
preflight before the custom helper loaded; cleanup completed, GDM returned and
the kernel remained free of a new Oops. The user confirmed a separate HDMI
source and that it is now on. Metadata alone has not confirmed incoming frames.

The ten-minute recovery timer was temporarily stopped while installing the
requested [automatic desktop and Codex resume](desktop-resume.md), so it would
not interrupt configuration writes. It remains enabled for future diagnostic
boots. The next restart is the stock recovery path; normal capture should be
verified there before another DMA trial.

## Recovery behavior

The normal 7.3.6 boot entry now omits the experimental unlock target and uses the
packaged DRM driver. Source inspection confirms the unlock module returns
without touching a GPU when no targets are specified, even though the module
is present in the initramfs. A warm reboot may not clear every volatile GPU
state; a full power-off can still be necessary.

GRUB consumes the diagnostic `next_entry` before Linux starts. The boot runner
also restores and reads back the stock selection before any experiment. Arming
clears a prior override and sanitizes the normal entry before fallible build
checks. A failed re-arm therefore leaves the stock path selected. The checked
7.2.9 fallback has matching NVIDIA modules and no unlock argument. The obsolete
6.18 entry, whose kernel and initramfs were missing, is archived outside the
active BLS directory under `/boot/loader/disabled/`.

The diagnostic entry alone requests Oops/lockup panics and a 30-second panic
reboot delay. Before loading the experimental DRM, a required stage asks PID 1
to arm the detected Intel iTCO watchdog for about 90 seconds and reads its state
back. Failure to arm stops the experiment. This is runtime-only configuration;
both clean diagnostic boots armed and verified the 90-second watchdog. No
deliberate watchdog expiration/reset was performed.

The service permits 480 seconds for startup and 60 for cleanup. Its eleven
stages share a 430-second execution budget (a pending BIOS transaction adds a
read-only verification stage). Test success is not a requirement
for GDM startup. Cleanup does not require a valid manifest, never force-unloads
an active display module, and tries the stock DRM if no DRM is loaded. A timer
at ten minutes checks desktop-service status, interrupted stages, timeouts and
cleanup results. Missing/malformed evidence is treated conservatively. An
unsafe result requests a stock reboot after confirming GRUB selection. If
redundant GRUB writes fail but readback already proves stock selection, recovery
can continue.

These are recovery measures, not a guarantee. Early firmware/unlock hangs occur
before the userspace watchdog is armed. A bus hang can stop both storage and
the kernel. A live PID 1 can keep petting its watchdog even while a device task
is stuck. A graceful recovery reboot can itself hang. GDM reporting active does
not establish a visible working desktop. Keep local power/reset access for the
first trial; the user confirmed it is available. An Intel iGPU display or an
external KVM is an additional recovery option described in [firmware.md](firmware.md).

## Persistent evidence

Journald now uses persistent storage, a one-second sync interval, a 2 GiB cap,
10 GiB free-space reserve and 30-day retention. `check-reboot` writes a unique
marker, syncs it, and reads it directly from `/var/log/journal` to prove disk
logging works. The journal restart reported a kernel-ring overrun; earlier
kernel output had already been saved in `state/safety-20261213/kernel-before.txt`.
Do not infer that every historical ring message was retained.

Every bounded command records UTC and monotonic start/finish times, exact
arguments, exit status, timeout and whether the process remains. Stage intent
is fsynced **before** execution; a killed runner leaves `running` evidence.
JSON replacement and its directory are synced. Command output is synced once
per second while the command runs. Capture and driver-loading shell actions
also have timestamps and source-line traces. A boot collector retains current
and previous kernel/service logs and identifies interrupted earlier stages.

If persistent logging fails, new experiments fail closed. Cleanup and recovery
instead use best-effort logging, falling back to `/run/optimize-drivers-recovery`.
Those fallback files are volatile. This prevents a read-only/full filesystem
from blocking a stock-driver or reboot attempt merely because logging failed.

Locations:

- `state/boot-tests/<boot-id>/`: stage state, events, command logs, cleanup and guard results.
- `state/boot-history/<boot-id>/`: retained current/previous boot evidence.
- `state/actions/`: timed preparation and validation commands.
- `state/safety-20261213/`: original boot/service backups and initial kernel evidence.
- `state/firmware-review/`, `state/firmware-settings/`: dated sources, firmware analysis and read-only settings snapshots.
- `/var/lib/optimize-drivers/firmware-plans/`: root-private full-variable backups and proposed Linux BIOS transactions.

The user chose local logging for now. EFI pstore is disabled by this Fedora
kernel configuration and has no active backend. Kdump is not armed. No crash
dump, reserved-memory pstore region or independent network receiver is claimed.
The final messages of a total lockup/power loss may be lost despite earlier
synced intent. `/boot` has about 185 MiB free; no extra crash initramfs was added.

## Repeatable controls

```sh
sudo ./scripts/check-reboot
sudo ./scripts/restore-normal-boot       # cancel trial; no reboot
sudo ./scripts/arm-test-boot             # full one-time suite; no reboot
sudo ./scripts/arm-test-boot --prepare-only # repin/install; keep next boot stock
sudo ./scripts/arm-test-boot --no-unlock # compare with stock GPU firmware policy
sudo ./scripts/arm-test-boot --iommu passthrough # next trial only: intel_iommu=on iommu=pt
sudo ./scripts/run-dma-test capture --plan
sudo ./scripts/run-dma-test storage --plan
```

After a clean, completed diagnostic session, the two `run-dma-test` commands
without `--plan` repeat their bounded test using the exact already-loaded DRM.
They do not reload the display driver. A shared lock prevents overlapping
campaigns; a marker is written before DMA and retained after interruption,
timeout or kernel errors. An incomplete trial requires a stock reboot before
another attempt. Capture releases only the identified Elgato UVC interfaces;
storage issues read-only 4 KiB operations through the existing NVMe driver.
Neither operation is proof of sustained performance or a Btrfs file-to-VRAM path.

The initial IOMMU profile remains `current`, isolating the DRM/unlock trial from
an additional IOMMU change. Other one-time profiles are `passthrough`,
`translated` and `off`. Translated addresses may correctly be rejected by the
experimental identity/BAR-address checks. Never bypass that check to obtain a
pass. VT-d is already enabled in BIOS; Linux currently has zero IOMMU groups.

`--drm-build /absolute/build/directory` selects another reviewed wrapper built
against the **same installed kernel/core-driver release**. It is not a way to
mix NVIDIA releases between the two GPUs. The 620.85.02 RPM candidate is cached
and signature-checked but is not installed or hardware-qualified. A core-driver
upgrade must keep userspace, both GPUs' modules and recovery kernels matched.

The daily updater's public-registry authentication error was fixed with a
scoped empty authentication file; an actual query as Ryan passed. Its new
ExecCondition skips GPU work after a kernel Oops, and it remains skipped during
diagnostic boots. The previous user-space stack stays active.

Installing firmware-review utilities invalidated a pre-existing DNF offline
update transaction. It did not run that update. Refresh GNOME Software and
restage the desired offline update after this driver campaign.

## Validation and source applicability

CPU-only tests cover cancellation, complete evidence, corrupt/incomplete
recovery records, durable intent, logging failure, and the firmware editor's
full-variable transaction using temporary files. Disposable real systemd units
confirmed that failure and timeout both run cleanup before an ordered desktop
stand-in. No simulation touched GDM, GPUs or live EFI variables. Exact results
are in `state/actions/`, `state/recovery-simulation-*/result.json` and
`state/reboot-readiness/result.json`; Python/Bash/ShellCheck and systemd validation
are rerun after the final code changes.

References checked 2026-12-13:

| Source/date | Applicability and decision |
|---|---|
| [Kernel boot parameters](https://docs.kernel.org/admin-guide/kernel-parameters.html), current documentation | Panic/lockup arguments were checked against local kernel config. Hung-task panic was not added: this kernel lacks the corresponding live sysctls. |
| [USB power-management guide](https://docs.kernel.org/driver-api/usb/power-management.html), last-updated February 2014; checked against [USB core 7.3.6](https://github.com/gregkh/linux/blob/v7.3.6/drivers/usb/core/driver.c) and [runtime PM 7.3.6](https://github.com/gregkh/linux/blob/v7.3.6/drivers/base/power/runtime.c) | A bound driver without autosuspend support is kept active by USB core. Its interface is not runtime-PM-enabled; an unnecessary explicit autoresume can return EACCES. The small importer now relies on core-managed lifetime. Rebuild passed; hardware requalification pending. |
| [systemd manager API](https://www.freedesktop.org/software/systemd/man/latest/org.freedesktop.systemd1.html), online manual is newer than installed 259 | Watchdog property type/writability independently confirmed through live D-Bus introspection; local 259 manpage checked. No actual watchdog reset test yet. |
| [Z690 directional GPUDirect report](https://github.com/linux-rdma/perftest/issues/289), opened 2024-09-08 | P100/ConnectX hardware, not these cards; supports testing directions independently, not claiming a fix here. |
| [NVIDIA issue 1253](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1253), opened 2026-07-21 | Arrow Lake/Z890/Blackwell differs from Alder Lake/Z690/Ampere. It illustrates that successful writes and clean AER logs do not prove peer-read correctness. |
| [RTX 3090 Xid 79 forum](https://forums.developer.nvidia.com/t/gpu-has-fallen-off-the-bus-xid-79-not-detected-after-reboot-rtx-3090/335612), June–September 2025 | Driver 535/Ubuntu18.04 differs materially; report was closed without a reproduced fix. Use as a cold-power/recovery hint, not justification to disable random power features. |
| [VRAMShare](https://github.com/Cinderella-Man/vramshare), pinned revision in sources.lock.json | Published driver examples are not certification of our 620 port. Exact local build/hash checks and hardware integrity tests remain required. |

Board-specific firmware dates, manuals, source hashes, CPU applicability,
custom-firmware research and Linux EFI write semantics are in
[the firmware review](firmware.md). No BIOS/ME/SSD flash is included in the DMA boot.
