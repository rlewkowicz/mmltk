# GPU DMA platform package

This package prepares a separate Fedora BLS diagnostic boot for the local NVIDIA
exporter. Its source inventory is [package-files.txt](package-files.txt).
[sources.lock.json](sources.lock.json) pins the complete Linux tree, original
driver archive, NVIDIA notice, stock configuration, exporter changes, UAPI,
both comparison images, donor files and communication fork. Runtime admission
still requires current route evidence. Storage provisioning, firmware changes
and the optional GPU unlock are outside this package.

## Build and review

Use a trusted checkout. The host must expose the pinned configuration, license
and driver source files. A build needs space for the complete Linux source,
out-of-tree kernel build, installed modules, NVIDIA sources and artifact cache.
The build container fetches the two pinned Git commits and checks their content.
The initial checkout needs access to their upstream remotes.

```sh
./mmltk --gpu-dma status
./mmltk --gpu-dma preflight
./mmltk --gpu-dma build
```

The regular `./mmltk --build` includes package generation. Review
`build/gpu-dma/current` and the corresponding directory's `manifest.json`.
The reported SHA-256 of this manifest covers the build image identity, source
digests and installed artifact digests. The build checks the actual driver UAPI,
module versions, symbols, signatures and parameter declarations. Fresh kernel
signing keys stay in temporary build storage. Review the installer, policy,
systemd units and artifact digests before root enrollment. The host must have
space for independent modules and boot images. The saved entry, kernel and
initramfs must identify the stock release pinned by the configuration.
The stock Fedora entry uses the machine ID and release. Its initrd and options
may end with `$tuned_initrd` and `$tuned_params` respectively when those GRUB
variables are absent or empty. Nonempty expansions, extra images, diagnostic
entries and storage recovery entries are refused. The separate trial receives
only the verified literal stock options and its own diagnostic arguments.

The 26.11 development and runtime donor carries NCCL 2.32.6. The prepared
2.32.7 transport fork includes the Makefile, transport implementation, two
CUDA translation units and two Vulkan headers. Its full source inventory
comes from the frozen source archive. Preparing the source leaves runtime
transport selection unchanged. The previous donor selection is archived in
[provenance](provenance/nvidia-payload-26.08.json). Linux license files,
the local NVIDIA license, UAPI notice and NCCL and VRAMShare notices accompany
the staged artifacts. Keep the source and notices with local builds.

## Explicit host actions

The initial administrator runs `./mmltk --gpu-dma enroll SHA256` from a
reviewed checkout with the exact reviewed manifest digest. Enrollment creates
a fixed root-owned package under `/usr/local/lib/mmltk-dma`, records its
identity in `/var/lib/mmltk-dma`, and installs the local systemd socket,
policy and recovery timer. Repeat the same enrollment or install command after interruption. The helper
checks each published inode and digest against durable intent and refuses
foreign files. Restore also works before the install receipt is complete. An administrator must preserve prior receipts and separately review
any replacement after restoring the stock boot.

Enrollment checks the effective systemd fragments before activation. Service
units may inherit the Fedora `service.d/10-timeout-abort.conf` file at the
exact path and digest in [the source lock](sources.lock.json). Other overrides
are refused. Enrollment leaves the host policy intact.

The peer protocol uses one Unix sequential-packet exchange per request.
Version 1 accepts only action, package digest, current boot ID and UUID nonce
alongside the version. Each mutating operation requires root or administrator
authorization through polkit, authenticated kernel peer credentials and a
fresh request. Requests carry no path, command, environment or device input.
The peer echoes the fixed request after authorization and receipt. Qualification
also returns a fixed passed, failed or timeout outcome on the same connection.
Interrupted or failed fixtures close the trial. Check stock selection and reboot
under administrator control before another trial. The allowlist is in [host/helper](host/helper).

1. Run `./mmltk --gpu-dma check` and repeat `preflight` after enrollment.
   The host requires systemd, polkit, GRUB with BLS, dracut, kmod, a persistent
   journal, an active display manager and the existing direct-root desktop
   review-session configuration. Secure Boot must already be compatible with
   the trial. The helper refuses enabled Secure Boot on EFI systems.
2. Run `./mmltk --gpu-dma install`. This adds separate module, kernel,
   initramfs and BLS files. It preserves the saved default and running modules.
3. Run `./mmltk --gpu-dma restore` to check the stock selection, record
   restoration and revoke any previous live receipt. Verify the stock desktop
   and independent recovery access before trying a different kernel.
4. Run `./mmltk --gpu-dma trial` for a verified one-shot selection. Reboot
   separately under administrator control. None of these commands reboots,
   unloads active desktop DRM, rewrites the stock image or changes partitions.
5. After the desktop and direct-root review session return, run
   `./mmltk --gpu-dma verify`. This checks the current boot, loaded module
   build IDs, parameters, physical GPU identities, PCI resources, IOMMU,
   kernel health and stock default. Verification stays private until the
   authenticated peer acknowledges the result for this request. Only then
   does the helper publish live authority for that trial and boot.
6. `./mmltk --gpu-dma qualify` exercises the bounded physical memory fixture
   on the enrolled candidate. Its result cannot enable production routes.
   The ordinary suites independently verify source, deployment, physical
   lifetime and downstream behavior. Raw storage is currently refused.

## Recovery

Use `./mmltk --gpu-dma restore` to revoke the live receipt and disarm the
package's pending one-shot selection. A trial running now requires a separate
reboot into the saved stock kernel. The helper refuses to clear another
owner's selection. If the helper is unavailable, select the preserved stock
entry from GRUB and inspect the independent stock desktop before retrying.
Keep the trial artifacts and receipts for diagnosis.

The saved default remains stock. An interrupted arm request has a systemd
post-stop disarm check. The recovery timer checks the trial ten minutes after
boot and every ten minutes thereafter. It revokes incomplete verification. The timer retains local journal
and available pstore evidence under `/var/lib/mmltk-dma/receipts`, alongside
timestamped setup receipts. The live verification is at
`/run/mmltk-dma/verified.json`. An unresponsive PCIe bus may require
operator intervention. No watchdog reset has been established by this package.
