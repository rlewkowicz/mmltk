# Firmware inspection and BIOS checklist

Reviewed **2026-12-13** on the actual machine: ASUS **ROG STRIX Z690-A GAMING
WIFI D4**, revision 1.xx, Intel **i9-12900K**, AMI BIOS **1504** built
2022-05-24. ASUS published that BIOS on 2022-06-02. This is the DDR4 board;
images for the similarly named DDR5, Z690-E or Z790 boards are not substitutes.

**Linux BIOS editing has now been demonstrated on this exact board and BIOS.**
Fast Boot was changed from Enabled to Disabled through EFI runtime services,
then verified after reboot against the complete expected variable. Linux's
immutable guard was restored. No motherboard, GPU, SSD or ME firmware image
was flashed, and no CPU MSR was written.

The tools provide read-only inspection of 27 selected settings, a bounded
plan/apply/verify editor for five reviewed settings, and offline image analysis.
Only the Fast Boot write has been qualified through a reboot. The missing
vendor `fwupd`/sysfs setter does not prevent this runtime-variable route; it also
does not imply that every hidden field or firmware protection can be changed.

## Inspect the current settings

```sh
sudo /optimize-drivers/scripts/inspect-firmware-settings
sudo /optimize-drivers/scripts/inspect-firmware-settings --json --snapshot
sudo fwupdmgr get-bios-settings --json
```

The first helper decodes 27 selected settings using the **exact 1504** vendor
image's Setup IFR. It checks motherboard and BIOS identity, variable GUID,
complete variable length and the four-byte efivarfs attribute header. It refuses
these offsets after a BIOS change. Values come from live UEFI variables, not
defaults in the downloaded image. Hidden menu policy does not prove that a
hardware register currently enforces it. Firmware callbacks or OS changes can
alter effective behavior.

`--snapshot` saves the report and private raw variable copies beneath
`state/firmware-settings/`, with UTC time, boot ID, SHA-256 and fsync. This is
**not a full-chip backup** and is not a restore image. The reviewed IFR and
extraction logs are under `state/firmware-review/`; the mapping check passed for
the original 24 fields and rejects mismatched BIOS versions and truncated variables.
The CPU PEG P2P and ACS fields were subsequently checked against the exact IFR
and shipped policy/FSP code; see [the P2P investigation](firmware-p2p-investigation.md).
The eight added recovery/protection fields were tested against already-saved
variable snapshots, without another live firmware read.

