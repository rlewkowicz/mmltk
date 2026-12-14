# Four-drive compiled storage preparation

The protected source dataset is
`/home/ryan/Repos/win/cplusplusloader/dataset`. Keep it, both source repositories,
trained outputs and current validation evidence. The user authorized removal of
the generated compiled dataset, abandoned compilation and reproducible clutter.
Repository checkpoints must be committed and verified on the remote before
reclamation or partition changes; this is not a complete personal-data backup.

The application storage profile is
`/home/ryan/Repos/win/cplusplusloader/platform/gpu-dma/storage-layout.json`.
The user completed recovery/resizing outside this session. Each retained Btrfs
member is now exactly **504,692,211,712 bytes (470.03125 GiB)**. Existing
partition starts, UUIDs, EFI/boot partitions and Btrfs metadata RAID1 are
preserved. This completed layout is the baseline; do not shrink it again.
Its four data partitions total **1,980,340,633,600 bytes before ext4 overhead**.
The user accepts approximately **1.975 TB usable**. The profile's
1,975,000,000,000-byte ceiling covers the complete compiled object, including
headers, indexes, numeric targets and padding. Actual admission also reserves
per-volume working headroom; the ceiling is not a fill target. Independent
ext4 shards have no added RAID0 layer or raw overwrite of live storage.
No additional resizing is needed. Btrfs retains at least 15% free headroom.

All four ext4 volumes are now mounted by UUID and independently verified.
Available capacity at verification was **1,975,046,242,304 bytes**. Filesystem
checks and 16-MiB direct-write/read SHA-256 comparisons passed on each; all
1,235,176 protected dataset inventory records matched. Do not repeat completed
partitioning or formatting. The recovered root pool uses **Data RAID0 and
Metadata/System RAID1**, observed before this continuation and preserved.

The reviewed cleanup removed 313 old generated image tags and two inactive
BuildKit builders/state volumes. Conservative cache pruning of retained
builders reported 0 bytes. All 11 previously present protected validation
image identities remain available; application data volumes were retained.

`state/storage-reclaim-current` names the durable maintenance directory. It
contains original GPT backups, exact cleanup inventories, remote commit
verification, the protected dataset inventory, scrub results, proposed tables
and command/event logs. `recovery/storage-20261214/` is the off-machine source,
plan and partition checkpoint. Do not blindly restore an old GPT over a
populated new layout.

## Stages and health gate

`scripts/storage-maintenance plan` generates exact proposed tables and runs
`sfdisk --no-act`; it changes no filesystem or partition boundary. The generated
plan fixes disk serial paths, partition identities, exact sectors and new UUIDs.
Its geometry rejection tests and syntax checks must pass before use.

`scripts/adopt-recovered-storage` validates the independently captured current
GPTs, exact filesystem sizes, full clean scrub, unchanged device counters,
SMART and protected dataset inventory. It saves a new plan baseline without
block-device writes. `append-free-tail` mode forbids `shrink` and keeps every
existing partition entry identical. The superseded original plan stays in
its original operation directory and must never be replayed.

The separate maintenance commands require a current-boot
`health-ready.json` receipt with verified scrub results and matching Btrfs
device error counters keyed by PARTUUID, since NVMe numbering can change.
Every retained member is independently read back before any tail is added. Every command
is logged before and after execution. Interruptions retain the completed stage;
unknown geometry or changed counters stop the operation. Do not kill a running
resize merely because a desktop/session disconnects; inspect its process and
durable log first.

Partition writes preserve original starts and GUIDs, prohibit signature wiping,
and verify the exact new table before refreshing only the changed kernel
partitions. New storage must not be formatted until its kernel start, size,
disk identity, partition UUID and separation from retained Btrfs are verified.
A stale kernel partition view requires recovery review before any next step.

Use ext4 journal/checksums and normal write-integrity barriers. Mount derived
data volumes by UUID with `nofail` so a missing dataset volume cannot prevent
the desktop from booting. The compiler must verify mount identity and free
capacity, allocate aligned regular-file shards and atomically publish a whole
object manifest. It must never repartition, format or silently write a missing
mount's payload onto the root filesystem. Storage provisioning alone does not
qualify the still-pending regular-file GPU DMA implementation.

After provisioning, `scripts/verify-storage-provisioning` independently checks
the GPT, kernel partition geometry, mounted UUIDs, available capacity and user
write access. It writes and reads a new 16-MiB scratch file per volume with
direct I/O, compares SHA-256, removes only its own scratch directories, and
compares the entire protected source dataset inventory. This verifies ordinary
filesystem I/O; it does not qualify file-to-GPU DMA. Keep the post-relocation
scrub evidence alongside its timestamped receipt.

## Scrub interpretation

The initial full read-only scrub found one stale mirrored metadata block and
no data-checksum/read/uncorrectable errors. Its four reported corrections refer
to four 4-KiB sectors in one 16-KiB block. In read-only mode the valid alternate
copy can be found without writing the repaired sectors back. Require ordinary
mirror repair followed by a clean verification, not just an exit-zero or
“corrected” counter, before creating the health receipt. Do not clear error
counters or use `btrfs check --repair` to conceal this condition.

That mirror repair and the clean read-only confirmation have completed. The
saved health receipt retains the historical device-2 read/write counters and
the two generation errors observed while identifying and repairing the stale
copy. Subsequent operations must leave those counters unchanged. Scrub verifies
checksummed extents; it cannot verify NODATASUM payloads. The separate protected
dataset inventory checks paths, sizes, modes and modification times.

Checked against local btrfs-progs 7.1, kernel 7.3.6, util-linux 2.41.6 and
e2fsprogs 1.47.3. The upstream documentation confirms the filesystem-before-
partition shrink order and mirror-based generation-error recovery:
[Btrfs resize](https://btrfs.readthedocs.io/en/latest/btrfs-filesystem.html),
[generation errors](https://btrfs.readthedocs.io/en/latest/trouble-index.html),
[scrub](https://btrfs.readthedocs.io/en/latest/btrfs-scrub.html),
[sfdisk](https://man7.org/linux/man-pages/man8/sfdisk.8.html).
The current sfdisk manual describes newer features too; the procedure uses only
flags verified in the installed version's help. In particular, the documented
automatic selective kernel refresh is new in 2.43; this host's 2.41.6 procedure
explicitly adds only the new partition with `partx`.
