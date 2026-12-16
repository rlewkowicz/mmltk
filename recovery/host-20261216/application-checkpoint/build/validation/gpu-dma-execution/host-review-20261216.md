# Host recovery and BIOS handoff — 2026-12-16

Host review belongs to `/optimize-drivers`; it does not complete or replace
this repository's active Final Validation. Preserve the current source/WIP,
both actionplans and all validation evidence. No README or source code was
changed by this host review. The old eleven-stage harness result is historical.

Boot `e497d344-05c4-4023-b3cc-66d443f1c964` loaded custom kernel
`7.3.9-200.fc44.mmltk.fee8efb4.x86_64`, NVIDIA `620.85.02`, package
`8c04f9a3b68f1d2764036d7faaa207712f949a976f1ec645c6083d23f1b9fbcd`.
`mmltk --gpu-dma check` and `verify` passed for package/live module identity,
desktop and root resume. No physical memory/capture/file-DMA fixture was run
in this review. `restore` then passed and revoked live verification. Current
status is restored, unarmed, reboot_required=true, qualified=false.

The upgrade had selected the experimental entry persistently before runtime
qualification. The user's current host policy retains stock recovery and uses
one-shot trials. Stock `7.3.9-200.fc44.x86_64` is now saved_entry with no next_entry.
Kernel, initramfs and BLS hashes match restore's saved recovery identity; all
four NVIDIA modules match 620.85.02, NVMe is included and Btrfs is built in.

Restore left default.json present, so current_trial() would continue treating
a future one-shot as persistent. After matching the closed trial nonce,
restore success, exact artifacts and GRUB readback, the host archived only
the closed default marker under the helper's exclusive lock. Original bytes
and trial/closure receipts are retained at
`/var/lib/mmltk-dma/history/closed-default-e497d344-05c4-4023-b3cc-66d443f1c964/`.
The enrolled helper was not edited. Add restore→fresh one-shot coverage to
the owning maintenance validation; do not create admission evidence by hand.
Its arm() requires a stock boot, so the host is completing recovery first.

Optional gpu-unlock DKMS autoinstall failed because this custom package has
no kernel-devel tree. The host added an exact-kernel AUTOINSTALL="no" override;
DKMS now starts successfully. Stock behavior is unchanged. Do not synthesize
headers or load optional gpu_unlock without a separate supported qualification.

Storage resizing, formatting and approved cleanup remain complete. All four
mount UUIDs, serials, partition boundaries, unchanged Btrfs counters and zero
SMART media errors were verified. Dataset was preserved. No repeated full
inventory/content-hash claim is made. Raw-region admission remains false.

Separately authorized BIOS change **was applied once** at 13:27:34 UTC:
plan `/var/lib/optimize-drivers/firmware-plans/f091fe05a3f646848479ed74d9b67536/plan.json`,
only X8/X8→Auto/full-x16. Whole-variable runtime readback matched, immutable
protection restored. Persistence/link width require reboot. Never repeat it.
The stock recovery boot will verify it without a stale DMA PCI allowlist.
Rediscover GPU BDFs by UUID after reboot; removing the empty CPU root branch
may change 01:00.0 / 09:00.0 and NVMe numbering. If needed, update/rebuild/re-enroll
the package through its normal workflow before trial. No CPU power tuning.

Keep seekable uncompressed Tensor13 and GPU numeric targets, configurable
shards, the accepted 1,975,000,000,000-byte complete-object budget, strict
file/capture DMA, persistent source views and ordered asynchronous edits.
The saved queue and latest host continuation retain 1.5 decimal GB/s useful
tensors per drive. The active validation plan has a distinct 1.125 minimum
and 1.75 stretch; report the 1.5 target separately rather than treating the
lower minimum as meeting it. Preserve current ten-slot ownership and one
physical landing per payload. Preserve unequal-batch single-device math,
write-only P2P, default global SyncBatchNorm where applicable, LayerNorm, and
quality-gated optional alternate normalization. No throughput, capture or
four-worker DDP acceptance is established here.

Full evidence: `/optimize-drivers/docs/postboot-20261216.md`,
`/optimize-drivers/state/postboot-review/e497d344-05c4-4023-b3cc-66d443f1c964/`
and timestamped host action logs. Local logging cannot guarantee final hard
lockup messages; an actual watchdog reset remains unproven.
