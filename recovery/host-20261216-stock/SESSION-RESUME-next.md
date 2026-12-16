# Current continuation — stock recovery and BIOS persistence verified

Read `docs/postboot-20261216-stock.md`, current boot review
`state/postboot-review/5dfd0920-6177-44e5-b56d-d0d9eb39f580/`, and
`state/storage-reclaim-current` before acting. Preserve the exact conversation
`01a270b0-5b4b-7771-a093-3d60616bab95`, root terminal and `/optimize-drivers`.

## Completed: never replay

Storage resizing, four ext4 volumes and reviewed image/BuildKit cleanup were
completed December 14. Preserve `/home/ryan/Repos/win/cplusplusloader/dataset`,
source/WIP, outputs and validation evidence. Never repeat partitioning,
formatting, shrinking or cleanup. UUIDs, physical SSD identities, exact
partition geometry, unchanged Btrfs counters and zero SMART media errors
passed again on stock boot `5dfd0920-6177-44e5-b56d-d0d9eb39f580`. No storage
operation is active. Dataset presence was checked; no new full inventory or
payload hash was performed. All four retained Btrfs members remain
504,692,211,712 bytes. Capacity remains approximately 1.975 TB for the total
compiled object, including metadata, numeric targets, indexes and alignment.

The BIOS bifurcation transaction
`/var/lib/optimize-drivers/firmware-plans/f091fe05a3f646848479ed74d9b67536/plan.json`
was applied ONCE on e497d344 at 13:27:34 UTC, then fully VERIFIED on 5dfd0920
at 13:36:11 UTC. The entire Setup variable matches candidate SHA-256
`c9841966ed80ff001264ca363ec638abb1ee07561e830113427a43fb0b96ef9b`, immutable
protection is set, and active.json is cleared. Read verification.json, not
only the historical transaction's pre-reboot flag. **No reapply, rollback,
extra firmware experiment or repeat Fast Boot write.** CPU power tuning deferred.

Auto/full-x16 is stored, but the 3090 Ti still negotiated PCIe4 x8 throughout
a five-second load test. Both card and root port advertise x16. The empty
CPU branch disappeared. 64 MiB full-pattern host-copy roundtrips passed on
both GPUs, at 12.9869 GB/s pinned H2D for the 3090 Ti and 3.32229 GB/s for
the chipset PCIe3 x4 4070 SUPER. These are link checks, NOT disk/capture DMA
or application throughput. No NVIDIA width override was configured. User
information about direct seating versus a riser/adapter is still pending;
do not claim a particular physical fault. No live PCI reset or retrain.

## Current recovery and package work

Current stock kernel `7.3.9-200.fc44.x86_64`, NVIDIA `620.85.02`, with GDM,
graphical.target, DKMS and direct-root same-conversation resume verified.
VM `atum-bastion` (76ef78c4-00c9-4769-97e7-c03c8a194459) reports running
(restored). Do not discard managed saves. The recovery timer published a
current-boot returned.json. No system units remain failed; a transient
Pi-hole startup health failure recovered. Stock taint 12288 is OOT/unsigned,
not Oops/warning. Actual hardware watchdog reset is unproven; local logs
cannot guarantee final messages from a hard lockup.

Stock saved_entry remains
`d102889e083e4ceeb76f1cc2d62d97a2-7.3.9-200.fc44.x86_64`, with NO next_entry.
No new trial is armed. Do not use legacy selectors pinned to removed kernels.

BIOS enumeration changed the 4070 SUPER from 09:00.0 to 08:00.0; 09:00.0 is
now an NVMe controller. UUIDs remain:
3090 Ti `GPU-53a65b68-218f-c423-e51f-8f070ceb8312` at 01:00.0;
4070 SUPER `GPU-04b3c307-36b3-2b33-1680-d756bd4d9726` at 08:00.0.
Rediscover by UUID again before any future trial, and SSDs by serial/PARTUUID.

