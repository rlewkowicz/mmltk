# Stock recovery and BIOS verification — 2026-12-16

Boot `5dfd0920-6177-44e5-b56d-d0d9eb39f580` runs stock
`7.3.9-200.fc44.x86_64` with NVIDIA `620.85.02`. GDM, the Wayland desktop,
graphical.target and DKMS are active. The root terminal resumed the exact
conversation in `/optimize-drivers` on `/dev/pts/2`, PID 5828. `atum-bastion`
reports **running (restored)**, confirming its managed-save resume. Stock
saved_entry remains selected with no next_entry. No DMA trial was armed.

The four ext4 mount UUIDs, parent SSD serials, data PARTUUIDs and retained/new
partition boundaries all match the saved layout. Historical Btrfs error
counters are unchanged by PARTUUID. All four SSDs report zero critical
warnings, media errors and error-log entries. No storage maintenance is
active. The protected dataset is present; no new full inventory/content-hash
claim is made. No resizing, formatting or container cleanup was repeated.

Docker took about two minutes to finish BuildKit initialization, after the
desktop was already usable. A transient Pi-hole startup health check failed
while its health state was starting; later checks report healthy. The startup
failure remains in the journal. Kernel taint is 12288 (out-of-tree and unsigned
module), with no Oops/warning taint. Stock NVIDIA reports OE and the kernel
logged a waived module-signature warning; this is not a verified signing trust
claim. No GPU Xid or new storage errors were observed during the link check.

## Firmware and actual link result

`firmware-settings verify` passed at 13:36:11 UTC. The **entire** Setup variable
matches the one-byte candidate, its immutable attribute is set, and the pending
transaction marker was cleared. Plan `f091fe05a3f646848479ed74d9b67536` is
complete. Never reapply it or repeat Fast Boot. CPU power tuning remains deferred.

| GPU identity | PCI address after reboot | Link during load | Five-second pinned H2D check |
| --- | --- | --- | --- |
| 3090 Ti / `GPU-53a65b68-218f-c423-e51f-8f070ceb8312` | `0000:01:00.0` | PCIe4 x8 | 12.9869 decimal GB/s |
| 4070 SUPER / `GPU-04b3c307-36b3-2b33-1680-d756bd4d9726` | `0000:08:00.0`, previously 09:00.0 | PCIe3 x4 | 3.32229 decimal GB/s |

The load reused one 64 MiB pinned host allocation and one GPU allocation per
device. Twenty link samples per GPU and complete 64 MiB pattern roundtrips
passed. These are ordinary host-to-device copies used to exercise the links;
they do not qualify disk/capture DMA, application tensors or training.

The empty CPU port 00:01.1 disappeared, as expected after disabling X8/X8.
The root port and 3090 Ti both advertise x16 capability but still negotiate
x8 under load. No NVIDIA RegistryDwords width override is configured. The
exact BIOS 1504 IFR search found the reviewed bifurcation control, with no
separate PEG maximum-width control in that search. A further write is not
justified. Whether the card uses a riser/adapter is awaiting user information.
Physical seating, the card/slot/socket path, or a cold-training issue remain
possibilities, not established causes. A powered-off inspection or controlled
card/slot comparison would distinguish them; no live PCI reset/retrain or
additional BIOS experiment was performed.

[NVIDIA's current nvidia-smi documentation](https://docs.nvidia.com/deploy/nvidia-smi/index.html#gpu-link-information),
checked 2026-12-16, says idle generation and width can be reduced; that is why
the live load check was required. An
[ASUS forum report dated 2026-04-24](https://rog-forum.asus.com/t5/nvidia-graphics-cards/rog-strix-z690-a-gaming-wifi-d4-rtx-4070-ti-stuck-at-pcie-x4/m-p/1146895/highlight/true)
describes this same motherboard still negotiating fewer lanes with Auto.
It has a different GPU, CPU, BIOS 4505 and Windows driver, with no proven
resolution. It is a troubleshooting hint, not a firmware fix for BIOS 1504.

## Package and application handoff

The old enrolled package pins 09:00.0, which now identifies an NVMe controller.
The GPU exporter still selects NVIDIA devices, but that stale list must not
be used as trial readiness. The wrapper's preflight passed despite the stale
list: it checks stock recovery, not live GPU-topology equality. Add coverage
for that distinction to the owning pending validation.

Only the live exporter PCI list in `platform/gpu-dma/sources.lock.json` changed
from 09:00.0 to 08:00.0; prior source WIP and frozen historical evidence were
preserved. `./mmltk --gpu-dma build` completed at 14:12:38 UTC after 1914 seconds,
using the existing stable-kernel source request. The candidate is
`7.3.9-200.fc44.mmltk.2dd89fb1.x86_64`, driver 620.85.02, manifest SHA-256
`772a6b6bdc873887c6622301a455df3ac24cd41a6f2d3da356cb45ad65236e90`.
All 5196 file hashes (776,729,658 bytes), current source inputs and live GPU
UUID/address mappings passed independent inspection at 14:12:53 UTC.
The old enrolled manifest and stock saved_entry remain unchanged; no next_entry
exists. The candidate has not been installed, enrolled, booted or qualified.

The current initial enrollment reuses its ownership transaction; the separate
changed-package upgrade path also installs/prunes stock packages and selects a
persistent experimental default. That is not the required stock-preserving
one-shot replacement. The owning application validation must exercise a supported
replacement that archives prior receipts, retains stock and only then permits a
wrapper-selected one-shot trial. Do not invoke internal upgrade functions or
remove ownership receipts to force enrollment. No upgrade was run here.

The exact candidate's optional gpu-unlock DKMS exclusion was prepared and
syntax-checked at 14:14:14 UTC. Its release-specific file sets AUTOINSTALL=no;
later, more-specific overrides are absent. Stock behavior is unchanged. This
preparation has not been exercised by booting the candidate.

The build is not warning-free: its log contains 11930 objtool warning records,
primarily NVIDIA `naked return` / MITIGATION_RETHUNK messages. A March 30, 2026
NVIDIA collaborator response in [issue 1077](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1077)
describes this warning class in older driver builds; an October 10 follow-up
reports runtime return-thunk warnings with driver 615.71.09. Those reports do
not establish safety or a tested fix for this 620.85.02 / 7.3.9 candidate.
Do not suppress objtool processing or disable CPU mitigations based on them.
Retain warning review and clean runtime/module evidence in pending validation.
NCCL/compiler warnings, configure feature probes and two nonfatal ONNX configure
Git-metadata lookup errors are also retained in the complete build log. No
application correctness or hardening acceptance follows from build exit zero.

Changing only the PCI pin invalidated the shared source-lock fingerprint,
rebuilding NCCL, development images, ONNX Runtime and the kernel package.
The owning performance work may separate runtime device metadata from binary
source inputs while preserving exact provenance; do not bypass identity checks.

Active application Final Validation remains pending. Preserve seekable
uncompressed tensors, GPU numeric targets, configurable drive splits, strict
disk/capture DMA, the 1,975,000,000,000-byte total-object ceiling and explicit
1.5 GB/s useful-tensor target per drive. Preserve current persistent source
slots and crop/channel views, ordered asynchronous edits, unequal-batch
single-device math, write-only P2P, default applicable global SyncBatchNorm,
LayerNorm and quality-gated optional alternating normalization. Host checks
and source/package builds do not establish application DMA or DDP acceptance.

Evidence is under `state/postboot-review/5dfd0920-6177-44e5-b56d-d0d9eb39f580/`
and timestamped `state/actions/20261216T1336*` onward. The link test ran through
the application diagnostic wrapper and retained its source and output.
