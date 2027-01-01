# GPU DMA platform package

The package builds a separate Linux kernel with a signed NVIDIA open driver,
a DMA-BUF exporter and signed USB and NVMe producers. Ubuntu uses a persistent
GRUB default. Fedora uses Boot Loader Specification (BLS) entries. The helper
leaves storage provisioning, firmware settings and reboots to the operator.
[Host setup and runtime device selection](../../docs/gpu-dma.md) are separate.

## Host prerequisites

Use a trusted checkout, a working Wayland desktop, systemd, a persistent
journal, polkit, kmod, dracut with `lsinitrd`, and an accessible recovery
console. EFI hosts require `mokutil` and Secure Boot disabled. Allow space
for the full source checkout, out-of-tree kernel build, signed modules, boot
images and package cache.

### Ubuntu 26.04 amd64

Start from the ordinary `7.0.0-56-generic` kernel or an existing MMLTK DMA boot.
Match the stock NVIDIA module, CUDA driver library and NVML to the Ubuntu
driver in the [source lock](sources.lock.json). An older loaded driver is
accepted for staging only on the verified predecessor kernel and module.
Keep the stock Ubuntu initramfs tooling. The helper
uses `dracut-core` to build its own initramfs. It needs `dpkg-query`,
`findmnt`, `grub-probe`, `grub-script-check` and `grub-editenv`. The supported
layout has a direct ext4 NVMe root containing `/boot/grub`, a discoverable
entry for the pinned stock kernel and the final `41_custom` hook. Existing
saved selections and GRUB customizations are accepted and replaced during
activation. Keep the stock kernel, initramfs, configuration and menu intact.

Arrange for the operator to disable the IOMMU in firmware before the DMA boot
starts. This affects every OS boot. Ubuntu verification rejects active IOMMU
devices and groups, including identity mappings. The package adds no IOMMU
command-line override.

The [Ubuntu recipe](prepare-ubuntu) fetches the signed archive release
and package indexes, checks them with the Ubuntu archive keyring and verifies
both DEBs against the [source lock](sources.lock.json). It extracts the
`linux-modules` configuration and the `nvidia-kernel-source-620-open` source,
binary objects and copyright inside the build container. It runs no DKMS
installation. The DMA kernel release appends `-nv<driver-version>` to the
pinned Redroid release so upgrades leave the running module tree intact.
For an offline archive cache, preserve the matching `InRelease`, uncompressed
`main.Packages` and `restricted.Packages`, and original amd64 DEB filenames
under `build/gpu-dma/ubuntu/<snapshot>/`. Cached inputs receive the same checks.
The signed indexes accompany the package in `provenance/ubuntu/`.

### Fedora