Only the live exporter PCI list in app `platform/gpu-dma/sources.lock.json`
changed 09:00.0→08:00.0; previous WIP and frozen historical evidence remain.
Build through `./mmltk --gpu-dma build` completed at 14:12:38 UTC after
1914 seconds. Its passed result is
`state/actions/20261216T134044.187427Z-build-dma-current-topology/result.json`.
Candidate `7.3.9-200.fc44.mmltk.2dd89fb1.x86_64` has manifest
`772a6b6bdc873887c6622301a455df3ac24cd41a6f2d3da356cb45ad65236e90` and current
01:00.0/08:00.0 PCI pins. All 5196 file hashes, source inputs and live UUID/BDF
pairs passed independent inspection. Read `package-build-verification.json`
in this boot's review. Do not repeat the completed build without a source
change. The complete repository log-query copy is
`build/validation/gpu-dma-execution/host-topology-build-20261216.log`.

The candidate is NOT installed, enrolled, booted or runtime-qualified. The
build emitted 11930 objtool warnings, primarily NVIDIA naked-return /
MITIGATION_RETHUNK, plus compiler/configure diagnostics. Read the current host
report's dated NVIDIA issue review; older reports do not prove a safe fix for
620.85.02/7.3.9. Do not suppress objtool or disable CPU mitigations. Preserve
warning review in owning application Final Validation.

The enrolled old package is
`8c04f9a3b68f1d2764036d7faaa207712f949a976f1ec645c6083d23f1b9fbcd`, kernel
`7.3.9-200.fc44.mmltk.fee8efb4.x86_64`, and has stale PCI pins. Its earlier
persistent trial is closed, restored and archived. Never hand-edit its files
or arm it unchanged. Wrapper preflight alone passed despite stale topology;
the host comparison caught it. Fresh package identity, supported replacement
workflow and live GPU mapping are mandatory before one-shot trial selection.
Do not run `kernel --reboot`: it currently requires a persistent experimental
default. Keep stock saved_entry for recovery and arm through the wrapper.

An exact-kernel DKMS override for the new candidate was prepared at 14:14:14
UTC; read `candidate-dkms.json`. Its syntax and precedence passed, but its
next-boot behavior is untested. The old release's override remains. Do not
use unrelated kernel headers or unqualified unlock. The current upgrade path
also updates/prunes stock packages and selects a persistent experimental
default; initial enrollment is not a changed-package replacement. The owning
validation needs a supported replacement that preserves old receipts and
stock saved_entry before wrapper one-shot arming. Do not hand-call internal
upgrade functions or remove ownership records to force it. Read the handoff
for restore→fresh one-shot, replacement and topology coverage; no fabricated
admission receipts. Historical eleven-stage campaign is complete/disabled;
no new application qualification follows from it.

## Application handoff

Active application Final Validation remains pending at HEAD db67d4d25 with
existing maintenance WIP. Read `build/validation/gpu-dma-execution/host-review-20261216.md`.
Preserve the active actionplan and historical queue. No promotion or full
validation restart. Follow AGENTS and use `./mmltk` for builds/tests/diagnostics.

Retain mandatory seekable uncompressed tensors and GPU numeric targets,
configurable drive splits, strict disk/capture DMA, the accepted
1,975,000,000,000-byte total-object ceiling, explicit 1.5 GB/s useful-tensor
target per drive, persistent source/crop/channel views and ordered async
edits. Preserve current ten-slot ownership and one backing per payload.
The active plan's 1.125 minimum/1.75 stretch is distinct from the 1.5 target.
Both lanes on the 4070 SUPER share its x4 path with communication/capture.
Measure useful simultaneous throughput, not just host-copy bandwidth.
Maintain unequal-batch single-device loss/optimizer/AMP/EMA/accumulation parity,
balanced memory/compute, write-only P2P, default applicable global SyncBatchNorm,
unchanged LayerNorm and optional quality-gated alternating normalization.
Raw-region admission remains false. Do not claim application DMA/DDP success.
