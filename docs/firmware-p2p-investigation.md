# BIOS1504 peer-read investigation

Reviewed 13 December 2026. Scope: read-only live checks, official firmware extraction,
source review, and an offline setting candidate. No EFI/SPI/PCI register was written,
no driver was loaded, and no restart was requested by this investigation.

**The hidden P2P setting is now traced to an exact register update. For the 3090 Ti's
CPU root port it preserves bit 26, so it is not an identified peer-read unlock.**
There is a technically bounded one-byte firmware-policy trial available, but its
predicted change concerns the already-working write path and atomic-request policy.
An arbitrary bit-26 write or modified FSP image is not justified by the evidence
obtained so far. The related public negative experiments do not establish that
every possible setting on this particular board must fail.

## Platform and current observations

The live DMI identity is ASUSTeK ROG STRIX Z690-A GAMING WIFI D4, BIOS1504 dated
2022-05-24. The campaign identifies an i9-12900K, with the 3090 Ti at `01:00.0`
under CPU root `00:01.0` and the 4070 SUPER at `09:00.0` under PCH root `00:1c.4`.
This review used boot `ca8c6a7a-6696-4e84-89cd-3022740f8846`.

The campaign's distinguishing result is successful 4 MiB GPU writes in both
directions but `ffffffff` from the strict 16-byte peer-read check. That pattern
persists across IOMMU-disabled and verified identity-domain configurations.
Those results are described in [the peer-read review](p2p-readback-review.md);
they were not rerun by this firmware worker.

At 22:43:52 UTC, read-only `setpci` commands returned:

| BDF | PCI DWORD offset D0 | Role |
|---|---|---|
| `0000:00:01.0` | `0e008077` | 3090 Ti CPU root |
| `0000:00:06.0` | `0e008077` | CPU storage root |
| `0000:00:1c.4` | `0e008011` | 4070 SUPER PCH root |

The same offset does not establish identical semantics on different controllers.
The durable command record is
[`20261213T224351.967970Z-firmware-p2p-register-readonly`](../state/actions/20261213T224351.967970Z-firmware-p2p-register-readonly).

## Exact option mapping

The official1504 capsule SHA256 is
`becce88c111f4683d5af491c3fd6efc1356afd4c1215832f736335d7eabaacdd`.
It was extracted offline with the existing UEFIExtract A77 tool. The matching
1504 IFR, rather than a newer BIOS's offsets, supplies these mappings:

| CPU port index | IFR form / physical association | P2P payload byte | ACS payload byte | Current values |
|---|---|---|---|---|
| 0 | Root Port1 / M.2_1 / D6:F0 | `0x3e4` | `0x33f` | P2P0, ACS1 |
| 1 | Root Port2 / PCIEX16(G5) / D1:F0 | `0x3e5` | `0x340` | P2P0, ACS1 |
| 2 | Root Port3 / D1:F1 on desktop CPU | `0x3e6` | `0x341` | P2P0, ACS1 |

The relevant variable is
`SaSetup-72c5e28c-7783-43a1-8767-fad73fccafa4`,1177 payload bytes plus the four-byte
efivarfs attribute prefix. P2P uses enum0 disabled/default and1 enabled. For the
3090 slot the question is `0x94f`, form `0x27d1`; its efivarfs **file** byte is
`0x3e9`, not payload offset `0x3e5`. ACS for that port is question `0x93c`.

The forms and policy consumers agree on the index. The PCH root is a different
controller family; these SaSetup fields do not configure `00:1c.4`.

## Shipped-code trace

Two official-capsule modules were identified by their SaSetup and CPU PCIe policy
GUID references:

| Module | SHA256 |
|---|---|
| Policy TE, GUID`CE19678F-3F08-4E81-A1F3-1886CA13ADA7` | `504ebf5ed3cff2b34fd32a18692ce1cdc2aa3146781cf634e2c21727c3473e81` |
| SiInitFsp PE, GUID`80A845AC-210F-43B0-995B-477BE41AB4E8` | `87ce56822c815301878bea194488a714217cf6c6febc8fd385d789a3cd82df8e` |

