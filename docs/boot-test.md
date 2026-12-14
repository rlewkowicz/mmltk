# Automatic diagnostic boot, then desktop

Arming a trial selects “Fedora DMA diagnostic (7.3.6…; automatic tests
then desktop)” for **one boot only**. It shows test progress, then proceeds to the normal
graphical login. You do not need to enter a command at a text prompt.

The ordinary graphical entry remains GRUB's saved default. GRUB consumes the
one-time `next_entry` before Linux starts, and the diagnostic helper restores the
normal selection again before any experimental driver work. Subsequent boots
therefore use the normal desktop entry. Three trials have returned to the desktop:
the first through stock-driver fallback and the second with the patched DRM.
See [the dated results and remaining failures](recovery-review.md).

## Automatic sequence

1. Check pinned scripts, binaries, kernel/initramfs, driver hashes and BIOS
   identity; check kernel health. Arm and read back PID 1's Intel hardware
   watchdog for this diagnostic session. Refuse tests if it cannot arm.
2. Load the small patched DRM module with explicit exporters for both GPUs.
   Firmware unlock still targets only the 3090 Ti. Keep the local console enabled.
3. Run complete-output native FP16/BF16 compute checks on both cards.
4. Verify the 3090 firmware-unlock message and compare its tensor benchmark with
   the saved baseline; measure the stock-firmware 4070 as the control.
5. Check two new Btrfs scratch files using host-buffer `O_DIRECT`. This is **not**
   a storage-to-VRAM test.
6. Try two read-only 4 KiB NVMe-to-3090 reads per drive using the small importer
   and existing NVMe driver. Check all bytes and guards, then unload the helper.
   The drives remain attached. This is a raw-device probe, not Btrfs file loading;
   see [the implementation and its limits](storage.md).
7. Run short NCCL checks: stock host transport, VRAMShare copy transport,
   VRAMShare direct transport, and the CUDA adapter. Each mode checks five FP32
   collectives over the prepared sizes. This is only the quick matrix.
8. Try the bounded Elgato-to-3090 raw DMA probe, then restore its UVC driver.
   An active HDMI source is needed. Capture runs last because missing frames
   can time out its normal UVC preflight. No PCI controller, keyboard, mouse
   or disk is detached.
   The preflight explicitly selects and checks the tested 2560×1440 BGR3/60 Hz
   mode, then requires four host frames. This setup traffic is separate from
   direct-VRAM evidence. An already-open capture application makes it refuse.
9. Record results, run cleanup, and let the display manager start automatically.

The eleven timed stages have a shared 430-second test budget. The service has an
eight-minute start limit and a 60-second cleanup limit. A timeout or new kernel
error skips remaining tests. A normal unsupported-operation failure is recorded
and can allow independent tests to continue while the kernel remains healthy.
The daily NGC updater is skipped during this diagnostic boot to avoid competing
GPU validation.

Systemd orders the tests **before** the display manager; successful tests are not
a requirement for starting it. Cleanup also runs after service failure/timeouts.
If preparation failed before loading DRM, cleanup attempts to load the packaged
driver explicitly. A loaded trial DRM is retained for the console and desktop;
it is not force-unloaded. Physical kernel/GPU hangs can still prevent graphical
startup or require a power cycle. A user-space timeout cannot repair such a hang.
The trial alone adds panic-on-Oops/lockup and a 30-second panic reboot delay.
The hardware watchdog starts in userspace; early unlock or firmware hangs remain
outside its coverage. A ten-minute timer checks GDM and recovery evidence;
incomplete/unsafe recovery requests a stock reboot. It cannot verify that the
screen is visibly usable. See [recovery details](recovery-review.md).

## Results and controls

After login:

```sh
journalctl -b -u optimize-drivers-prepare-test.service
ls /optimize-drivers/state/boot-tests/
```

Each boot directory contains `result.json`, UTC/monotonic `events.jsonl`,
individual stage logs, `kernel.log`, and `finish.json`. Stage intent is fsynced
before execution; interrupted stages remain recorded as `running`. The capture,
storage and NCCL runners additionally save their
detailed evidence in `state/capture-test-*`, `state/storage-nvme-helper-*` and
`state/communication-*`. Tensor comparisons
are under `/home/ryan/gpu-unlock-20261212/after-*`.

Cancel the next diagnostic boot without rebooting:

```sh
sudo /optimize-drivers/scripts/restore-normal-boot
```

Re-arm after reviewing or updating the matching small builds:

```sh
sudo /optimize-drivers/scripts/arm-test-boot
sudo /optimize-drivers/scripts/arm-test-boot --prepare-only # refresh files; keep next boot stock
sudo /optimize-drivers/scripts/arm-test-boot --reverse-pair-probe # add one bounded reverse-direction diagnosis
```

The arm command pins actual artifact paths and hashes, installs the root-owned
helpers, applies normal SELinux module-file labels to the staged kernel modules,
verifies the service, and schedules one boot. SELinux remains enforcing. It does not start tests,
load drivers, rebuild frameworks, or reboot. Changing a pinned test script or
artifact after arming makes the boot checks refuse it; re-arm intentionally.

The current [persistent campaign](desktop-resume.md) keeps stock selected during
review, and selects another diagnostic trial immediately before a reviewed
planned restart. Automatic launch does not leave a trial armed for a later crash.
Use `campaign-next --select-reviewed 'Concrete evidence and changed cause'` after
preparing and validating the next configuration. Unsafe results retain stock.
The optional reverse probe adds one stage before capture: it reverses logical
CUDA ordering, retains strict pair/payload checks, and has a 15-second case
budget. It does not replace either required NCCL test or qualify five collectives.

For recovery, choose the normal 7.3.6 entry or the checked 7.2.9 fallback from
GRUB. The latter omits the tensor-unlock argument. Do not select the stale custom
6.18 “No GUI” entry. If a diagnostic boot reaches a responsive text console but
the graphical session failed, inspect the service and GDM journals; do not force
unload an active console driver. The existing unlock rollback scripts are in
`/home/ryan/gpu-unlock-20261212/`.

Verified before reboot: artifact hashes and module compatibility, systemd unit
validation, read-only preflight run by systemd under enforcing SELinux, and 56
CPU-only checks covering timeouts, failure handling and rejection of incomplete
or host-fallback communication evidence, complete storage evidence and child
process cancellation. C/C++ builds, CPU storage self-tests, Python/Bash syntax
and ShellCheck also pass. A separate disposable systemd test also
confirmed that a timed-out diagnostic runs cleanup and allows an ordered desktop
stand-in to start; see `state/boot-audit/systemd-timeout-continuation.txt`. That
simulation did not touch GDM or GPUs. Updated failure and timeout simulations
are in `state/recovery-simulation-*/result.json`. The first capture attempt
stopped before transfer, and disk DMA was initially blocked by a checksum-path
error. The corrected disk probe passed on all four drives in the third boot.
Capture still times out before DMA; its modified helper remains unqualified.
