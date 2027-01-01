# Seekable tensor object, version 13

All numeric fields are little-endian. UUIDs are 16 literal bytes and SHA-256
digests are 32 literal bytes. Byte offsets in the following tables start at
zero. A row lists fields consecutively without implicit padding. All reserved
fields, unused string suffixes and alignment gaps are materialized zero bytes.
The native declarations live in
[`compiled_tensor_format.h`](../../src/backend/data/compiled/compiled_tensor_format.h)
and [the coordinator](../../src/backend/data/compiled/compiled_object_manifest.h).
The on-disk projection is independent of native structure alignment.

## Coordinator

A logical split path (`train.bin`, `val.bin`, `test.bin`) is a relative
symlink to the regular file `dataset.mmltk` in that directory. The split is
part of the lookup key even when several names resolve to one inode.
Format 12 remains a separate regular-file contract.

| Byte | Coordinator field sequence |
| ---: | --- |
| 0 | Eight ASCII bytes `MMLTKC13`, version u32 = 13 |
| 12 | Backend u8 (file 0, dedicated raw region 1), resize u8 (stretch 0, letterbox 1), split count u16 |
| 16 | Object UUID |
| 32 | Generation, coordinator bytes, charged object bytes, total physical slots, each u64 |
| 64 | Shard count, width, height, catalog bytes, each u32 |
| 80 | Catalog digest |
| 112 | Coordinator digest over the entire coordinator with these 32 bytes zeroed |

The 144-byte prefix is followed by the exact encoded ordered class catalog,
then one 28-byte membership row per split. Each row gives split u16 (train 1,
val 2, test 3), reserved u16, slots u32, eligible count u32, maximum instances
u32, maximum annotation bytes u32 and first locator ordinal u64. Intervals
are contiguous. Only membership in this table publishes a split.

One 144-byte member record per shard follows, each immediately followed by
its absolute canonical path in native Linux bytes without a terminator.
The record contains shard UUID, superblock digest, length u64, partition
base u64 (zero for files), device/inode/length u64, modification and change
times (seconds and nanoseconds i64 for each), filesystem or dedicated
target identity (16 bytes), path byte count u32 and alignment u32. The
seven file snapshot fields are zero for raw regions. The raw identity
is the first 16 bytes of SHA-256 over the normalized 128-byte ABI 3
enrolled target with partition fd −1 and initialize zero. The separate
generation descriptor occupies 88 bytes.

The coordinator ends with 24-byte locators, one per physical slot, in split
and original ordinal order. Fields are sample ID u64 (split-local original
slot), shard u32 (zero based), split u16, status u16 and shard row u64.
Inactive slots (0) remain addressable in the index with no payload. Eligible
slots (1) include healthy backgrounds. A status of 1 and zero labels therefore
has distinct meaning from an inactive slot.

## Shard

Offsets are u64 bytes relative to the beginning of this shard. A dedicated
target adds the admitted partition start and immutable member base exactly
once at the kernel boundary. Every range is checked by subtraction before
addition, multiplication or narrowing. All sections and individual payloads
start at the qualified alignment, a power of two from 4096 to 65536 bytes.
A direct route additionally requires compatible importer, block, chunk and
source-window alignment.

| Byte | Superblock field sequence |
| ---: | --- |
| 0 | Eight ASCII bytes `MMLTK013`, version u32 = 13, header bytes u32 = 256 |
| 16 | Endian tag u32 = 0x01020304, resize flags u32 |
| 24 | Object UUID |
| 40 | Shard UUID |
| 56 | Generation, shard bytes, directory offset, each u64 |
| 80 | Directory count u32 = 8, directory stride u32 = 80 |
| 88 | Sample index offset and sample count, each u64 |
| 104 | Sample stride u32 = 128, alignment u32 |
| 112 | SHA-256 over useful catalog bytes |
| 144 | SHA-256 from byte 256 up to the start of the image section, including the directory, all metadata and padding |
| 176 | SHA-256 over all 256 header bytes with the digest at 176 zeroed |
| 208 | Reserved 48 bytes |

The directory starts at the first alignment boundary. Each 80-byte entry
contains kind u32 at 0, type u16 at 4, flags u16 at 6, offset u64 at 8,
padded bytes at 16, useful bytes at 24, count at 32 and stride at 40 (all
u64), and digest at 48. Flags are zero. The sections occur in order and
consume the exact member length. Metadata digests cover each entire padded
section. The last three entries carry the integrity section digest.