`fwupdmgr` currently returns only read-only `pending_reboot=0`. There are no
writeable BIOS attributes. The [Linux firmware-attributes ABI](https://www.kernel.org/doc/Documentation/ABI/testing/sysfs-class-firmware-attributes)
requires board/firmware support; root privileges do not create missing controls.
`efibootmgr` manages boot entries, not the complete BIOS setup menu.

## Settings to keep or review in firmware setup

The table records policy read on this machine, with Fast Boot updated from the
successful post-reboot verification. Other recommended changes remain unapplied.
Menu locations were checked against ASUS's January 2022
[Z690 BIOS manual, E19568](https://dlcdnets.asus.com/pub/ASUS/mb/LGA1700/ROG_STRIX_Z690-E_GAMING_WIFI/E19568_ROG_STRIX_Z690_SERIES_BIOS_Manual_EM_WEB.pdf).
This family manual predates 4701; exact names must be checked again after an update.

| Setting | Current stored policy | Decision for this workstation |
|---|---|---|
| Advanced → PCI Subsystem Settings → Above 4G Decoding | Enabled in both Setup and SA fields | Keep enabled. Runtime BAR1 windows are 32 GiB on the 3090 Ti and 16 GiB on the 4070 SUPER. |
| Re-Size BAR Support | Enabled | Keep enabled. No resize patch is needed for these observed windows. |
| Advanced → Onboard Devices Configuration → PCIe Bandwidth Bifurcation Configuration | Auto; full variable verified after reboot | Changed once on 2026-12-16. The 3090 Ti still negotiates PCIe4 x8 during a five-second transfer; the setting did not establish an x16 link. Do not reapply. The lower GPU remains on chipset PCIe3 x4. |
| Boot → CSM → Launch CSM | Disabled | Keep UEFI boot. |
| Advanced → System Agent → VT-d | Enabled | With `intel_iommu=on iommu=pt`, Linux verified identity domains for both GPUs, xHCI and all four NVMe controllers. All eleven bounded stages passed with this configuration. |
| Control Iommu Pre-boot Behavior | Disable IOMMU | Pre-OS DMA protection is separate from Linux IOMMU activation. Review when updating firmware; it is not a demonstrated prerequisite for this DMA harness. |
| Advanced → CPU Configuration → VMX | Enabled | Keep enabled for virtualization. |
| System Agent → Graphics Configuration → Primary Display | Auto | The 4070 SUPER is current `boot_vga=1`. Preserve that working display path. |
| iGPU Multi-Monitor | Disabled | Enable if an independent Intel UHD 770 recovery display is wanted. Connect and verify a motherboard video output before depending on it. |
| Boot → Boot Configuration → Fast Boot | Disabled; changed from Linux and verified after reboot | Keep disabled while experimenting so POST/setup entry and device initialization remain available. Full-variable persistence was verified; no separate POST timing or BIOS-screen check was performed. |
| System Agent → VMD setup → VMD controller | Disabled | Preserve the current storage topology. All four NVMe drives belong to the live Btrfs filesystem. |
| Ai Tweaker → ASUS MultiCore Enhancement | Auto | For reproducible fault diagnosis, recommend Disabled / Enforce All limits. Avoid unlimited power while investigating DMA failures. |
| PL1 / PL2 manual override fields | Auto / Auto | Linux currently reports 4095 W / 4095 W package limits. These are effectively uncapped policy values, not measured consumption. Review cooling and enforce a deliberate baseline before load tests. |
| CFG Lock / Overclocking Lock | Enabled / Enabled in stored CPU policy | These are distinct from a K-series unlocked multiplier. Their effective MSR state was not read, and no bypass is needed for GPU DMA preparation. |

The i9-12900K is the unlocked CPU SKU; a generic “CPU unlock BIOS patch” is not a
prerequisite. Intel lists **125 W base power and 241 W maximum turbo power** for
this CPU. Its kernel microcode is already **0x3e**, early-loaded over BIOS 0x1f.
Do not apply Raptor Lake-only microcode/CEP advice to this Alder Lake processor.
These are distinct CPUs. [Intel 12900K specifications](https://www.intel.com/content/www/us/en/products/sku/134599/intel-core-i912900k-processor-30m-cache-up-to-5-20-ghz/specifications.html)

Stored settings above are now determined. Fast Boot is the only BIOS setting
changed in this campaign. Full enumeration of every BIOS option, live MSR lock
verification and an independent display recovery test remain incomplete.

## Modifying settings from booted Linux

The exact saved `Setup-ec87d643-eba4-4bb5-a1e5-3f3e36b20da9` variable is
3359 bytes: a four-byte `07 00 00 00` attribute header followed by 3355 bytes
of data. Attribute `0x7` means nonvolatile, boot-service and runtime access.
Its current efivarfs mount is writable, but the file has Linux's immutable flag.
These are separate from firmware write protection. The [kernel efivarfs
documentation](https://docs.kernel.org/filesystems/efivarfs.html) explicitly
supports variable modification and describes the removable immutable guard on
nonstandard variables. The [UEFI runtime specification](https://uefi.org/specs/UEFI/2.11/08_Services_Runtime_Services.html#setvariable)
permits runtime updates of nonvolatile/runtime variables, while still allowing
firmware to reject a write. Attribute `0x7` is eligibility, not proof of acceptance.

The first completed setting change is **Fast Boot: Enabled → Disabled**, exact BIOS
1504 question `0x1391`, Setup payload offset `0x1`, width one byte. Its complete
efivarfs file offset is **5**, not 1. This is an ordinary documented boot option;
it did not require modifying the vendor capsule or disabling BIOS Lock.

The write occurred at **2026-12-13 19:12:27 UTC** on boot
`05ca97db-63bf-439c-b5ae-4c4337563a51`, after the earlier driver-preparation
failure had finished and stock desktop recovery succeeded, with no kernel Oops.
It submitted one 3359-byte variable and obtained an exact runtime readback.
Verification at **19:16:21 UTC**, on the separate boot
`e3bc5bbf-bbd3-4fc1-bdd6-cd577df5626c`, recorded `persisted-after-reboot`,
the original immutable flag restored, and no differences from the candidate.
The pending-transaction marker was cleared.

An independent comparison of the four saved binary files confirmed that only
file byte 5 changed, from 1 to 0; all other bytes, including attributes, were
preserved. The candidate, runtime readback and post-reboot readback all have
SHA-256 `f01225285b2ecac5d8c13d3aeffabde50c2ca68c0c0dc1a4f49e47b096814a7d`.
This demonstrates accepted and persistent stored policy for Fast Boot. It does
not independently measure every effect of that option during POST.

A guarded writer should follow this sequence:

1. Require a kernel without an Oops, completed safe cleanup if this is a
   diagnostic boot, exact board/BIOS identity, expected GUID/length/attributes
   and old value. Reject any unresolved
   previous transaction. Permit only explicitly reviewed fields, with security,
   flash locks, voltage, memory training and storage topology excluded initially.
2. Save the complete original variable, candidate, hashes, identity, boot ID and
   UTC events to a root-only directory; fsync the files and directory before
   changing firmware. Prove that the candidate changes only the reviewed field
   (file byte 5 for this Fast Boot transaction).
3. Compare the current full variable with the planned original immediately before
   mutation. Preserve all attributes and other bytes. Temporarily clear only the
   Linux immutable bit and restore the original flags even if the write fails.
4. Submit the complete attribute header plus payload in **one write call** to the
   existing variable. Do not truncate, delete, append, recreate, seek-and-write a
   byte, or use a partial-write retry loop. An efivarfs write replaces a variable;
   it is not ordinary random-access file I/O.
5. Read back the complete value and compare every byte, recording any firmware
   error or uncertainty. A successful write count alone is insufficient. Stop on
   denial or mismatch; do not automatically disable protections or restore an
   old whole variable over unrelated later changes.
6. Mark the result as stored/pending reboot. Re-read after a separate clean reboot
   and verify the BIOS option's effect before expanding the allowlist.

`scripts/firmware-settings` now provides the separate **plan / apply / verify**
interface. Planning saves full before/candidate files and does not write EFI.
It uses a fixed allowlist and exact-version maps, not arbitrary offsets. The
allowlist currently contains `fast-boot`, `igpu-multi-monitor`,
`multicore-enhancement`, `cpu-peg-p2p` and `pcie-bifurcation`. The latter four have reviewed mappings but their runtime
writes and resulting behavior have not been qualified. The completed Fast Boot
transaction and its evidence are under:

```text
/var/lib/optimize-drivers/firmware-plans/a650cb1222814b38a280f3b0a01fb910/plan.json
```

The prepared, **unapplied** `cpu-peg-p2p enabled` plan is
`/var/lib/optimize-drivers/firmware-plans/1a7901f9273e4da2b5d40cdc4d80a4db/plan.json`.
It changes only SaSetup file byte `0x3e9` (payload `0x3e5`) from 0 to 1.
The traced OEM code predicts CPU root CCFG `0e008077 → 04008077`, preserving
bit 26. It is an available policy experiment, not a demonstrated peer-read fix.
No ACS, clock, power, flash-protection or unrelated field is changed. The writer
also refuses firmware writes while DMA cleanup is quarantined. Eleven offline
transaction tests include the exact P2P byte and that recovery guard.

The graphics-bandwidth proposal is
`/var/lib/optimize-drivers/firmware-plans/f091fe05a3f646848479ed74d9b67536/plan.json`.
It was applied once on **2026-12-16**, boot
`e497d344-05c4-4023-b3cc-66d443f1c964`, after storage, current health and stock
recovery checks. Whole-variable runtime readback matched the candidate and
the EFI immutable attribute was restored. **Full-variable persistence was verified
on stock boot `5dfd0920-6177-44e5-b56d-d0d9eb39f580`; never reapply this transaction.**
The exact IFR question `0x134d`, Setup payload
offset `0xcb8` (whole-file byte `0xcbc`), defines 0 as Auto/full x16 and 1 as
X8/X8. ASUS's family manual page 68 agrees. Its candidate changes only that
one byte, preserving the completed Fast Boot setting and every other byte.
The additional offline tests cover the exact change, reverse candidate, and
refusal while any Btrfs exclusive operation is active. All 13 transaction
tests pass. After reboot the empty CPU branch disappeared, but the 3090 Ti
remained at x8 throughout a five-second PCIe4 transfer, with about 12.99 GB/s
of pinned-host H2D traffic. This does not prove a particular physical fault.
No further firmware write is justified by that observation alone.
The 4070 SUPER moved from 09:00.0 to 08:00.0, verified by its unchanged UUID;
it remained PCIe3 x4 and copied about 3.32 GB/s. Both 64 MiB roundtrips passed.
These are link checks, not disk/capture DMA or application throughput results.
The firmware pending marker is cleared. See
[the stock recovery result](postboot-20261216-stock.md) before preparing a
fresh package/trial against the new PCI addresses.

```sh
sudo /optimize-drivers/scripts/firmware-settings list
sudo /optimize-drivers/scripts/inspect-firmware-settings
```

To inspect the completed transaction again:

```sh
sudo /optimize-drivers/scripts/firmware-settings verify /var/lib/optimize-drivers/firmware-plans/a650cb1222814b38a280f3b0a01fb910/plan.json
```

If a plan's full-variable hash no longer matches, create and review a new plan;
do not force an obsolete snapshot onto the variable. Once a transaction has an
uncertain outcome, inspect its logs before another attempt. For a future change,
use `plan` with the reviewed setting name and value, inspect the saved before/
candidate difference, then `apply` with that new plan path and `verify` after
reboot. Apply does not reboot automatically. The completed Fast Boot plan must
not be replayed: its original-value guard should reject the now-changed variable.
Planning `fast-boot disabled` now also correctly reports that no write is needed.

The original `plan.json` describes the pre-write proposal and is retained
unchanged. `transaction.json` records runtime submission; `verification.json`
records the later persistence result. Read them in that order when assessing
status rather than treating the original proposal's flags as the final result.

Upstream **Linux v7.3.6**, matching this kernel's base version, was checked and
saved on 2026-12-13: [efivarfs/file.c](https://github.com/gregkh/linux/blob/v7.3.6/fs/efivarfs/file.c)
and [efivarfs/vars.c](https://github.com/gregkh/linux/blob/v7.3.6/fs/efivarfs/vars.c).
The write handler consumes four attribute bytes and submits the remaining buffer
through `SetVariable`; file position is unused. Once `SetVariable` succeeds it
returns the full input count, even if the follow-up size query fails. Explicit
readback is therefore essential. Kernel validation does not interpret this
vendor's Setup schema or checksum. The exact Fedora patch delta has not been
audited. Source files, hashes and retrieval times are in
`state/firmware-review/efivarfs-source/`.

The [EFI backend](https://github.com/gregkh/linux/blob/v7.3.6/drivers/firmware/efi/vars.c)
checks storage/size before invoking firmware. Its
[status conversion](https://github.com/gregkh/linux/blob/v7.3.6/drivers/firmware/efi/efi.c)
maps firmware write-protected to `EROFS`, security violation to `EACCES`, no
space to `ENOSPC` and device failure to `EIO`; invalid/other statuses can become
`EINVAL`. Linux immutability can reject earlier with `EPERM`. None is a reason
to retry blindly or change other protections.

**Still unknown:** the complete board-specific Setup payload checksum and
callback policies. The Fast Boot transaction was accepted without altering any
other payload bytes, but this does not establish rules for other settings or
variable stores. IFR describes field layout but cannot prove those properties.
The kernel does not supply the missing validation. Firmware-managed NVRAM record
headers are outside the Setup payload and should not be edited by this tool.
The loaded Setup executable was not dumped: matching DMI, GUID and length are
consistency checks, not a cryptographic comparison with the vendor image.
Persistent byte readback also does not guarantee effective behavior: a
[2025-06-13 upstream tool issue](https://github.com/datasone/setup_var.efi/issues/33)
reports that distinction on MSI Z370, a different board. Matthew Garrett's
[2023-01-04 explanation](https://mjg59.dreamwidth.org/63787.html?style=site&view=top-only)
supports the IFR-to-variable approach but describes a preboot change. Runtime
write and persistence evidence for this machine comes from the completed local
transaction above. Both online sources were reviewed 2026-12-13.

This completed, logged experiment qualifies one setting, not unrestricted
firmware access. BIOS/SMM variable policies can deny another runtime
write independently of Linux permissions; an EFI call can also hang below the
point where a userspace timeout can interrupt it. A working stock OS fallback
does not repair a firmware failure before the bootloader. Preserve physical
setup/Clear CMOS/FlashBack access when qualifying additional writes.

## Remote BIOS access, IPMI and useful recovery settings

The February 2022 exact-board manual lists manageability as **WOL by PME, PXE**
(specifications page xi). It documents no onboard BMC/IPMI interface. Intel's
[Z690 specifications](https://www.intel.com/content/www/us/en/products/sku/218833/intel-z690-chipset/specifications.html)
list Standard Manageability as unavailable. The 12900K CPU itself is vPro
eligible, but Intel's [2022 Q670/W680 fact sheet](https://download.intel.com/newsroom/2022/client-computing/intel-Q670-W680.pdf)
identifies those chipsets for the 12th-generation vPro platform; a CPU alone
does not add the required platform firmware/network support. Intel's
[AMT guide, updated 2021-02-18](https://www.intel.com/content/www/us/en/developer/articles/guide/getting-started-with-active-management-technology.html)
explains those dependencies. The 1504 image contains an AMT menu behind an
unconditionally true suppression condition. That menu text is not working AMT
hardware or an enablement switch for this motherboard.

ASUS's [IPMI expansion-card compatibility list](https://dlcdnets.asus.com/pub/ASUS/mb/Add-on_card/IPMI_EXPANSION_CARD/Compatible_Model_List.pdf)
includes **Z690-F**, but does not list this **Z690-A GAMING WIFI D4**. The PDF's
metadata is 2025-11-03 and its HTTP modification date is 2025-11-04; it was fetched
2026-12-13. It requires special firmware on supported boards and warns that
returning to the normal release is unavailable. The [card FAQ](https://dlcdnets.asus.com/pub/ASUS/mb/Add-on_card/IPMI_EXPANSION_CARD/IPMI_Expansion_Card_FAQ_EN.pdf)
also requires motherboard support for BMC integration. Do not treat that card,
or a Z690-F special BIOS, as a verified retrofit here. The list and FAQ are staged
in `cache/firmware/`, with source/hash metadata in
`state/firmware-review/remote-management-downloads.json`.

For remote setup and recovery before Linux starts, an external HDMI/USB KVM with
ATX power/reset control is a practical hardware route. [PiKVM's current guide](https://docs.pikvm.org/v3/)
documents BIOS access, virtual media and the required wiring (undated guide,
checked 2026-12-13). It can expose the screen during firmware and disk unlock,
where Linux recovery services cannot run. Use a verified display output and
separate KVM power/network; the motherboard's disabled iGPU currently needs
configuration and a cable before it can serve that role. WOL and PXE alone do
not supply a remote screen or keyboard.

These additional values were decoded from the already-saved exact-1504 variable
snapshot. The first six are now also available in the read-only helper:

| Setting and verified manual location | Stored value | Useful action or limit |
|---|---|---|
| Advanced → APM Configuration → Restore AC Power Loss | Power Off | Choose Power On if automatic restart after restored AC is wanted. This affects power return, not recovery from every hang. |
| Advanced → APM Configuration → Power On By PCI-E | Disabled | Enable for wired WOL; separately configure/test the Linux NIC's wake policy. |
| Advanced → APM Configuration → ErP Ready | Disabled | Keep disabled when using WOL; ASUS says enabled ErP disables other PME options. |
| Advanced → APM Configuration → Max Power Saving | Disabled | Preserve while qualifying standby/wake recovery. |
| Tool → Publish HII Resources | Disabled | May expose setup-description resources to compatible tooling; ASUS documents only the switch. It is not documented as an arbitrary Linux setter or a flash unlock. |
| Tool → BIOS Image Rollback Support | Enabled | Does not override the documented ME persistence or the historical 2004 rollback restriction. |
| Advanced → Network Stack Configuration → Network Stack / IPv4 and IPv6 PXE | Not read | Useful only with a prepared network boot server. It is network boot, not IPMI or remote firmware administration. |

APM is covered on BIOS manual pages 67–68, network boot on page 66 and Tool on
page 86. These instructions match the January 2022 manual and extracted 1504
form definitions; recheck after a firmware upgrade. None was changed.

## Hidden locks and custom firmware feasibility

Exact-1504 IFR plus saved NVRAM show **BIOS Lock enabled**, **FPRR policy disabled**,
**CFG Lock enabled** and **Overclocking Lock enabled**. BIOS Lock and FPRR are now
decoded by the helper. PCH Sideband Access and RTC Memory Lock are also enabled
in the saved policy. These are stored choices, not measurements of SPI/MSR
protection registers. In particular, FPRR=0 does not prove unrestricted flash
access. BIOS Lock's setup help explicitly describes SMM flash protection; its
Security Configuration menu is suppressed in this image. No documented visible
setting grants complete access. The K-series multiplier is already unlocked;
changing CFG/OC protection would be a separate targeted task.

The offline tools can extract the signed AMI capsule, Setup executable and IFR
and support researching a narrowly defined modification on a disposable copy.
The parsed capsule is signed. Changing covered bytes does not produce an
ASUS-authenticated update, and renaming/removing a capsule header does not
establish that firmware will accept it. Runtime Setup updates do not require
rewriting the capsule. A general editable setup interface needs a reviewed map,
value validation and knowledge of callbacks/linked fields; blindly exposing all
IFR questions also exposes inapplicable reference-platform options.

Checked 2026-12-13: the [Dasharo hardware list](https://docs.dasharo.com/variants/overview/)
offers **MSI PRO Z690-A**, a different motherboard. This ASUS model was absent
from that list and the [current coreboot board documentation index](https://doc.coreboot.org/mainboard/index.html).
That bounded search did not establish a supported custom image; it is not proof
that no private or experimental port exists. An exact-board [Win-Raid request
dated 2025-01-18](https://winraid.level1techs.com/t/request-unlocked-rog-strix-z690-a-gaming-wifi-d4-bios/105821)
asks for unlocked BIOS 4101; the retrieved thread does not provide a validated
image. Its attempted Z790 cross-flash is not a method for this Z690 board.

Another [exact-board Win-Raid thread, 2022-10-28](https://winraid.level1techs.com/t/rog-strix-z690-a-gaming-wifi-d4-bios/90791)
reports the 2004 rollback restriction and discusses unverified programmer/FPT
ideas. It supplies no demonstrated safe recovery for this machine. A true
board-specific full-chip backup, physical recovery validation, live protection
state and any Boot Guard fuse/policy assessment remain outstanding. Downloaded
stock images and variable snapshots are not substitutes. No custom flashable
image was produced, and no firmware protection was disabled.

## Prepared firmware and inspection tools

The exact-board [ASUS support page](https://www.asus.com/ch-en/supportonly/rog%20strix%20z690-a%20gaming%20wifi%20d4/helpdesk_bios/)
lists **4701, 2026-11-17** as the newest image at this review. Its ZIP is staged
under `cache/firmware/`, and its SHA-256 matches ASUS's published value:

```text
4e677ed2ffd8fd6d082dbd369f63a64c325aef0a587d2dced103a22bf240d940
```

The extracted CAP is under `cache/firmware/bios-4701/`. A vendor 1504 reference
ZIP/CAP and both manuals are also saved. The 1504 ZIP has a recorded local hash;
the support page does not publish a corresponding SHA-256. `artifacts.json` and
`SHA256SUMS` in `state/firmware-review/` identify every staged file. A stock vendor
image does not contain this board's live NVRAM, unique data or a complete recovery
backup.

ASUS says 4701 updates ME to **16.1.40.2765**, which persists after BIOS rollback.
The current fwupd inventory reports ME **16.0.0.1423**. ASUS's historical 2004
notes also warn of a rollback restriction. Consequently, returning from a newer
BIOS to the present state is not guaranteed, even with FlashBack. A firmware
upgrade is a separate maintenance operation after recovery/data backup and a
stable baseline; the staged image is not automatically installed.

Installed Fedora packages: `binwalk` 3.1.0, `efivar` 39, `acpica-tools`
20260930, and `msr-tools` 1.3. Existing `fwupd`, `flashrom`, `dmidecode`,
`efibootmgr`, `nvme-cli`, `smartmontools`, `cpupower` and `turbostat` remain
available. Installing a utility does not establish support for flashing this
board. No `flashrom` probe, erase/write or `wrmsr` was run. The sole Setup
runtime write was the guarded Fast Boot change documented above.

Pinned [UEFITool/UEFIExtract/UEFIFind A77](https://github.com/LongSoft/UEFITool/releases/tag/A77)
(2026-12-06) are in `cache/firmware/tools-A77/`.
[IFRExtractor RS 1.6.1](https://github.com/LongSoft/IFRExtractor-RS/releases/tag/v1.6.1)
(2026-03-11) is in `cache/firmware/tools-ifr-1.6.1/`. All four release ZIPs match
the SHA-256 digests in their GitHub release metadata. They inspect files offline:

```sh
cache/firmware/tools-A77/uefiextract cache/firmware/bios-1504/ROG-STRIX-Z690-A-GAMING-WIFI-D4-ASUS-1504.CAP report
cache/firmware/tools-ifr-1.6.1/ifrextractor state/firmware-review/setup1504/body.bin
```

Both 1504 and 4701 parse successfully into UEFIExtract reports. Parser diagnostics
include compressed-partition length adjustments and an unknown section type;
successful parsing is not flash certification. The 1504 CPUID 0x90672 microcode
is 0x1f; the 4701 copy contains 0x3e, matching the running OS-loaded revision.
The GUI binary is staged with its Qt libraries present, but graphical startup is
not qualified: a `--version` invocation aborted in the noninteractive session.
Use the tested CLI for inspection now. Modern UEFITool's editor remains absent;
the upstream project describes its old editor as unsupported. No general BIOS
rewrite workflow has been validated here.

REA's MCP firmware scan lacked its configured Binwalk path. The installed CLI
completed the same read-only operation with `REA_BINWALK_COMMAND=/usr/bin/binwalk`.
Evidence `ev_50e6a63d4f39dc8eab8006fcd5f465605fcfdc3d18f0429058894ac731ec9378`
is saved as `state/firmware-review/rea-bios1504-regions.json`. It identifies a
4096-byte capsule header and a reported 33,558,528-byte capsule. This is a
signature scan, not a validation of flash layout, signature trust or bootability.

## Firmware recovery preparation

The February 2022 [exact-board manual, E19937](https://dlcdnets.asus.com/pub/ASUS/mb/LGA1700/ROG_STRIX_Z690-A_GAMING_WIFI_D4/E19937_ROG_STRIX_Z690-A_GAMING_WIFI_D4_UM_V6_WEB.pdf)
documents USB BIOS FlashBack, the dedicated rear USB port/button and Clear CMOS.
The required FlashBack filename is **SZ690AD4.CAP**. A Linux file rename suffices;
the supplied Windows BIOSRenamer program was not executed. Consult the manual's
port diagram and [ASUS FlashBack procedure](https://www.asus.com/global/support/faq/1038568/)
before preparing physical recovery media. No connected drive was formatted.

Before a firmware update, preserve photos of current settings and an ASUS User
Profile on removable media. Re-enter settings deliberately after updating; do
not assume a profile from another BIOS version has the same layout. The raw
efivar snapshots supplied here are reference evidence, not files to copy back
into efivarfs. A signed capsule, setup-policy writes, Intel ME update and a
full-chip programmer backup are different operations with different recovery
limits.

## Disk firmware finding

Read-only Identify and SMART commands completed with ten-second limits on all
four Samsung 980 PRO **1 TB** controllers. Detailed JSON and start/finish UTC
events are in `state/firmware-review/`.

| Controller | Firmware | Critical warnings / media errors | Spare / wear used | Temperature |
|---|---|---|---|---|
| nvme0 | 1B2QGXA7 | 0 / 0 | 100% / 10% | 44°C |
| nvme1 | 3B2QGXA7 | 0 / 0 | 100% / 11% | 42°C |
| nvme2 | 3B2QGXA7 | 0 / 0 | 100% / 11% | 43°C |
| nvme3 | 3B2QGXA7 | 0 / 0 | 100% / 11% | 45°C |

Samsung's [current download page](https://semiconductor.samsung.com/consumer-storage/support/tools/)
still lists **5B2QGXA7** for the 980 PRO. Its ISO is staged in `cache/firmware/`
with a local SHA-256; no vendor-published checksum was found on that page and no
SSD update was attempted. The listing is undated; availability was checked on
2026-12-13.

Puget's [2023-01-31 advisory, updated 2023-02-07](https://www.pugetsystems.com/support/guides/critical-samsung-ssd-firmware-update/)
describes read-only failures mainly on **2 TB** drives with 3B2QGXA7 and reports
Samsung's recommendation to update all 980 PRO drives. These are **1 TB** drives
with no current SMART media errors, so that report does not diagnose them as
failing. Their old firmware still deserves a planned update and a verified
backup before sustained testing. Firmware updates do not repair already failed
media, and a Btrfs snapshot on the same four disks is not an independent backup.

## Troubleshooting material and applicability

The [same-board cold-boot forum thread](https://www.reddit.com/r/ASUS/comments/1u0olxm/asus_rog_strix_z690a_gaming_wifi_d4_cold_boot/)
was checked 2026-12-13. Its search index places it in 2026; the rendered page
uses relative dates, so the exact publication date was not established. It
describes an i5-12400F/RTX 3060 system and freezes after BIOS 1720. It is a hint
to test both warm and cold starts, not evidence that 4701 or this 12900K system
has that failure. Replies claiming FlashBack necessarily resets every firmware
component conflict with ASUS's explicit persistent-ME warning. Do not adopt
that recovery claim.

## Package-manager side effect

The four-tool installation succeeded, but DNF reported that a previously staged
offline transaction initiated by `dnf5daemon-server` was invalidated. Its package
list was not captured before DNF invalidated it. This did not execute that
pending update. After the driver campaign, refresh GNOME Software's Updates view
and re-stage the intended updates, reviewing any kernel/NVIDIA changes together.
The full warning and transaction are preserved in `tools-install.log`.
