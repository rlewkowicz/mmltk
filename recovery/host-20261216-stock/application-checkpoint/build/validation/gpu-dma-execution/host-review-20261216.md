# Host recovery and BIOS handoff — 2026-12-16

## Stock reboot result

Boot `5dfd0920-6177-44e5-b56d-d0d9eb39f580` verified stock 7.3.9, driver
620.85.02, the desktop, exact direct-root resume and `atum-bastion` running
from its managed save. All four mounted UUIDs, physical identities and
partition sizes match; Btrfs counters are unchanged and SMART media errors
are zero. Storage/cleanup were not repeated and dataset was preserved.

The full BIOS variable matches the candidate after reboot; immutable is set
and the pending marker is cleared. The write is COMPLETE. Never repeat it.
The empty CPU root branch disappeared. A five-second, 64 MiB reusable pinned
H2D probe still measured PCIe4 x8 on the 3090 Ti (12.9869 GB/s), and PCIe3 x4
on the 4070 SUPER (3.32229 GB/s). Both full-pattern roundtrips passed. These
are link observations, not file/capture DMA or sustained application results.
The x16 capability has not translated into an x16 negotiated link. Physical
placement/riser information is pending; no additional firmware write is justified.

GPU UUIDs are unchanged, but the 4070 SUPER moved from `0000:09:00.0` to
`0000:08:00.0`. Address 09:00.0 now belongs to an NVMe controller. Only the live
exporter PCI list in `platform/gpu-dma/sources.lock.json` was updated; prior
source WIP and all frozen historical evidence remain. `./mmltk --gpu-dma build`
completed successfully at 14:12:38 UTC after 1914 seconds, using the prepared
stock source request. Candidate `7.3.9-200.fc44.mmltk.2dd89fb1.x86_64` has
manifest SHA-256 `772a6b6bdc873887c6622301a455df3ac24cd41a6f2d3da356cb45ad65236e90`.
All 5196 package file hashes and current source/live GPU identities passed.
The authoritative action result is
`/optimize-drivers/state/actions/20261216T134044.187427Z-build-dma-current-topology/result.json`;
the package inspection receipt is `package-build-verification.json` in the
current host boot review. `host-topology-build-20261216.log` is the complete
log-query copy. No new package has been installed, enrolled or trial armed.

Build completion is not warning-free acceptance. Preserve the 11930 objtool
warning records (primarily NVIDIA naked-return / MITIGATION_RETHUNK), NCCL
compiler warnings and configure diagnostics for owning validation. The linked
host report reviews dated NVIDIA reports and their version mismatch. Do not
disable CPU mitigations or skip objtool as a shortcut. Runtime qualification
for this candidate remains open.

Build-cost observation: changing only the exporter PCI address invalidates
the shared source-lock fingerprint and recompiles NCCL, dependent development
images and ONNX Runtime before rebuilding the kernel package. Preserve exact
artifact provenance; consider separating runtime device metadata from binary
source inputs in the owning performance work, rather than bypassing cache or
identity checks. This is not a reason to restart completed application stages.

The enrolled wrapper preflight passed despite the stale PCI list. It proves
stock recovery prerequisites, not current topology equality. Owning validation
must cover a renumbered GPU and refusal before arming an unmatched package,
as well as restore→fresh one-shot lifecycle. Do not hand-edit enrolled files.
The exact-kernel optional gpu-unlock DKMS exclusion for
`7.3.9-200.fc44.mmltk.2dd89fb1.x86_64` is prepared and syntax-checked;
`candidate-dkms.json` records its hash and absent later overrides. Verify it
before trial. Its next-boot behavior is untested and other releases need
their own reviewed exclusion.
Keep stock saved_entry and use only the wrapper's one-shot path after checks.
Do not run kernel --reboot, which currently requires a persistent trial default.

Replacement boundary: `platform/gpu-dma/host/install:59` reuses the initial
enrollment transaction. Changed-package replacement lives in
`host/upgrade:606` (`enroll_upgrade`), reached by `activate` at line 675.
That activation also installs/prunes stock packages and calls
`activate_default`; it is not a stock-preserving one-shot replacement command.
Owning validation must provide and exercise the supported changed-package
replacement after a completed stock restore, preserving old receipts and
stock saved_entry, before the wrapper arms the new candidate. Do not invoke
those internal functions manually or remove ownership receipts to force an
initial enrollment. A rebuilt package alone does not close this boundary.

Use the measured path limits when evaluating four lanes and communication:
the two lanes on the 4070 SUPER share its x4 link with gradient/capture traffic.
Host-copy figures do not replace actual useful-tensor or simultaneous-route
measurements. The 1.5 GB/s per-drive goal, unequal-batch math and all existing
quality gates remain unchanged.

Complete stock-boot evidence is in
`/optimize-drivers/docs/postboot-20261216-stock.md` and
`/optimize-drivers/state/postboot-review/5dfd0920-6177-44e5-b56d-d0d9eb39f580/`.
The following section records the earlier custom boot and its restore.

## Earlier custom boot and recovery preparation

Host review belongs to `/optimize-drivers`; it does not complete or replace
this repository's active Final Validation. Preserve the current source/WIP,
both actionplans and all validation evidence. The earlier custom-boot review
changed no README or source code; the later PCI pin correction is recorded
above. The old eleven-stage harness result is historical.

Boot `e497d344-05c4-4023-b3cc-66d443f1c964` loaded custom kernel
`7.3.9-200.fc44.mmltk.fee8efb4.x86_64`, NVIDIA `620.85.02`, package
`8c04f9a3b68f1d2764036d7faaa207712f949a976f1ec645c6083d23f1b9fbcd`.
`mmltk --gpu-dma check` and `verify` passed for package/live module identity,
desktop and root resume. No physical memory/capture/file-DMA fixture was run
in that review. `restore` then passed and revoked live verification. Its
pre-reboot status was restored, unarmed, reboot_required=true, qualified=false.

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
Its arm() requires a stock boot; that recovery reboot is now complete above.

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
protection restored. The subsequent stock reboot verified persistence and
measured link width, as recorded above. Never repeat the write. That reboot
changed GPU/NVMe numbering; use the UUID mapping and package work above before
any new trial. No CPU power tuning.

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