| Kind | Type | Content and stride |
| ---: | ---: | --- |
| 1 | 1 | Ordered class catalog, identical to the coordinator, byte stride 1 |
| 2 | 1 | Source record and bounded identity string, 64 bytes per slot |
| 3 | 1 | Sample index, 128 bytes per slot |
| 4 | 1 | Target index, 32 bytes per slot |
| 5 | 1 | Integrity, 32 bytes per SHA-256 digest |
| 6 | 2 | Planar RGB, aligned fixed stride per eligible image |
| 7 | 3 | Numeric targets, variable stride encoded as zero |
| 8 | 4 | One class keypoint table, stride zero |

The integrity array contains the padded image and padded target SHA-256
digests for row i at indices 2i and 2i+1, followed by one digest over the
padded keypoint table. Inactive pairs are zero. Opening verifies the
coordinator, all member identities, lengths, headers, bounded metadata and
non-overlapping locators. GPU verification covers each selected complete
padded payload before publication, including fragments across source grants.
No payload scan occurs on ordinary open.

| Byte | Sample row field sequence |
| ---: | --- |
| 0 | Sample ID u64, source string offset u64 |
| 16 | String byte count u32, split u16, status u16 |
| 24 | Width u32, height u32 |
| 32 | Channels u16 = 3, dtype u8 = 2, planar layout u8 = 1, RGB order u16 = 1, unit-sRGB convention u16 = 1 |
| 40 | Row stride, plane stride, image offset, useful bytes, padded bytes, target index offset, each u64 |
| 88 | Target index count u32, first integrity index u32 |
| 96 | Original width u32, original height u32 |
| 104 | Reserved 24 bytes |

Samples retain the original finite IEEE binary32 values without resampling.
Row stride is 4 × width, plane stride is row stride × height and useful length
is three plane strides. Target rows contain kind u32 = 1, flags u32 = 0,
offset u64, useful byte count u64 and padded byte count u64. Eligible samples
have exactly one target entry. Inactive samples have count zero.

## Source and target data

Source facts occupy 24 bytes in this order. The source image ID is u64,
run and joint counts are u32 each, instance count is u16, annotation source
and image-ID presence are u8 each and annotation bytes are u32. Annotation
sources use the numeric values of
[`AnnotationSource`](../../src/backend/data/compiled/compiled_format.h).
The source index appends 40 bytes for the bounded split name, slash and
decimal image ID (original slot when no ID was supplied).

Each numeric payload begins with these same facts followed by sample ID
u64 and original dimensions u32 each. The following annotation bytes contain
the explicit field projection in original instance order.

* A 60-byte instance contains zero-based catalog index u8, flags u8, four
  binary32 compiled-canvas box coordinates (x1,y1,x2,y2), local mask run
  offset u64, pair count u16, original area binary64, annotation ID u64,
  original category ID u64 and source ordinal u64. Flag bits from low to high
  indicate mask presence, crowd, raw ignore, annotation ID, category ID and
  incomplete ordinal. Open Images category IDs retain the little-endian
  bytes after `/m/`. Original IDs and the class index retain remapping.
* Align the instance array to 8 bytes, then store row-major start and
  length u32 pairs. A present empty mask retains its flag.
* For nonzero joint counts, append version u32 = 1 and count u32, then
  one joint span per instance (first joint u32, count u16, reserved u16).
  Joint records are x and y binary32, visibility u8 (unannotated 0,
  occluded 1, visible 2), and three reserved bytes. Round to 8 bytes.
* The class table starts with class count u32 and one 24-byte row per
  foreground class. Six u32 fields give class index, flip count, edge count,
  and byte offsets from table start for flips, edges and sigmas. Each class
  stores the horizontal-flip permutation as u16, skeleton endpoints as u16
  pairs, then binary64 OKS sigmas on an 8-byte boundary. The ordered catalog
  carries names and schema using the existing versioned catalog encoding.
  Dynamic transforms remain consumer operations.

## Limits, publication and I/O

