# Current continuation — BIOS write completed, stock recovery reboot pending

Authoritative review: `/optimize-drivers/docs/postboot-20261216.md` and
`state/postboot-review/e497d344-05c4-4023-b3cc-66d443f1c964/review.json`.
Read `state/storage-reclaim-current` as well. Preserve the exact conversation
`01a270b0-5b4b-7771-a093-3d60616bab95`, root terminal, `/optimize-drivers`.

**Do not repeat completed partitioning, formatting, resizing, cleanup or EFI
writes. Preserve `/home/ryan/Repos/win/cplusplusloader/dataset`.** Storage and
reviewed container cleanup were completed December 14. Four ext4 UUID mounts,
parent serials, GPT/kernel geometry, unchanged Btrfs counters and zero SMART
media errors were verified again December 16. No storage operation is active.
Current dataset presence was checked; do not claim a new inventory/payload
hash. Original recovery evidence remains in
`state/storage-recovery-20261214T155715Z`.

## Immediate next boot

Expected stock kernel: `7.3.9-200.fc44.x86_64`, NVIDIA `620.85.02`.
GRUB saved_entry is
`d102889e083e4ceeb76f1cc2d62d97a2-7.3.9-200.fc44.x86_64`, no next_entry.
This is the required **stock recovery boot**, not a newly armed DMA trial.
Check live kernel, GDM/graphical.target, exact direct-root resume, both GPUs,
the four UUID mounts, kernel health and all pending markers. Check that VM
`atum-bastion` (UUID `76ef78c4-00c9-4769-97e7-c03c8a194459`) resumed its managed
save; use `virsh start atum-bastion` only if it remains off with a valid save.
Do not discard saved VM state. Reboot receipt records whether managed save
and scheduling actually completed.

The authorized BIOS lane change was **APPLIED ONCE** at 2026-12-16 13:27:34 UTC
on boot `e497d344-05c4-4023-b3cc-66d443f1c964`:
`/var/lib/optimize-drivers/firmware-plans/f091fe05a3f646848479ed74d9b67536/plan.json`.
Only Setup payload 0xcb8 (whole-file 0xcbc) changed X8/X8=1 to Auto/full-x16=0.
One complete 3359-byte write returned success, full runtime readback matched,
and immutable protection was restored. `active.json` is intentionally pending
reboot verification. **VERIFY ONLY; NEVER APPLY AGAIN.** Run
`scripts/firmware-settings verify <that plan>` after confirming boot ID changed.
The expected full-variable SHA-256 is
`c9841966ed80ff001264ca363ec638abb1ee07561e830113427a43fb0b96ef9b`.
Before-write SHA was `f01225285b2ecac5d8c13d3aeffabde50c2ca68c0c0dc1a4f49e47b096814a7d`.
If readback differs, retain evidence and investigate; no automatic retry or
rollback. Verify the 3090 Ti/root-port actual width; it was x8, max x16 before
reboot, with the second CPU branch empty. Lower 4070 SUPER is physically PCH x4.
Fast Boot is already disabled; no repeat. No CPU power tuning.

PCI bus numbering may change when the empty CPU branch disappears. Rediscover
GPUs by UUID and SSDs by serial/PARTUUID. 3090 Ti UUID is
`GPU-53a65b68-218f-c423-e51f-8f070ceb8312`; 4070 SUPER UUID is
`GPU-04b3c307-36b3-2b33-1680-d756bd4d9726`. The new DMA package pins old BDFs
01:00.0 and 09:00.0. Do not arm it against stale topology or hand-edit enrolled
artifacts. Update/build/enroll using the application wrapper workflow if needed.

## New kernel/package recovery

Previous running custom kernel:
`7.3.9-200.fc44.mmltk.fee8efb4.x86_64`, package
`8c04f9a3b68f1d2764036d7faaa207712f949a976f1ec645c6083d23f1b9fbcd`.
Package hashes, loaded modules, BAR/identity inventory, desktop and root
resume passed. No physical DMA fixture ran during this host review. Restore
then revoked live admission without unloading the desktop driver. Qualified
remains false. Its old persistent-default trial was closed and the obsolete
default marker archived under the helper's exclusive lock, after exact stock
hash/readback checks. See `/var/lib/mmltk-dma/history/closed-default-e497d344-05c4-4023-b3cc-66d443f1c964/`.
Do not recreate or requalify that closed nonce.

The new helper arms a trial only from stock. After recovery, topology and
firmware verification, future planned DMA trials use `./mmltk --gpu-dma trial`
and exactly one `mmltk-dma` next_entry, retaining stock saved_entry. The old
7.3.6/7.2.9 entries are gone; do not use legacy `check-reboot`,
`restore-normal-boot` or old campaign selectors for this new package.
Recovery timer remains enabled. Actual watchdog reset is unproven and local
logs cannot guarantee the last messages of a complete lockup.

DKMS's only failure was optional gpu-unlock auto-build without custom headers.
Exact-kernel override `/etc/dkms/gpu-unlock-2.0.0-7.3.9-200.fc44.mmltk.fee8efb4.x86_64.conf`
now has AUTOINSTALL="no"; DKMS restart passed. Stock auto-build behavior remains.
Do not install unrelated headers or load unqualified gpu_unlock on the custom
kernel. Current desktop and all system services were healthy before restart.

The historical eleven-stage campaign completed on previous kernels/boots and
is disabled. Its 11/11 results do not qualify this new application/kernel.
All 13 offline firmware tests and repository syntax checks passed this review.

## Application validation and performance handoff

App HEAD is `db67d4d250ac59dbafc955b610a98a273082e4e4` with existing kernel
maintenance WIP. Preserve it. The app already advanced to implementation plus
pending **Final Validation**; do not overwrite its active actionplan with the
historical queued plan or claim source implementation is physically qualified.
New evidence is in `build/validation/gpu-dma-execution/host-review-20261216.md`.

Retain seekable uncompressed Tensor13, configurable drive splits, strict disk
and capture DMA, GPU numeric targets, 1,975,000,000,000-byte total object ceiling
including metadata/padding, source/crop/channel views and asynchronous edits
ordered before destructive writes. Preserve the current ten persistent source
slots per GPU and one backing per payload; do not invent a new global single
buffer. Saved queue requests 1.5 GB/s useful tensors per drive (6 aggregate).
The active plan separately has a 1.125 minimum and 1.75 stretch; report against
the requested 1.5 target explicitly. None is measured/qualified by this review.

Unequal batches require single-device loss/optimizer/AMP/EMA/accumulation
parity, balanced memory/compute, custom write-only P2P, applicable global
SyncBatchNorm by default, and unchanged LayerNorm. Alternating normalization
is optional and quality-gated. Four-worker/two-GPU DDP needs real validation.
Current mounted ext4 files are admitted targets; raw-region admission remains
false. No compiler formatting/resizing, silent sample dropping, host fallback
counted as strict DMA, or repeated cleanup. Follow app AGENTS/wrapper rules.