REA's GNU objdump operation produced complete, unchanged-artifact disassembly.
GNU objdump cannot directly admit TE; the exact `.text` bytes were wrapped in an
ELF32-i386 analysis object at their original RVA. The original TE, byte-identical
text extract, wrapper, and coordinate conversion are retained. This wrapper is
an analysis artifact, never a firmware candidate. No Ghidra installation or OS
package change was needed.

1. Policy RVA`0x622e–0x623a` obtains CPU config GUID
   `9749a5fb-9130-44f0-8f61-dbff8ef2cac7`, saving its pointer at final `esp+0x50`.
2. RVA`0x62d5–0x62f8` reads1177 bytes of SaSetup. Accounting for56 bytes of earlier
   arguments still on the stack at the buffer LEA, its final buffer is `esp+0x88`.
3. The CPU-port loop at `0x697a` uses stride`0x1f0`. RVA`0x6aef` reads
   `[esp+port+0x46c]`, therefore `SaSetup[0x3e4+port]`. RVA`0x6af7–0x6b01`
   transfers its low bit into bit4 of `CPU-config+0x2c+port*0x1f0`.
4. SiInitFsp RVA`0xbe4c–0xbe51` obtains that same config GUID into global`0x3843c`.
   RVA`0xb259–0xb26d` selects `config+0x1c+port*0x1f0`.
   RVA`0xb395` checks its byte`+0x10`, bit4: the same policy location.
5. SiInitFsp helper`0x4ef1` maps index1 to device1,function0; helper`0x4f59`
   constructs its PCI address. Helper`0x4f85` returns controller type1 for index1.
6. RVA`0xb390–0xb3d2` builds the masks below, adds PCI offset`0xd0`, and calls
   helper`0x11c1c`. Its `0x11c34/0x11c3a` instructions AND the old DWORD and OR
   the selected value before the write helper.

| Setting / controller | AND mask | OR value | Result from live `0e008077` |
|---|---|---|---|
| P2P disabled | `fe7fef88` | `0e000077` | `0e008077` |
| P2P enabled, D1 family | `f47fef88` | `00000077` | `04008077` |
| P2P enabled, D6 family | `f07fef88` | `00000077` | `00008077` |

For D1, enabled policy clears25 and27 but **preserves26**. This is an observed
distinction in the OEM code, not a deduction from the menu label. It does not
establish why Intel selected this distinction, the register's hardware reset
value, or every possible later consumer of the policy.

