# Btrfs and real storage-to-VRAM I/O

Checked against the machine, Btrfs documentation, upstream Linux **7.4-rc6**, and
the cloned `linux-dmabuf` experimental branch. This is an implementation
assessment, not a claim that Btrfs GPU DMA is enabled.

## What works here today

The filesystem uses **Data,single**, Metadata,RAID1, 4096-byte sectors and CRC32C.
Data spans all four mounted NVMe devices. The distinction between data and
metadata profiles matters: mirrored metadata does not by itself impose the data
write bounce condition.

`scripts/probe-btrfs-io` created two new 8 MiB files under `state/`, preallocated
them, wrote and read them through aligned host buffers with `O_DIRECT`, and
compared complete SHA-256 values. Both passed:

- ordinary checksummed file;
- new file in a new `chattr +C` directory, with the inherited `C` attribute checked.

Evidence: `state/btrfs-probe-20261212T203257Z/`. No existing file attributes,
filesystem mount options or drive ownership were changed. This is a functional
host-buffer direct-I/O baseline, not a throughput benchmark or a GPU-DMA proof.
Successful `O_DIRECT` calls do not by themselves prove absence of internal copies.

## What NODATASUM does, and what it does not do

The inspected Btrfs `need_stable_write()` requires a bounce buffer when either:

1. the inode requires data checksums; or
2. the **data** profile uses mirroring/parity rather than SINGLE or RAID0.

New NOCOW files inherit the no-data-checksum behavior. On this machine's SINGLE
data profile, that removes this particular stable-write bounce requirement.
It is a useful starting point for a purpose-built derived-data cache. Existing
populated files are not converted by toggling a directory flag. Keep canonical
datasets/checkpoints checksummed; any future unchecksummed cache needs independent
content hashes and a rebuild path.

Compression, holes, inline data, short/unaligned operations, shared extents and
encryption are separate admission concerns. The first GPU-I/O prototype should
use fully initialized, uncompressed, aligned, exclusive scratch extents and reject
unsupported cases rather than enter a CPU-copy fallback.

Sources: [Btrfs checksumming](https://btrfs.readthedocs.io/en/stable/Checksumming.html),
[7.3 changes](https://btrfs.readthedocs.io/en/latest/Kernel-by-version.html),
[compression and direct I/O](https://btrfs.readthedocs.io/en/latest/Compression.html).

## What the kernel inspection found

Upstream 7.4-rc6 has `IO_REGBUF_TYPE_DMABUF` and the block-device
`init_dma_buf_io_ctx` operation. Its Btrfs file operations do **not** implement
that operation. Its generic iomap direct-I/O file also does not contain the
experimental branch's DMA-BUF iterator handling. Consequently upgrading to the
7.4 release candidate alone does not connect Btrfs files to registered GPU buffers.

The out-of-tree kernel branch pinned in `sources.lock.json` adds iomap handling
and ext4/XFS file registration. It also has no Btrfs registration operation.
`dma_buf_io_ctx_create()` rejects a file without that operation. This is a
specific source-level gap, not a negative physical NVMe-to-GPU test.

The ext4 helper assumes one file data block device. Copying that hook into Btrfs
would be incorrect here: Btrfs first maps its logical extents to physical stripes
in `btrfs_submit_chunk()`. A file can reach different NVMe controllers even with
Data,single. DMA attachments and mappings belong to the actual target device.
BIO splitting, cloning, completion and invalidation must preserve the DMA-BUF map
instead of assuming ordinary page/bvec backing. Checksum and repair paths also
cannot blindly dereference GPU memory as CPU pages.

Inspected source locations:

- `cache/linux-7.4-rc6/include/uapi/linux/io_uring.h`
- `cache/linux-7.4-rc6/fs/btrfs/{file.c,direct-io.c,bio.c}`
- `sources/linux-dmabuf/drivers/dma-buf/dma-buf-io.c`
- `sources/linux-dmabuf/fs/iomap/direct-io.c`
- `sources/linux-dmabuf/fs/btrfs/direct-io.c`, `need_stable_write()`
- `sources/linux-dmabuf/fs/btrfs/bio.c`, `btrfs_submit_chunk()`
- `sources/linux-dmabuf/drivers/nvme/host/pci.c`, DMA-BUF attachment/mapping operations

## A viable Btrfs development track

1. **Separate device proof from filesystem integration.** A strictly read-only
   NVMe block-device probe is now implemented and built for the current kernel
   using a small module and the existing NVMe driver. It issues no raw writes,
   discard, reset or format commands and does not detach drives. Hardware testing
   awaits the diagnostic boot. See [implementation and limits](storage.md);
   a raw-device pass would not qualify Btrfs file loading.
2. **Start with file reads into the 3090.** Reading a file from NVMe causes the
   controller to write GPU memory. It is a different PCIe direction from sending
   GPU memory to disk. Use explicit scratch fixtures, compare all bytes and
   record the physical device and transport used.
3. **Add file registration and per-target mapping.** Extend the importer to select
   or cache the appropriate DMA-BUF attachment for each physical NVMe device and
   preserve mappings across bio splits. Alternatively, a first restricted
   single-device-extent file path must validate and pin that placement against
   relocation; a cached FIEMAP address is not a lifetime guarantee.
4. **Restrict the first inode profile.** NOCOW/NODATASUM, initialized aligned data,
   no compression/encryption, no holes, SINGLE data; reject unsupported profile
   changes and operations. Keep the normal Btrfs route for everything else.
5. **Validate lifetime and filesystem behavior.** GPU buffer invalidation, context
   teardown, cancelled I/O, short reads, file replacement, snapshots/shared
   extents, balance/relocation and device errors require explicit tests. Do these
   first on disposable filesystems/VM images. Those tests validate software
   behavior only, not physical peer DMA.
6. **Integrate the resulting reader into the native compiled-batch provider.**
   Preserve file offsets, class/catalog meaning and existing consumer leases.
   Measure host bytes copied, CPU usage, cold/warm load time, training stall time
   and final model results. Only a proven direct path gets that label.

This is more than a mount option, but it is a concrete filesystem/importer task.
NCCL, CUDA and model frameworks can remain prebuilt. A coordinated experimental
kernel build may be necessary for the Btrfs changes; it is independent of the
already prepared capture and communication experiments.

As of this check, the available Fedora 44 stable kernel is 7.3.8 and upstream
mainline is 7.4-rc6. The selected diagnostic boot remains **7.3.6**, matching the
built GPU modules and the small read-only NVMe helper. The newer io_uring storage
ABI is absent; the helper does not require it. No Btrfs filesystem hook or new
kernel was installed.