The object ceiling is 1,975,000,000,000 bytes including padded members,
coordinator rounded to 4096 and four 4096-byte control records per raw
member. Lower requested budgets and per-volume available space apply. Keep
8 MiB working margin per destination and 1 MiB on the coordinator volume.
There are 1–64 distinct shard volumes, 1–3 logical splits, at most
4,294,967,295 physical slots in total and at most 2,147,483,647 per shard.
Combined on-disk metadata is bounded to 1,000,000,000 bytes, catalog to
32 MiB, classes to 256 and each dimension to 32767. An extent beyond the
available ten source windows cannot be admitted for a direct read.

An exclusive coordinator writer reserves disjoint capacity, syncs an intent
named `.tensor-pending-<uuid>`, and writes fresh immutable members on their
own volumes. The intent uses coordinator encoding with zero member header
digests and zero file snapshots. A distinct `.tensor-final-<uuid>` carries
the finalized coordinator, leaving the intent independently recoverable.
Verify all source facts, payloads and indexes, fsync each file and its
actual parent, read back the coordinator and sync the split links. For a
direct replacement, persist `.tensor-transition-<uuid>` before exchange.
Publish the coordinator last by atomic rename or exchange and sync the
parent. The displaced coordinator remains at `.tensor-final-<uuid>` until
optional archival as `.tensor-previous-<uuid>`. The committed intent can
be renamed to `.tensor-receipt-<uuid>`. Neither intent name proves a commit.

For a whole-tree exchange the final owner locks the normalized sibling
name before staging. GUI benchmark compilation writes inside that same
durable attempt. Before exchange, `.tensor-exchange` records both tree
identities. It moves with the new directory. The displaced tree can have
its original pending name or the corresponding previous suffix.

Both exchange records occupy at most one page. Four newline-terminated
lines contain the direct successor's first shard UUID or pending sibling
basename, predecessor identity, successor identity and record device and
inode. An unbroken lowercase SHA-256 hex digest of these four lines follows.
Identities use space-separated decimal directory device and inode, then
coordinator device and inode and its hex checksum. For legacy trees the
last three fields become `legacy` and a digest of the sorted regular split
inventory. Each inventory line has the byte length, a colon and the filename,
then space-separated device, inode, byte length, modification seconds and
nanoseconds, change seconds and nanoseconds and a final newline.

During explicit recovery start at the live coordinator. Follow only checked
direct records whose successor is reached, whose unique displaced file
matches the predecessor, and whose object and adjacent generations agree.
A whole-tree exchange anchor must match a coordinator reached in that
chain. Follow its exact displaced sibling and repeat, visiting each tree
once. Inspect all pending, finalized and displaced inner attempts even in
interrupted or legacy roots. Validate immutable members and compare physical
target, member UUID, base, length and applicable snapshot and digest.
Generation ordering, names and raw endpoint reuse alone prove no commit.
Retain all prior readers, interrupted allocations and conflicting evidence.
Recovery never authorizes reclamation.

Raw ABI 3 uses two redundant 4096-byte high-water pages followed by an
append-only sequence of immutable reservation page, descriptor page and
member bytes. See [record predicates](nvme/nvme_vram_records.h). Each page
holds little-endian magic, sequence, next and role as u64, SHA-256 of the
128-byte enrolled target (partition fd −1 and initialize zero), the 88-byte
generation, zeros and SHA-256 over the preceding 4064 bytes. The private
host transaction binds an enrollment UUID to the verified permit, PCI
function, namespace and partition. Only pending enrollment with a fresh
full blank scan may initialize sequence 1. Recovery requires an intact
high-water copy and contiguous reservations numbered 2, 4, … from byte
8192. Each reservation is durable before advancing both copies and opening
its member. A flushed descriptor and both committed copies at reservation
sequence plus one carry the final digest. Pin checks the interval against
the reservation chain before accepting the descriptor. Missing heads,
conflicting copies, broken chains and mismatched committed descriptors
reject enrollment. An exact next reservation at the old high-water mark
with a blank descriptor and a blank following boundary (or end of target)
is charged permanently without granting a pin. Recovery writes, flushes
and reads back the absent or older head first. It leaves an intact current
copy untouched unless advancing to that charged reservation. An ambiguous
tail disables all writers while preserving proven earlier pins. Aborted intervals remain
occupied. No provisioned filesystem has raw authority.

File reads bind each DMA-BUF to the exact open direct-I/O file used for
fixed reads. The registered arena is bounded by 1 GiB and every request by
its own source grant. IOPOLL, inline extents and holes are unsupported.
Physical requests and their cancellation completions drain independently
before visibility, integrity, publication and final consumer retirement.