For the pinned kernel build provide the configuration, RPM Fusion NVIDIA
source archive and license listed under `prerequisites` in the
[source lock](sources.lock.json). The stock BLS entry must identify the
machine and release. Its initrd and options may end with `$tuned_initrd` and
`$tuned_params` respectively when those variables are absent or empty.
Extra images, diagnostic options and recovery roots are refused. The separate
[Fedora kernel maintenance workflow](../../docs/gpu-dma.md#install-and-use)
uses signed RPM inputs and has its own persistent activation policy.

## Build and review

The [kernel builder](Dockerfile) installs build dependencies in the image.
Linux configurations with `CONFIG_BUILTIN_MODULE_RANGES` use GNU awk to
generate `modules.builtin.ranges`. An exit status of 127 at that target
with `gawk: not found` means the builder needs the `gawk` package.

```sh
./mmltk --gpu-dma status
./mmltk --gpu-dma preflight
./mmltk --gpu-dma build
```

Use `./mmltk --gpu-dma build` for the kernel package and `./mmltk --build`
for the application and browser host. Initial builds need access to the pinned Git remotes and distribution
archives. [package-files.txt](package-files.txt) lists the complete source
inventory. The wrapper selects the host distribution and records PCI
addresses, device IDs and GPU UUIDs in `deployment.json`. Moving or replacing
a GPU requires a new package review. The exporter accepts only the selected
PCI addresses supplied by the DMA entry.

The [unlock policy](gpu-unlock.lock.json) selects the RTX 3090 Ti at
`0000:01:00.0`. Place both listed NVIDIA files in `build/gpu-dma/gpu-unlock-inputs/`
before building. The builder verifies their hashes and uses the local
`platform/gpu-dma/unlock` module and firmware extractors. Other GPUs skip the unlock. For an
unlock boot preserve the reviewed firmware sources and use a cold power cycle
for the first boot.

Review the directory named by `build/gpu-dma/current`, its `manifest.json`,
the installer, policy, systemd units and device inventory. The manifest digest
binds the builder, source inventory, deployment and installed artifact hashes.
The build checks the UAPIs, patches, module versions, symbols, signatures and
parameters. Fresh signing keys stay in temporary build storage. Keep the
kernel and driver sources and notices with the package, including the
NCCL and VRAMShare notices and prepared communication source archives.

## Explicit host actions

1. As administrator run
   `./mmltk --gpu-dma enroll MANIFEST_SHA256 [BROWSER_HOST_SHA256]`.
   Use the exact reviewed manifest digest. For capture include the independently
   reviewed digest of the staged `bin/mmltk-browser-host`. Enrollment creates
   the root-owned package in `/usr/local/lib/mmltk-dma`, records its identity
   under `/var/lib/mmltk-dma`, and installs the socket, policy, access rules
   and recovery units. Ubuntu enables only the helper socket; Fedora also enables
   the recovery timer. Only the exact optional Fedora service drop-in in the
   source lock is permitted.
2. Run `./mmltk --gpu-dma check` and repeat `preflight`. Confirm that the
   expected stock desktop is running and recovery access works.
3. Run `./mmltk --gpu-dma install`. The helper checks its independent
   initramfs and publishes separate modules and boot files. On Ubuntu the
   `/boot/mmltk-dma-*` names stay outside stock kernel enumeration. The
   existing GRUB hook loads the owned `custom.cfg` without regenerating
   `grub.cfg`. Fedora receives a separate BLS entry.
4. Boot selection is an explicit administrator operation. Keep the ordinary
   distribution kernel available in GRUB. The performance configuration uses
   `mitigations=off` only on the DMA entry. Reboots remain manual.
5. When the desktop returns, inspect `uname -r` and `/proc/cmdline`. Use
   `./mmltk --gpu-dma verify` or `./mmltk --gpu-dma qualify` for the same
   optional GPU memory tests. Both bypass the setup service. Hardware checks
   and interrupted requests leave the saved GRUB selection alone. A passing
   test does not grant raw disk access or prove another device works.

The [helper](host/helper) authenticates a local Unix sequential-packet peer.
Protocol version 2 binds the operation, package digest, boot ID, UUID nonce,
application selection and session, plus a route for capture. Protected
changes require root or polkit authorization. No request supplies commands,
paths or an execution environment.

## Recovery

Use `./mmltk --gpu-dma restore` to revoke the live receipt and select the
stock default. A running DMA boot needs a separate reboot to return to stock.
If the helper is unavailable, choose the ordinary Ubuntu entry or the preserved
Fedora stock entry in GRUB. Confirm the desktop before retrying.

Repeat the same reviewed enrollment or install command after interruption.
The helper checks published inodes and digests against durable intent and
refuses foreign files. Restore works during a partial install. Preserve prior
receipts and separately review replacements after restoring stock.

The systemd post-stop check reconciles interrupted activation without changing
boot selection. Fedora's timer checks the boot after ten minutes and every ten
minutes thereafter; Ubuntu leaves that timer disabled. It revokes
incomplete verification and retains journal and available pstore evidence
under `/var/lib/mmltk-dma/receipts`. Live verification is in
`/run/mmltk-dma/verified.json`. An unresponsive PCIe bus may need direct
operator intervention. The package provides no watchdog reset.
