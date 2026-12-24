# Source datasets and compilation

[Wiki index](README.md) · [Commands](commands.md) · [Benchmark sources](benchmark-datasets.md) · [GPU execution](gpu-execution.md)

The Directory compiler consumes `categories.json` and nonempty split directories
of matching, consecutively numbered PNG/JSONL pairs beginning at `000001`.

```text
dataset/
  categories.json
  train/000001.png
  train/000001.jsonl
  val/000001.png
  val/000001.jsonl
```

Every image needs a JSONL file, including empty files for backgrounds.

## Category table

`categories.json` requires 1–256 `classes`, with unique dense IDs beginning at
zero or one and unique, nonempty, NUL-free names of at most 31 bytes. Names
cannot be truncated. IDs normalize into an immutable ordered foreground
[class catalog](rfdetr-workflows.md#class-identity-and-model-admission).

```json
{"classes":[{"id":1,"name":"category_1"}]}
```

Optional `splits.<name>.total` declares a positive image count. Compilation
then opens each numbered pair directly, padding numbers to a minimum of six
digits. Without a declared total, discovery requires contiguous six-digit stems.
Other descriptive metadata does not determine membership.

A class may declare an ordered keypoint schema:

```json
{"id":1,"name":"animal","keypoints":["left_eye","right_eye"],
 "skeleton":[[0,1]],"horizontal_flip":[1,0],"oks_sigmas":[0.025,0.025]}
```

The [schema authority](../src/backend/data/catalog/keypoint_schema.h) permits
at most 256 unique nonempty NUL-free joint names per class, each at most
256 bytes, and 512 unique undirected skeleton edges. Edges use zero-based
indexes, cannot self-connect, and must reference declared joints.
`horizontal_flip` and `oks_sigmas` must each match the joint count: flip is an
involutive permutation and sigmas are finite/positive. A nonempty keypoint list
therefore requires both arrays. Skeleton/flip/sigmas without `keypoints` fail.
Joint meaning follows names, named flip partners, sigmas, and skeleton, separately
from class IDs and model output slots.

## Instance records

Each nonempty JSONL line is one object:

| Field | Meaning |
| --- | --- |
| `class` | Required category name |
| `bbox_xyxy` | Continuous source-pixel `[x1,y1,x2,y2]`; authoritative when supplied |
| `mask_rle` | Optional whitespace-separated `start:length` foreground runs; `""` is a present empty mask |
| `mask_rle_encoding` | Required literal `row_major_start_length` with `mask_rle` |
| `keypoints` | Flattened `[x,y,visibility,...]` in the class's declared joint order; required for a nonempty schema |
| `image_size_wh` | Optional `[width,height]`, matching the PNG |
| `area` | Optional finite nonnegative original source-pixel area |
| `iscrowd`, `ignore` | Optional boolean or integer `0`/`1`; independent facts |
| `id`, `image_id`, `category_id` | Optional nonnegative integer source identities |

RLE indexes `y × width + x`; positive runs must be sorted, nonoverlapping, and
inside the source image. These are start/length pairs, not alternating counts.
A box needs finite strictly ordered corners. Fractional/out-of-image coordinates
survive transformation. Without a box, nonempty mask support supplies bounds
with exclusive upper edges. Masks may extend beyond an authoritative box.

Absent `area` uses present-mask foreground count, including zero, else box area.
Within one JSONL file, supplied `image_id` values must agree. Omitted category
identity uses that class's original category ID. Source line ordinals preserve
annotation order; equal class/box records remain distinct.

For a 432×432 source, three 24-pixel runs beginning at `(10,20)` are:

```json
{"class":"category_1","mask_rle_encoding":"row_major_start_length","mask_rle":"8650:24 9082:24 9514:24","bbox_xyxy":[10,20,34,23],"image_size_wh":[432,432]}
```

Keypoints require exactly three scalars per declared joint. Coordinates must be
finite; visibility is integer `0` Unannotated, `1` Occluded, or `2` Visible.
Occluded/visible coordinates use the box transform; unannotated coordinates
persist as zero. Source occlusion remains distinct from missing annotation.

Malformed JSON, unknown classes, invalid runs/encoding/metadata/joints, or no
valid box/nonempty mask fail compilation. A detection survives an empty resized
mask. Missing and present-empty masks differ; segmentation requires explicit
mask presence while detection can use box-only labels. Source admission is in
[dataset_compiler_scan_labels.cpp](../src/backend/data/compiler/dataset_compiler_scan_labels.cpp).

## Resize geometry

Directory/benchmark default to **Stretch**, independently scaling both axes.
Explicit **Letterbox** (`--resize-mode Letterbox`) preserves source aspect,
centers content, and uses zero RGB padding. Changing geometry or resampling
requires recompilation.

[ImageResizeGeometry](../src/backend/imaging/resample/image_resize.h) fits one
Letterbox axis exactly, rounds the other to the nearest positive integer, and
floors half-padding offsets. Source coordinates become
`x × resized_width / original_width + offset_x` and likewise for y. Pixels,
continuous boxes/keypoints, and nearest categorical masks share this geometry.
Stored mode/original dimensions reconstruct the content rectangle.

The [Original viewer](gui-interaction.md#original-view-and-annotation-import)
restores source aspect, not resolution. Explore/Validation detail metadata
retains resize provenance/source/content extents. [Upscale](gpu-execution.md#upscale-input-preparation)
uses that provenance independently of viewer preference.

[CompilePixelWorkspace](../src/backend/data/detail/compile_pixel_workspace.h)
binds admitted header, decode/resize storage, geometry, and destination layout.
Execution rechecks the encoded header before writing. Its shared
`RgbImageResizer::resize_to_planar` writes packed RGB8 to planar floats. Native
perceptual shrinking writes directly to planes with exact RGB8 quantization then
`float(byte) × (1.0F / 255.0F)`; AVIR/enlargement reuse byte scratch. Identity
conversion and zero padding retain those values.

### RGB resampling methods

[RgbResizeMethod](../src/backend/imaging/resample/image_resize.h) serves both
compilers and ordinary-image prediction:

| `--resize-method` | Operation |
| --- | --- |
| `Native` (default) | AVIR RGB8 or optional perceptual shrinking, then planar unit-sRGB float |
| `TorchBilinear` | RGB8 → planar float32 `[0,1]` → ATen bilinear, `align_corners=false`, no antialias/byte quantization |
| `TorchBilinearAntialias` | Same float path with antialiased bilinear |

[Torch resize](../src/backend/imaging/resample/torch_resize.cpp) uses CPU execution
with a restored task-local one-thread OpenMP limit. Preparation charges supplied
float planes and bounded opaque ATen temporaries; views/temporaries retire per
image. Missing pinned Torch/OpenMP support fails admission without fallback.
Identity uses exact RGB-to-float conversion.

The perceptual flag applies only to Native. The GUI's one Resize method group
maps **AVIR** to Native/false and **Perceptual downscaling** to Native/true;
AVIR/Torch choices clear the flag. Perceptual uses AVIR if either axis grows.
All choices preserve geometry, zero padding, boxes, joints, and categorical
masks. Manifests record resampling independently of source-cache identity;
existing compiled pixels are never reinterpreted.

Float-tensor resizing differs from upstream PIL resizing, which antialiases and
quantizes to RGB8 before float conversion. Upstream file prediction instead
uses float bilinear without antialiasing. Independent checks compare both routes;
a resize choice alone establishes no accuracy gain.

### Categorical mask sampling

The [RLE sampler](../src/backend/data/mask_rle_utils.cpp) validates source runs,
maps interval boundaries with exact nearest-center inverse coordinates, and
reuses row scratch. It emits/coalesces target runs without a target bitmap;
source bounds/counts still come from source support. Dense masks share the
emitter, with 32-byte AVX2 scans and bounded scalar tails. RGB-to-planar conversion
processes sixteen pixels per SIMD step without changing normalization/support.

## Compiled binary format

**Tensor13** uses one published object manifest and independently addressed
shards. Its [binary records](../src/backend/data/compiled/compiled_tensor_format.h)
start with a 256-byte `MMLTK013` header. Eight 80-byte directory entries
describe catalog, sources, samples, target index, integrity, images, targets
and semantics. A 128-byte sample record retains split, stable identity,
source, geometry, planar float32 strides and useful and padded image bytes.
Object-relative offsets work for files and separately admitted dedicated
regions. Numeric targets have their own checked extents. Qualified reads
verify whole payloads on the GPU. See [storage and migration](gpu-dma.md#storage-and-tensor-layout)
for destination selection, publication and recovery.

**Format 12** remains readable and can be migrated. Recompile older
splits from their sources. The native little-endian
Linux format stores absolute pixel and annotation offsets in a flat tail index.
[Packed records](../src/backend/data/compiled/compiled_format.h) ·
[Layout](../src/backend/data/compiled/compiled_file_layout.cpp) ·
[Admission](../src/backend/data/compiled/compiled_file_utils.h)

```text
FileHeader (8,320 bytes)
optional encoded ordered class catalog
padding to 2 MiB
payload extents (packed pixels and exact-length annotation records)
ImageEntry[num_slots] (48 bytes each)
```

For physical slot `i`, the reader locates both payloads in constant time.

```text
data_offset     = align_up(sizeof(FileHeader) + catalog_bytes, 2 MiB)
entry_address   = index_offset + i × sizeof(ImageEntry)
pixels          = [entry.pixel_offset, entry.pixel_offset + image_stride)
annotations     = [entry.label_offset, entry.label_offset + entry.label_bytes)
total_file_size = index_offset + num_slots × sizeof(ImageEntry)
```

Pixel offsets are float-aligned. Nonempty annotation offsets and lengths are
multiples of eight. An empty record has offset and length zero. Readers check
requested ranges against the payload region. `num_images` counts eligible
samples and `num_slots` bounds physical IDs.

### Payload placement and publication

Directory knows the split count up front. Its pixels occupy one dense range in
numbered order, including an exact final partial run. Directory assigns
annotation extents after the pixels in the same numbered order. Benchmark
reserves page-aligned runs of 64 packed images as sources become ready and
appends exact-length annotation records as their claims arrive. Those records
can appear between pixel runs. Inactive slots, unused run capacity and
superseded records can leave unused space in a benchmark file. The published
index identifies the selected extents.

Annotation records have no configurable byte cap. Both compilers begin with
reusable pinned storage and measure the complete record when it outgrows that
storage. They release the smaller workspace, admit the required extent and
replay the retained immutable input. Other ready work can continue during
admission. The file stores only the used record length. Integer representation,
checked allocation sizes and the session's memory admission still apply.

Once writers settle, the compiler publishes the header, catalog and flat index
at their final addresses. Pixels and annotations stay where they were written.
`max_label_bytes` records the largest eligible annotation payload and is zero
for a background-only split. The staged file is synced before atomic
publication. [File preparation and settlement](compile-execution.md#file-preparation-and-settlement)

### File header

Packed `FileHeader` is 8,320 bytes; offsets are absolute:

| Byte | Type | Field | Meaning |
| ---: | --- | --- | --- |
| 0 | `uint64` | `magic` | `0x464153544c445232` |
| 8 | `uint32` | `version` | `12` |
| 12 | `uint32` | `num_images` | Eligible image count |
| 16 | `uint32` | `num_slots` | Physical slot extent, including inactive holes |
| 20 | `uint32` | `image_width` | Compiled image width |
| 24 | `uint32` | `image_height` | Compiled image height |
| 28 | `uint32` | `channels` | Channel count; compiled RGB data uses 3 |
| 32 | `uint32` | `num_classes` | Used entries in `class_names`, 1–256 |
| 36 | `uint64` | `index_offset` | Start of the flat `ImageEntry[num_slots]` array after all payload extents |
| 44 | `uint64` | `data_offset` | Start of the payload region, 2 MiB aligned |
| 52 | `uint64` | `total_file_size` | Exact expected file length |
| 60 | `uint64` | `image_stride` | Logical bytes per image: `width × height × channels × 4` |
| 68 | `char[256][32]` | `class_names` | NUL-terminated class names indexed by normalized class ID |
| 8,260 | `uint32` | `max_instances_per_image` | Maximum instance count in an eligible image |
| 8,264 | `uint8` | `resize_mode` | `0`: Stretch; `1`: Letterbox |
| 8,265 | `uint32` | `max_label_bytes` | Measured maximum eligible payload bytes, including internal alignment; used to size reader buffers |
| 8,269 | `uint32` | `catalog_version` | `0`: absent; `1`: encoded ordered class catalog |
| 8,273 | `uint32` | `catalog_bytes` | Catalog bytes immediately after the header; at most 32 MiB |
| 8,277 | `uint8[43]` | reserved | Zero |

The optional catalog immediately follows the header, is at most 32 MiB, and
uses reflected CBOR encoding of the ordered class catalog (catalog version 1).
Header/catalog names must agree. It carries each class's keypoint schema.
When both catalog fields are zero, the reader constructs the ordered class
catalog from header names.

Images are three contiguous float32 planes (R, G, B), unit RGB from source bytes,
with zero Letterbox padding. ImageNet normalization belongs to
[model preprocessing](rfdetr-workflows.md#model-input-and-detection-selection).

### Per-image index

The resident index has packed 48-byte entries and a checked **1,000,000,000-byte**
allocation/read limit:

| Byte | Type | Field | Meaning |
| ---: | --- | --- | --- |
| 0 | `uint16` | `num_instances` | Number of instances in this slot |
| 2 | `uint8` | `status` | `0`: inactive; `1`: eligible |
| 3 | `uint8` | `has_source_image_id` | Whether the source image ID is present |
| 4 | `uint32` | `label_bytes` | Complete used payload: Instances, alignment, runs, and optional joint section; see below |
| 8 | `uint32` | `num_runs` | Total mask runs in this sample |
| 12 | `uint32` | `original_width` | Source width before compilation |
| 16 | `uint32` | `original_height` | Source height before compilation |
| 20 | `uint8` | `source` | Annotation provenance, using the values below |
| 21 | `uint8[3]` | reserved | Zero |
| 24 | `uint64` | `source_image_id` | Original source identity; zero when absent |
| 32 | `uint64` | `pixel_offset` | Absolute offset of the eligible slot's `image_stride` bytes |
| 40 | `uint64` | `label_offset` | Absolute offset of its annotation record, or zero for an empty record |

Inactive entries publish no labels/runs/payload. Background entries retain valid
dimensions/source facts with zero labels. Physical IDs, filtered positions,
and source IDs are separate. Original dimensions plus resize mode reconstruct
geometry without redundant per-image scale/padding.

| `source` | Annotation provenance |
| ---: | --- |
| 0 | Generic |
| 1 | Stock COCO |
| 2 | Stock Objects365 |
| 3 | Open Images |
| 4 | COCONut annotations on COCO images |
| 5 | COCONut annotations on Objects365 v1 images |
| 6 | COCONut annotations on Objects365 v2 images |

Annotation provenance is independent of mask presence. COCONut stores physical
image ID here; its [inventory](benchmark-datasets.md#native-import-and-provenance)
retains differing release-row IDs and exact member joins.

### Instances and masks

Packed instances remain 60 bytes:

| Byte | Type | Field | Meaning |
| ---: | --- | --- | --- |
| 0 | `uint8` | `class_id` | Dense zero-based index into `class_names` |
| 1 | `uint8` | `flags` | Mask presence, crowd, raw ignore, identity presence, and incomplete source ordinal |
| 2 | `float32` | `bbox_x1` | Continuous left corner in compiled pixels |
| 6 | `float32` | `bbox_y1` | Continuous top corner |
| 10 | `float32` | `bbox_x2` | Continuous right corner |
| 14 | `float32` | `bbox_y2` | Continuous bottom corner |
| 18 | `uint64` | `mask_rle_offset` | Byte offset into this sample's run region |
| 26 | `uint16` | `mask_rle_pairs` | Number of runs owned by this instance |
| 28 | `float64` | `original_area` | Supplied or fallback area before compilation |
| 36 | `uint64` | `annotation_id` | Source annotation identity, when present |
| 44 | `uint64` | `source_category_id` | Source category identity, when present |
| 52 | `uint64` | `source_ordinal` | Source annotation order; consult the incomplete-provenance flag |

Flag bits: `1` mask present, `2` crowd, `4` raw ignore, `8` annotation ID present,
`16` category ID present, `32` incomplete source ordinal; all other bits zero.
Presence distinguishes zero IDs from absence and empty masks from missing masks.
Absent identities have zero payload. Bit 32 is COCONut-only: an unknown earlier
extent leaves local, not proven release-global, ordinals. Cache settlement clears
it only with authoritative prefix extents; other identities remain valid.

`RLEPair = {uint32 start, uint32 length}` is 8 bytes. Positive sorted,
nonoverlapping runs index the compiled row-major mask and stay inside its canvas.
`mask_rle_offset` is relative to that sample's run region, not the file. Masks
and continuous boxes retain independent extents.

Sample payload begins with instances, padding to eight bytes, then runs:
`base_bytes = align_up(num_instances × 60, 8) + num_runs × 8`.
When joints exist, append `PackedJointHeader {uint32 version=1,count}`, one
8-byte `PackedJointSpan {uint32 offset,uint16 count,uint16 reserved=0}` per
instance, then 12-byte `PackedKeypoint {float32 x,y,uint8 visibility,uint8[3]
reserved=0}` records; round final payload to eight bytes. Span offsets count
joint records, in contiguous instance order, not bytes. Counts must match each
class's schema; every joint is referenced exactly once. Coordinates are finite,
visibility is 0/1/2, and unannotated coordinates/reserved bytes are zero.
No joint section is emitted when total joint count is zero.

COCO/Objects365 category IDs remain numeric. Open Images encodes up to eight
identifier bytes after `/m/` little-endian in `uint64`, zero-padded, reversibly;
source kind selects interpretation. Category mapping does not erase identity.

Limits: 256 classes; axes ≤32,767; instances/image and runs/instance fit `uint16`;
record lengths fit `uint32`; run offsets stay sample-local `uint64`.
Split storage may exceed 4 GiB. Boxes must remain finite/strictly ordered after
float32 conversion. Producers reject unrepresentable values before publication.

## Compile and inspect

```bash
./mmltk compile --source-dir ./dataset --output-dir ./compiled --split train --width 432 --height 432
./mmltk compile --source-dir ./dataset --output-dir ./compiled --split val --width 432 --height 432
./mmltk info --compiled ./compiled/train.bin
./mmltk bench --compiled ./compiled/train.bin --batch-size 32 --epochs 1
```

`compile` handles one split; width alone makes a square. `compile --help` owns
worker/CUDA-mask/device options. `rfdetr compile` prepares train/validation with
model-specific dimensions/options. Both expose `--resize-mode`, `--resize-method`,
and `--perceptual-downscale`, matching [Dataset controls](gui-interaction.md#dataset-compilation-controls).
`rfdetr validate` resize options affect source compilation, never existing bins.

Compilation uses shared [execution/pinned storage](compile-execution.md): Directory
retains strict numbered inputs, reusable worker storage, actual-header plans,
and explicit exceptional handling for legal oversized work without requiring
CUDA. [Progress](benchmark-datasets.md#reading-compilation-progress) has three
independent tracks: Directory labels/pixels count images. `info` inspects metadata;
`bench` performs real loader work. [Capability inspection](gpu-execution.md#read-only-capability-inspection)
reads no payload and benchmarks no transfers.

## Benchmark-source acquisition

[Benchmark datasets](benchmark-datasets.md) owns Coco custom/Coconut recipes,
import/provenance, recovery, cache repair, and capacity. They share the format,
resizer, slot storage, execution, and loader here. [Cache selection](commands.md#benchmark-cache-selection)
owns location/precedence.

## Directory datasets exported by Explore

**Export visible classes** writes a Directory source dataset from the committed
filtered order, including offscreen images. Each object must belong to a visible
class and have every checked annotation type. A present-empty mask qualifies
for Masks. A complete, nonempty class keypoint span qualifies for Skeletons even
if every joint is unannotated. Both types include the object's supporting box.
The Labels display toggle affects captions only. Images with no qualifying
objects are skipped. [Export controls](gui-interaction.md#export-visible-classes)

The exporter uses one worker per in-flight image, bounded by the number of
selected images and eligible CPUs. Automatic sizing leaves two eligible CPUs
free where possible and uses at least one worker for a nonempty selection.
Each worker reuses selection and RGB buffers. Workers assign dense output
numbers in selection order, then write the pairs in parallel. The writer
collects provenance in the same order and publishes the staged directory
after all writes finish. The CLI selects one named class across eligible
physical slots. [CLI invocation](commands.md#native-cli)

| Output | Contents |
| --- | --- |
| `train/`, `val/` or `test/` | Consecutive PNG/JSONL pairs from `000001` in filtered order. Validation and Test use their corresponding split. Train and Custom use `train`. |
| `categories.json` | All visible classes in compiled catalog order with dense zero-based IDs and the written split total. When Skeletons is checked, applicable classes retain joint names, edges, flip partners and OKS sigmas. |
| `export.json` | Source path, compiled size, resize mode, split, checked types and class remap. Each written image records its export index, physical compiled slot, source kind, original dimensions and content rectangle. Each retained object records its compiled ordinal, source ordinal and completeness, plus the Open Images MID when available. |

PNGs contain the clean compiled RGB canvas, including any Letterbox padding.
The writer rounds unit floats to the nearest RGB8 value. JSONL boxes, selected
mask runs and selected keypoints use this same canvas. Area is the stored
source area scaled by both resize factors. Crowd, raw ignore, available image
and annotation IDs, and numeric source category IDs carry through. Object order
and individual joint visibility are preserved. The Directory compiler can
consume the result directly. [Export writer](../src/backend/imaging/explore/compiled_explore_export.cpp)

## Live training segments

Live collection, **Keep** and **Save reviewed training sample** produce
compilable Directory datasets. Select the reported segment path. Each segment
has its own `train` split and complete named class and joint catalog. The
selected compiled bin supplies dimensions or resize mode when requested.
[Collect and review Live samples](live-samples.md)

```text
<segment>/
  categories.json
  segment.json
  policy-<revision>.json
  train/000001.png
  train/000001.jsonl
  train/000001.provenance.json
```

The PNG contains clean RGB pixels from the full sampled crop. The writer applies
one crop-to-output transform to pixels, boxes, masks and joints. A size change
uses bilinear RGB sampling. Letterbox padding is black. Boxes clip to the
canvas, mask runs use the target's row-major coordinates and joints outside the
sample become unannotated. The writer preserves a present empty mask, uses its
pixel count for area when a mask is present, and uses box area otherwise.
Each enabled reviewed object needs a representable box or mask.
[Geometry](../src/backend/data/sample_geometry.cpp) · [Pixel preparation](../src/backend/imaging/raster/training_sample_image.cu)

`segment.json` records the source and save geometry and model provenance.
`policy-<revision>.json` records the inherited threshold and class, region
and assist settings used. The per-image sidecar identifies the sample origin,
original proposals, visible coordinates and raw and adjusted decisions. It
associates each output label line with its candidate. Reviewed samples also
record the document epoch and revision, object identity and manual additions.
An image with no positive objects has an empty JSONL file.
[Live writer](../src/backend/media/live/live_sample_collector.cpp) · [Reviewed writer](../src/controller/subsystems/annotation/annotation_training_writer.cpp)

Live starts a fresh segment when the source geometry, model generation,
catalog or save destination/geometry changes. Policy revisions can coexist
in a segment. Annotation publishes each reviewed revision in its own segment.
Concurrent writes advance `categories.json` only through consecutive completed
ordinals. If a later frame fails, the previously published prefix stays
compilable. Staging and other segments are siblings outside the published
dataset. [Directory publication](../src/backend/data/directory_writer.cpp)

## Optional perceptual downscaling

Compile `--perceptual-downscale` and training augmentation
`--aug-perceptual-downscale` are independent, default-false settings. Compile's
flag affects Native shrinking only; off uses AVIR. Masks, boxes, joints, classes,
geometry, and record layout remain unchanged.

[CPU RgbImageResizer](../src/backend/imaging/resample/image_resize.h) serves both
compilers with image-level parallelism; [GpuPerceptualDownscaler](../src/backend/imaging/resample/image_resize_cuda.h)
serves augmentation. The SSIM local-moment authority is
[perceptual_downscale_math.h](../src/backend/imaging/resample/detail/perceptual_downscale_math.h).
Checked RGB8, straight-alpha RGBA8, and planar unit-sRGB float views provide
explicit strides/capacities. Decode sRGB once, filter linear-light Y/Cb/Cr,
encode once. RGBA uses premultiplied linear color, area-averaged alpha, and safe
unpremultiplication. Invalid/out-of-range floats clamp deterministically.

CPU AVX2/FMA handles eight neighboring cells for integer/fractional shrink,
retaining per-lane footprint weights, scalar row-major order, compensated sums,
and completed-lane sum/compensation. Tails/short rows use the same scalar rules;
RGB reads consume exactly three bytes without padding overread. Coefficients,
reconstruction, transfer quantization, and planar stores share scalar arithmetic,
low-variance, and edge rules. Byte/compiled outputs preserve exact RGB8
quantization; continuous float uses scalar `powf` encoding.

One immutable 4,097-entry base-code lookup derives from canonical Float32
thresholds. Power-of-two buckets need at most one verified correction; scalar
threshold search remains authoritative. Full vectors use unaligned stores,
tails masked stores. Fully assigned axis/state scratch skips clearing;
accumulators initialize sums/compensation explicitly.

Ordinary shrink/enlarge uses [AVIR float4 SSE](../third_party/avir/avir_float4_sse.h),
with scalar-policy signed half-integer rounding and no thread rounding-mode
change. Fixtures allow one RGB8 level versus scalar AVIR; identity is exact.
Native plans select Identity, PerceptualInteger, PerceptualFractional, or Avir
once; explicit Torch uses its separate float route. AVIR sizing counts allocator
requests without creating coefficients; execution coefficients/queues stay within
the borrowed arena. Byte output prepares for overwrite. Worker resizer controls
persist; execution binds current scratch without a nested pool.

Checked downscale rejects enlargement and overlapping nonidentity views;
ordinary resize retains enlargement. CUDA callers supply context/stream,
dependencies, and source/destination custody; reusable buffers/tables follow
physical completion with bounded pressure. Configuration changes prepare
transactionally. Byte-input transfer tables retain backing and completion;
float-only inputs need none. Geometry axis tables are separate; growth/failed
preparation invalidates relevant reuse. Small footprints preserve direct row
sample/compensated order; large ones preserve strided traversal/reduction tree.
Alpha, thresholds, filtering, and rounding remain shared policy.

Resampling is recorded separately from source-cache identity and requires
recompilation when changed. Perceptual filtering can emphasize noise; it proves
no accuracy gain. [Performance interpretation](benchmark-performance.md)
separates numerical behavior from measurements.

## Loading a compiled file

[CompiledDataset](../src/backend/data/compiled/compiled_dataset.h) trusts
compiler-published sample facts for Explore, Train, Predict, Validate and diagnostics.

1. Map the regular file read-only with `MAP_SHARED`; admit header/format,
   dimensions, stride, limits, catalog, checked layout, exact offsets/length.
2. Copy the bounded physical index and count eligible entries, instances and runs.
3. Look up pixels and annotations by their recorded offsets as callers request them.

This format-12 opening path has no pixel hash. For Tensor13, the compiled
source reader defaults to [Auto](gpu-dma.md#storage-and-tensor-layout)
and accepts required DMA, H2D or GDRCopy explicitly. Its actual
selection and reason are visible in System Info while the reader is active.
Unsupported/truncated layouts fail. On-demand annotation views check requested
payload/joint extents and schema. Explicit mask availability reads flags,
including present-empty; Train requests no unused summary. Explore reads needed
class/mask metadata, never all runs for validation. `eligible_slots()` visits
status-bearing physical IDs without a dense-offset remap. Borrowed views cannot
outlive the dataset mapping/resident index.

A shared immutable `CompiledDataset` retains the opened inode, catalog and
index. Metadata inspection and ground-truth preparation can read this source
on the CPU. Pixel loaders can take the same handle. Supplying a path as well checks
that it still names the mapped file. An atomic path replacement leaves existing
handle-only reads on their admitted generation.

Open accepts cancellation and an optional existing pool. Index copies cancel
between bounded chunks; aggregation checks every slot and joins partitions
before publication. Explore uses gallery workers, registers stop before open,
and records non-crowd donor summaries in its parallel summary pass. Producer
[CompiledRecordChecks](../src/backend/data/compiled/compiled_file_utils.h)
admit encoding/copying before publication; readers do not repeat a full audit.

[DatasetLoader](../src/backend/data/loading/dataset_loader.h) produces leased GPU
batches:

```cpp
mmltk::backend::data::DatasetLoader loader({
    .compiled_path = "./compiled/train.bin", .batch_size = 32, .prefetch_factor = 6,
});
mmltk::backend::data::Batch batch{};
while (loader.next_batch(batch)) {
    loader.handoff_batch(batch, consumer_cuda_stream);
    // Enqueue work using batch.device_images and per-image annotations.
    loader.release_batch(batch, consumer_cuda_stream);
}
```

Handoff waits for transfer on the consumer stream, without device-wide sync.
Release records consumer completion; refill waits for it. Every checked-out
lease must release; stale/foreign leases fail.

RF-DETR training, training-session evaluation and compiled prediction/Validate
reserve a move-only batch lease before checkout. It owns the batch through
worker submission, handoff and release on the last consumer stream. An error
before handoff releases producer-side custody. If release cannot establish safe
reuse, the lease stops the loader workers and transfers the loader to terminal
CUDA custody with the failure status. [Dataset batch lease](../src/backend/models/rfdetr/core/dataset_batch_lease.h)

Sequential epochs walk eligible physical IDs using a cursor and keep only the
current ring slots' indices. An image limit caps the ordered prefix before
read-ahead. Ordinary shuffled epochs use
chunks `max(8,batch_size)` capped by population, shuffling chunks within roughly
256-image locality blocks and shuffling blocks while keeping each chunk ordered.
Blocks hold at least one full chunk. Rank sharding selects batch ordinals;
`drop_last` controls the final partial batch. Training instead supplies its
[session schedule](rfdetr-training.md#sparse-data-planning-and-stochastic-identity):
explicit draw order/rank slices/Resume offset are never reshuffled or reassigned.
Empty rank slices retain collectives without empty forward allocation.

Per slot, sorted physical descriptors improve read locality while destination
offsets preserve logical order, repeats, annotation pointers, and draw keys.
A cursor covers used labels/logical pixels, deduplicates repeated source advice,
and coalesces only contiguous source+destination copies. Training uses random
mapping advice plus explicit local ranges. Annotation-only `describe_batch`
supports [next-batch planning](rfdetr-training.md#bounded-next-batch-preparation)
without consuming pixels/cursor.

`MADV_WILLNEED` is advice. Optional bounded `MADV_POPULATE_READ` uses
`FileWorkQueue` on the existing reader pool; physical completion/capacity wakes
continuations. Gather turns copy at most 16 MiB with disjoint destinations and
yield to peers. H2D shares reader capacity; GDR serializes a slot through its
mapped owner. Each stream caps tasks by its configured workers even on a larger
borrowed pool; compiler class floors do not apply. Cancellation settles calls,
gathers, callbacks, and GPU owners before reuse.

### Prepared batch storage

Local slot count is `min(prefetch_depth,local_batch_count)`, retaining one slot
for zero batches. Each slot retains read descriptors, device storage, a transfer
event and a consumer event across fills. Worker count follows the available
chunks, slots and CPUs. H2D may use several
workers per large slot; `gather_workers=0` chooses prefetch factor, otherwise it
sets the ceiling. Evaluation/inference retain their configured reader ceiling
without clamping to slots.

Each slot prepares capacity for the configured batch size, capped by an explicit
image limit. Device pixel capacity is that count × `image_stride`.
H2D prepares reusable pinned host pixels. Loaders that stage annotations also
prepare host pixels and use `header.max_label_bytes` as their in-memory label
pitch. They copy only each entry's used label bytes. A background-only split
needs no label arena. Training uses labeled slots. Every validation pass and
compiled Predict use pixel-only slots, including when validation shares a file
with training. The evaluator and standalone sample capture read ground truth
directly from the immutable source. Indexed eligibility checks preserve the
physical slot IDs across gaps. A pixel-only GDR loader allocates host pixels
on demand for a scattered CPU view. Delivered `image_capacity_bytes` is the
active count × stride, including the partial final batch.
[Inference lanes and borrowed inputs](gpu-execution.md#inference-lanes-and-borrowed-inputs)

## Why compiled loading is fast

Compilation removes decode, conversion, resize, parsing, and transforms.
Flat-index lookup gives O(1) addresses for pixels and packed labels. Reusable
prefetch storage, pinned pages, workers, CUDA events, and copy streams overlap
I/O, transfer, and consumption. Adjacent indexed extents can coalesce across
writer mapping boundaries. Read/copy turns stay ≤16 MiB.
Mapping advice can be normal, sequential, or random.

Workers/pages follow [GPU-local CPU/NUMA placement](gpu-execution.md#device-and-numa-placement).
Independent bounded upload-completion and consumer-retirement queues have
local owner workers; delayed consumers cannot block unrelated uploads. Each
slot's retirement follows its transfer callback. GDR needs only consumer
retirement. Completion is event-driven without ordinary device-wide sync.

### Default H2D path

H2D is the initial fallback for Auto readers and the explicit `H2d` route.

Mapped pixels gather into persistent GPU-local NUMA-bound pinned host storage,
then one asynchronous packed-batch copy uses a nonblocking high-priority stream.
An event hands off the device slot. `host_images` may alias mapped pixels only
when the indexed pixel extents are contiguous in logical batch order. Other
batches use prepared host storage.

### GDRCopy path

Explicit `--gdrcopy` uses persistent GPU allocations CPU-mapped through GDRCopy:

```bash
./mmltk bench --compiled ./compiled/train.bin --batch-size 32 --epochs 1 --gdrcopy
```

Workers copy page-cache bytes into mapped GPU memory; CUDA events protect
consumer leases. This removes intermediate pinned staging/H2D DMA, but is not
storage-to-GPU DMA. Unsupported device/driver/gdrdrv/DMA-BUF mapping fails without
fallback. Scattered CPU access gathers on the caller under the slot execution
policy and retains the host allocation for reuse.

Use only options exposed by each command's help. Additional useful prefetch slots
cost full maximum-batch host/device/label storage; measure before increasing.
[GPU execution](gpu-execution.md#functional-gdr-checks) owns transport admission
and functional checks.

## Explore thumbnails and atlas residency

[CompiledImageStream](../src/backend/data/compiled/compiled_image_stream.h)
provides reusable read/host/device lanes, including an independent detail lane.
[GalleryReadScheduler](../src/controller/subsystems/explore/detail/gallery_read_scheduler.h)
owns stream/lane/callback/demand/ingress state;
[GalleryDescriptorStorage](../src/controller/subsystems/explore/detail/gallery_descriptor_storage.h)
owns pinned/device descriptors and augmentation scratch;
[ExploreHostAllocations](../src/controller/subsystems/explore/detail/gallery_host_allocations.h)
retains registered owners. `GalleryStream` coordinates them without exposing
mutable storage. Host pages survive H2D/D2H completion; GPU tiles instead retain
device allocation/read-write custody.

Place completed cached visible tiles first, then admit:

1. All visible rows, including partial rows, in row order.
2. Up to four neighboring rows forward in last nonzero scroll direction.
3. Up to four behind, nearest first; initial direction is increasing rows.

Each side clips independently. Priority controls admission, not completion;
in-flight work retains custody, reusable settled inputs can rebind, speculation
preserves foreground capacity. Scroll/viewport drives demand, never hover or
selection; latest measured viewport can arrive while busy.

Misses produce completed individual GPU cache tiles before atlas placement.
Pixel identity includes dataset incarnation, compiled image, augmentation
config/seed, and raster extent; filtered position/viewport rows are demand only.
Overlay validity is separate, preserving clean tiles/meaning across box/mask/class
changes. Label visibility is presentation state. Augmentation/donor choices do
not depend on batch order.

Cards fit original aspect inside square atlas cells/padding. Stretch samples the
full compiled canvas; Letterbox samples its reconstructed content rectangle;
missing source dimensions use canvas aspect. The [tile pass](../src/backend/imaging/explore/explore_render_core.cu)
samples that crop directly, clamping RGB and using the same mapping for boxes,
masks, joints, and native caption placement. Augmentation precedes presentation in
compiled-canvas coordinates.

Enable/reroll/disable retains completed tiles when dataset/incarnation/raster
match. `GalleryThumbnailCache::Retained` supplies pixels with their existing
`GalleryTileMeaning`; `Find` also requires current preview identity.
`refresh_pending` tiles stay drawable but need replacement. Incompatible identity
invalidates them. First atlas output restores retained visible tiles before
misses; each refreshed completion replaces pixels and meaning together. Semantic
overlay redraw during refresh uses retained meaning without claiming current
pixels, preserving displayed-label pairing through cancellation/partial progress.

[Thumbnail cache](../src/controller/subsystems/explore/detail/gallery_thumbnail_cache.h)
has bounded high-water capacity: admitted maximum viewport plus eight neighbor
rows, capped by dataset population and `kExploreVisibleItemCapacity`. Demand pins
precede eviction; physical readers/writers/rollback banks independently protect
in-flight data. Smaller demand retains capacity/useful entries. Pixel, clean/
semantic banks, lanes, descriptors, and metadata all cost storage; diagnostic
subset byte categories must not be double-counted. `PhysicalRow` plus actual
pitch defines tile addresses, never demand/vector capacity.

[GalleryAtlas](../src/controller/subsystems/explore/detail/gallery_atlas.h)
keeps allocation-specific directories of layout generation, initialized cells,
and clean/semantic meaning, with circular physical rows. Each candidate
reconciles its own potentially older contents; no full-atlas baseline copy.
Initialize invalid cells, add placeholders for missing visible tiles, clear
removed/unused cells and partial-row padding, preserve matching overlaps.
Invalidate touched entries before GPU writes; install meaning only after
settlement. Failed/cancelled writes leave cells invalid and preserve the last
committed product. Detail output invalidates its acquired atlas directory before
copy/growth/clear.

The published atlas pairs physical row capacity and origin with the visible
row count, columns, compiled IDs, ready slots and label metadata. Reuse
preserves that pairing even as the next viewport changes. A partial grid
row contributes to demand. Stage's filmstrip requests one row and reuses
one of those cells for the featured preview. Gutters, caption bands and
selection borders consume no atlas cells. See [GPU sampling](gpu-execution.md#explore-atlas-sampling)
and [gallery interaction](gui-interaction.md#explore-gallery-and-displayed-geometry).