The public Intel common policy structure names this bit `EnablePeerMemoryWrite`.
The CPU wrapper supplies12 bytes before that common structure; its bit placement
matches the binary trace. These EDK II headers were added16 September2023, after
BIOS1504, so they corroborate meaning and layout rather than prove OEM source
identity. [Intel common policy header](https://github.com/tianocore/edk2-platforms/blob/5506afd1ed7c6d2f7b16a11d7883b19744c42b39/Silicon/Intel/AlderlakeSiliconPkg/Include/ConfigBlock/PcieRp/PcieConfig.h),
[CPU policy wrapper](https://github.com/tianocore/edk2-platforms/blob/5506afd1ed7c6d2f7b16a11d7883b19744c42b39/Silicon/Intel/AlderlakeSiliconPkg/Include/ConfigBlock/CpuPcieRp/Gen4/CpuPcieConfig.h).

Historical Intel FSP headers available by11 May2022 already expose
`CpuPcieEnablePeerMemoryWrite` and `CpuPcieRpPeerToPeerMode[4]`. That package is
for Alder Lake **IoT** SKUs; its UPD offsets must not be transplanted into the ASUS
client image. Current Alder Lake FSP directories point toward newer Raptor Lake
packages, making version selection particularly important.
[Historical Intel header](https://github.com/intel/FSP/blob/08c041dba1cec1de01ed110e2d9abd3f0286d2cb/AlderLakeFspBinPkg/ADL_IOT/Include/FspsUpd.h).

## Register meaning and CPU limits

Intel desktop datasheet767626 v1.3,13 July2023, documents these D6:F0 CCFG fields:

| Bit | Documented field | Effect of1 |
|---|---|---|
| 25 | Upstream Posted Memory Write Peer Disable / UPMWPD | Bypasses peer decode for posted writes |
| 26 | Upstream Memory Read Peer Disable / UMRPD | Bypasses peer decode for memory reads |
| 27 | Upstream Atomic Request Peer Disable / UARPD | Bypasses peer decode for atomic requests |

All three are marked RW; they are not the lock fields described for bits30–31.
**That page belongs to D6:F0.** D1's published register list does not supply an
equivalent CCFG definition. Therefore “D1 bit26 is UMRPD and is safely writable”
is still an inference, not a verified exact-port specification. The PCH sample
is likewise not decoded using this CPU table.
[Intel D6 CCFG definition](https://edc.intel.com/content/www/us/en/design/publications/12th-generation-core-processor-datasheet-volume-2-of-2/channel-configuration-ccfg-offset-d0/).

The same desktop datasheet describes PCH/DMI-originated writes into PEG memory
as supported, including capture-card use, while peer reads outside DRAM receive
unsupported completions. This is directly relevant to the current CPU/PCH route.
It also restricts PEG-originated writes; our successful write measurements are
broader than that specification, so documentation is not substituted for measured
behavior. It does not identify an unlock for the failing reads.
[Intel address-decode rules](https://edc.intel.com/content/www/us/en/design/publications/12th-generation-core-processor-datasheet-volume-2-of-2/Chapter-2/).

## ACS is a separate control

The same policy module copies `SaSetup[0x33f+port]` into bit3 at
`CPU-config+0x28+port*0x1f0` (`0x6a05–0x6a17`). For D1, SiInitFsp calls
`0x1620d`; at `0x164ce` it tests that bit. The enabled branch constructs PCIe
extended-capability ID`0x000d`, version1, at PCI offset`0x220`. The disabled
branch writes zero there. The nearby `+0x224` read/write preserves the sampled
capability DWORD; this excerpt does not directly clear ACSCTL redirection bits.

Thus this BIOS field controls ACS capability exposure. It is not evidence of an
independent root-fabric peer-read permission. Linux can subsequently program ACS
controls. Removing redirect requirements can help endpoints sharing a switch;
both GPUs here still require the CPU/PCH fabric route. Do not combine an ACS
change with the first P2P-policy trial, as doing so would lose attribution and
alter isolation without establishing a read-path fix.

## Documented firmware experiments

CaskLogic's public investigation,20–28 October2026, traced a closely related
SaSetup→CPU policy→CCFG chain on an MS-01 i9-12900H. It then tested policy and FSP
changes, including clearing the preserved D1 bit26 and changing TCSS bits25–27;
its qualified reads still returned `ffffffff` and the project explicitly remains
unresolved. Its source helped locate the homologous routine here, after which
this1504 image's own bytes and offsets were checked independently.

That machine's external GPU sits behind TCSS/USB4, unlike this board's PCH slot.
Its failure is therefore a useful negative lead, not proof that this PEG/PCH
topology cannot improve. The repository's firmware images are not ASUS images
and are not applicable to this board. Its CPU-MMIO relay is host initiated and
does not satisfy the campaign's strict GPU peer-read requirement.
[Technical summary](https://github.com/PieroBorgatta/CaskLogic-PCIe-P2P-Lab/blob/09fe36f73a0a1b93abfdb19aee91d258d429c29f/docs/technical-summary.en.md),
[D1 policy analysis](https://github.com/PieroBorgatta/CaskLogic-PCIe-P2P-Lab/blob/09fe36f73a0a1b93abfdb19aee91d258d429c29f/archive/p2p-tcss-bit-tests-20261021/firmware-analysis-d1/D1-P2P-analysis.md).

## Concrete optional policy trial and recovery

An offline candidate was generated from the live variable at22:47:33 UTC:
[`trial-plan-readonly.json`](../state/firmware-p2p/trial-plan-readonly.json).
Only payload`0x3e5` changes0→1. The entire1181-byte candidate and original are
saved under `state/firmware-p2p/`, mode0600, with hashes. They are **not** an
applied transaction. At that point the guarded writer did not accept this field;
this firmware investigation did not extend its allowlist.

Later preparation by the parent campaign added only the exact CPU PEG P2P enum
to the inspector and guarded writer, plus read-only inspection of that port's
ACS value. The parent reports a quarantine guard and 11 passing offline
transaction tests. Its separately generated
[guarded plan](/var/lib/optimize-drivers/firmware-plans/1a7901f9273e4da2b5d40cdc4d80a4db/plan.json),
created at22:55:05 UTC, has status `planned-no-firmware-write`. The plan's board,
BIOS, offset, and before/after hashes were independently read and match this
investigation's candidate exactly. This records preparation, not an applied
firmware change or evidence of a peer-read fix.

The most defensible purpose of this optional A/B is to close the previously
untested OEM P2P-policy gap and verify its actual boot effect. It is not a
predicted cure for peer reads: the exact branch leaves26 set, and bidirectional
bulk writes already work. This investigation recommends the software write-only
transport work as the stronger current path, while retaining this explicit
firmware experiment for campaign review.

If the parent campaign chooses this one-variable trial:

1. Add only this exact1504 field to the existing inspector and guarded writer,
   then review and lint those edits. Require the exact board/BIOS, payload size,
   attributes, current value, whole-variable hash, and no active transaction.
2. Create a fresh plan through that writer. Confirm only file offset`0x3e9`
   differs. Preserve ACS, the other ports, all power settings, and the completed
   Fast Boot transaction. Submit the complete variable once, restoring its
   immutable flag and requiring full readback. Do not retry an ambiguous write.
3. Keep stock GRUB recovery as persistent default. Only a clean, planned trial
   restart selects the prepared diagnostic entry. Its first read-only gate must
   verify SaSetup persistence and D1 CCFG. Predicted CCFG is`04008077`; a different
   effect stops the new experiment for review. The bounded write/read pair check
   must retain exact payload comparison and no host-memory fallback.
4. A kernel crash, unsafe timeout, incomplete DMA cleanup, or unexpected firmware
   result retains stock recovery. A stock kernel cannot undo a pre-OS firmware
   failure: physical setup/Clear CMOS remains the recovery path in that case.
5. If no useful improvement is measured, plan disabled from the then-current
   reviewed live SaSetup blob and use the same guarded whole-variable process.
   Never replay a stale full-variable backup over unrelated changes. Verify
   persistence and CCFG again after the recovery restart.

No modified FSP/SPI candidate is recommended. Proving a direct bit26 intervention
requires an Alder Lake **D1** definition or equivalent compelling silicon-level
evidence, its runtime/lock conditions, and a rationale for both directions across
the PCH fabric. Altering CPU multipliers, memory timing, or unrelated BIOS locks
does not address the demonstrated failure and remains deferred.

## Bounded follow-up: exact D1 bit26 contract

A second read-only review on 13 December 2026 specifically searched for an
Alder Lake desktop D1:F0 definition and a trustworthy statement of bit26's
changeability or effect. It did **not** find one in the audited sources. This
is a coverage-limited result, not proof that no private Intel register contract
exists. The optional OEM-policy trial above remains distinct from an unsupported
direct bit26 intervention.

The following checks sharpen the evidence:

| Source and date | What it establishes | What it does not establish |
|---|---|---|
| Intel-maintained Slim Bootloader, commit `3bbfe44`, 11 February 2022 | Alder Lake CCFG is at `0xd0`; the public header exposes UNRS bits6:4 and the source changes that packet-splitting field | No definition or write for bit26. The commit says it was verified on ADL-P RVP, not the desktop D1 port |
| Public Intel EDK II Alder Lake headers, added 16 September 2023 | The traced policy field is named for peer memory writes | No direct D1 CCFG bit26 access contract |
| Historical Intel FSP header available 11 May 2022 | Peer-write/P2P UPD settings existed before BIOS1504 | Their names or offsets do not establish another hardware read-enable |
| Coreboot and CHIPSEC scoped searches, checked 13 December 2026 | No applicable UMRPD definition located; the CCFG hits checked in coreboot's ADL source were unrelated GPIO names | An indexed-search miss is not exhaustive firmware coverage |

The Slim Bootloader source and its original commit are particularly useful
because they predate BIOS1504 and come from Intel contributors. They still stop
short of the missing field.
[ADL register header](https://github.com/slimbootloader/slimbootloader/blob/3bbfe44bec72931e8088e2bdd7af417589003e3e/Silicon/AlderlakePkg/Include/Register/PcieSipRegs.h),
[ADL root-port source](https://github.com/slimbootloader/slimbootloader/blob/3bbfe44bec72931e8088e2bdd7af417589003e3e/Silicon/AlderlakePkg/Library/PcieClientRpLib/PcieClientRpLib.c),
[dated Intel contribution](https://github.com/slimbootloader/slimbootloader/commit/3bbfe44bec72931e8088e2bdd7af417589003e3e).

A third-party Elkhart Lake reference-code mirror, published 20 August 2021 with
2018–2019 Intel copyright headers, names UMRPD as bit26. Its CPU initialization
source leaves clearing that bit as an unimplemented TODO. This is an older-family,
unverified distribution with an Intel confidentiality notice, not an authenticated
Alder Lake desktop release or a demonstrated fix. It is recorded as a historical
lead only; no source or offset from it was applied.
[Historical source location](https://github.com/jmpoep/ElkhartLake_Silicon_reference_and_Platform_Sample_Code/blob/b0149682f932de6bb88199814f9885abcdb97579/Intel/ClientOneSiliconPkg/IpBlock/CpuPcieRp/LibraryPrivate/PeiCpuPcieRpInitLib/PeiCpuPcieRpInitLib.c).

CaskLogic's raw records add a distinction between modifying a saved bit and
fixing a transfer. On that 12900H machine, runtime clear attempts left D1 CCFG
unchanged both before and after enabling its P2P option. An early FSP change later
produced a cleared bit26, but their qualified reads still failed. Thus even their
related controller did not provide a demonstrated runtime bit26 unlock. These
measurements cannot establish writability, lock timing, or functionality on this
12900K. Their own static evidence explicitly leaves D1 hardware semantics
unproven.
[Runtime attempts](https://github.com/PieroBorgatta/CaskLogic-PCIe-P2P-Lab/blob/09fe36f73a0a1b93abfdb19aee91d258d429c29f/archive/gpu-followup-20261020/p2p-driver/ccfg-writability.json),
[post-policy readback](https://github.com/PieroBorgatta/CaskLogic-PCIe-P2P-Lab/blob/09fe36f73a0a1b93abfdb19aee91d258d429c29f/archive/gpu-followup-20261020/firmware-mod/ccfg-readbit-after-enable.json),
[static evidence limitations](https://github.com/PieroBorgatta/CaskLogic-PCIe-P2P-Lab/blob/09fe36f73a0a1b93abfdb19aee91d258d429c29f/archive/p2p-tcss-bit-tests-20261021/firmware-analysis-d1/D1-evidence.json).

The Intel Community Z690 thread must also be read critically: the Intel support
reply dated 4 July 2022 interprets P2P as networking. That answer supplies no
PCIe-register evidence, even though the original poster's analyzer observations
are relevant leads. It is not used to support a hardware-register conclusion.
[The actual support reply](https://community.intel.com/t/p2p-capabilities-of-the-alder-lake-z690-platform/107907/5).

Dated source identities, original blob hashes, scope, and search limitations are
saved in the [follow-up manifest](../state/firmware-p2p/references/bit26-followup-manifest.json).
This follow-up performed no live hardware tests or firmware/register changes.

## Evidence and validation limits

- [REA SiInitFsp evidence](../state/firmware-p2p/rea-SiInitFsp-disassemble.json):
  `ev_05c6b318f7be6c575afba43881f4e663a1e2ffb2562c24fb2533f2f771dbb4f0`.
- [REA derived TE-text evidence](../state/firmware-p2p/rea-CpuPolicyCandidate-text-disassemble.json):
  `ev_5f7cafe05c17cd1ab80190f97c4924a0cc81784450316cad496da30a0369d967`.
- [TE conversion provenance](../state/firmware-p2p/CpuPolicyCandidate.text.provenance.json),
  [module inventory](../state/firmware-p2p/sa-cpu-config-modules.json),
  [reference versions](../state/firmware-p2p/references/manifest.json).
- [Offline verifier](../state/firmware-p2p/verify-trace.py) and
  [passing output](../state/firmware-p2p/trace-validation.json):32 byte anchors,
  module hashes, exact text extraction, offset arithmetic, and masks checked;
  Python compilation passed. This validates the static reconstruction, not P2P.

The source is the official1504 capsule, matched to live DMI version and IFR-sized
NVRAM. No complete live SPI comparison was made, so this report does not attest
that every installed firmware byte equals the vendor capsule. Static analysis
does not prove every runtime branch or later overwrite. Bit26's exact D1 semantics
and a working peer-read workaround remain unresolved.
