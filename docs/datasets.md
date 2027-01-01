# Source datasets and compilation

Choose a Directory source for your own images, a [benchmark recipe](benchmark-datasets.md)
for a managed download or a [projection](#projected-training-splits) to share
compiled pixels between learning profiles.

## Compile and inspect

Pair each PNG with a JSONL file. Start each split at `000001`, number
consecutively and leave the JSONL file empty for a background image.

```text
dataset/
  categories.json
  train/000001.png
  train/000001.jsonl
  val/000001.png
  val/000001.jsonl
```

```bash
./mmltk compile --source-dir ./dataset --output-dir ./compiled --split train --width 432 --height 432
./mmltk compile --source-dir ./dataset --output-dir ./compiled --split val --width 432 --height 432
./mmltk info --compiled ./compiled/train.bin
./mmltk bench --compiled ./compiled/train.bin --batch-size 32 --epochs 1
```

Keep the destination outside the source. `compile` writes one split. To
compile both splits at one square size, use this command.

```bash
./mmltk rfdetr compile --source-dir ./dataset --output-dir ./compiled --resolution 432
```

Confirm the count, class order and stride in `info`. Use `bench` to measure
the actual reader, including the reported consumer workload. For a slow
build, check [where work is waiting](compile-execution.md).

## Category table

Define one to 256 classes in `categories.json`. Give each a unique name
of up to 31 bytes and a consecutive ID starting at zero or one. The compiler
normalizes IDs to a zero-based foreground catalog. Optional
`splits.<name>.total` lets it open exactly that many pairs without discovery.

```json
{"classes":[{"id":1,"name":"animal","keypoints":["left_eye","right_eye"],
 "skeleton":[[0,1]],"horizontal_flip":[1,0],"oks_sigmas":[0.025,0.025]}]}
```

Omit the four joint fields for detection or masks alone. For keypoints,
use unique joint names, zero-based undirected skeleton edges, one flip
partner and one finite positive evaluation sigma per joint. Two flips
must restore the joint order. Match [joint meaning](../src/backend/data/catalog/keypoint_schema.h)
across training, validation and model admission.

## Instance records

Write one object per line in **source pixel coordinates**. For the example
above, three 24-pixel runs start at x = 10 on rows 20, 21 and 22.

```json
{"class":"animal","bbox_xyxy":[10,20,34,23],"image_size_wh":[432,432],"mask_rle_encoding":"row_major_start_length","mask_rle":"8650:24 9082:24 9514:24","keypoints":[15,21,2,28,21,1]}
```

- Match `class` by name. Supply a finite, strictly ordered box or a mask
  with foreground. A supplied box takes precedence. To convert normalized
  boxes, multiply x by width and y by height.
- For masks, encode sorted, disjoint `start:length` runs using zero-based
  `y × width + x` and positive lengths. Include `mask_rle_encoding`. An
  empty string preserves mask presence. Box-only objects support detection.
- For each declared joint, supply x, y and visibility in order. Use
  `0,0,0` for an unannotated joint, visibility 1 for occluded and 2 for visible.
- When present, `image_size_wh` must match the PNG and all `image_id` values
  in a file must agree. Preserve original `id`, `category_id`, `iscrowd`,
  `ignore` and `area` where available. Missing area uses mask pixels if
  supplied, otherwise box area.

If admission fails, check the [label reader](../src/backend/data/compiler/dataset_compiler_scan_labels.cpp)
against the original image and the exact line reported.

## Resize geometry

**Stretch** scales each axis independently. `--resize-mode Letterbox` fits the
image inside the target, centers it and pads with black. A single transform
places RGB, boxes, masks and joints. The [Original view](gui-interaction.md#original-view-and-annotation-import)
uses the saved geometry to restore aspect. Recompile to change geometry or
sampling.

### RGB resampling methods

| `--resize-method` | Choose it for |
| --- | --- |
| `Native` | Default AVIR byte resize followed by planar float conversion |
| `TorchBilinear` | Float bilinear comparison with ordinary upstream file prediction |
| `TorchBilinearAntialias` | Antialiased float shrinking without an intermediate RGB8 rounding step |

### Categorical mask sampling

[Mask resampling](../src/backend/data/mask_rle_utils.cpp) maps class membership
by nearest pixel center. A thin mask can vanish after shrinking while the
continuous box remains valid. Inspect small objects at training resolution.

### Optional perceptual downscaling

Use `--perceptual-downscale` with Native to change RGB shrinking. Enlarging
either axis uses AVIR. Compare validation quality at the same split, geometry
and model settings before adopting a different sampler.

## Projected training splits

Compile one file-backed Stretch Tensor13 pair. For each
[learning profile](rfdetr-workflows.md#learning-profiles), project to a new
directory. The supplied profiles all begin with `person`.

```bash
./mmltk rfdetr compile --source-dir ./dataset --output-dir ./compiled-xbox/source640 \
  --resolution 640 --resize-mode Stretch --format Tensor13 --backend File
for profile in person scope hud
do
  ./mmltk project --profile "$profile" --source ./compiled-xbox/source640 \
    --output "./compiled-xbox/$profile"
  ./mmltk info --compiled "./compiled-xbox/$profile/train.bin"
  ./mmltk info --compiled "./compiled-xbox/$profile/val.bin"
done
```

The [projector](../src/backend/data/compiled/images/compiled_projection.cpp)
retains only images and labels matching the profile's first class. Both splits
need matches. The full profile catalog survives, so other classes still need
positive examples. Pixels are resampled on read. Keep the source, symlinks
and shards in place. A missing or replaced generation breaks the binding.
Use automatic transfer for this gather path.

## Directory datasets exported by Explore

[Export visible classes](gui-interaction.md#export-visible-classes) uses the
committed filtered order, including offscreen images. Each object must belong
to a visible class and supply every requested annotation type. Images with
no qualifying objects are skipped. The clean PNG and labels share the
compiled canvas including padding. Check `export.json` for class remapping,
physical slots and source provenance before compiling the new dataset.

## Live training segments

Compile the **segment** reported by [Live or Annotation](live-samples.md).
Its `train` split contains numbered pairs and per-image provenance sidecars.
A numbered crop retains native dimensions and profile-local labels. Full
image uses one transform for pixels and labels. Check `segment.json` for
source geometry and models, and `policy-<revision>.json` for selection rules.

A new geometry, model generation, catalog or destination starts a new
segment. Each reviewed revision has its own segment. The [publisher](../src/backend/data/directory_writer.cpp)
advances `categories.json` through consecutive complete pairs, so a later
failure leaves the published prefix usable.

## Compiled binary format

| Use | Storage | Dependency |
| --- | --- | --- |
| Default `Legacy12` | Indexed split file | Self-contained RGB and labels |
| `Tensor13` | `dataset.mmltk` coordinator and split links | Shards shared across splits |
| `project` output | Local split index and labels | Immutable Tensor13 source |

### Payload placement and publication

```text
Directory pairs or benchmark members
  ├─ pixels ──────┐
  └─ annotations ─┴─ join by source ID → seal index → publish
```

Directory pixels follow input order. A benchmark build can interleave
pixel runs and labels as sources become ready. Use the published index
for random access. [Settlement](compile-execution.md#file-preparation-and-settlement)
waits for required writes. See [storage and migration](gpu-dma.md#storage-and-tensor-layout)
for Tensor13 publication.

### File header

Check the [split header](../src/backend/data/compiled/compiled_format.h)
for compiled dimensions, class order, resize mode and maximum label size.
The [Tensor13 layout](../src/backend/data/compiled/compiled_tensor_format.h)
keeps pixel, target and semantic extents independently addressable.

### Per-image index

Use the eligible count for work estimates and the physical slot extent
for indexing. A slot can be inactive. Projected slots point back to source
images. Preserve the distinction between source image identity and display
position when tracing a bad sample.

### Instances and masks

Instance records, runs and optional joint spans use the same object order.
Check mask presence separately from run count. A partial source ordinal
locates an annotation only within its known source extent. Use the
[packed declarations](../src/backend/data/compiled/compiled_format.h) for field
units, presence flags and source identity.

## Loading a compiled file

[Compiled readers](../src/backend/data/compiled/compiled_dataset.cpp) open
the recorded index and read payloads on demand. A fast open does not
demonstrate that every payload is readable.

### Consume a batch

Keep a [batch lease](../src/backend/models/rfdetr/core/dataset_batch_lease.h)
through the last GPU read. Order the consumer stream after transfer, consume
borrowed fragments on that stream and release on every path. Refill waits
for completion. Use the [CLI benchmark](../src/entrypoints/cli/cli.cpp) as a
worked example.

### Epoch order and read planning

Sequential reads follow eligible IDs. Ordinary shuffle groups nearby
reads for locality. Training preserves the [session schedule](rfdetr-training.md#sparse-data-planning-and-stochastic-identity)
and Resume offset. Physical reads may coalesce without changing logical
sample or annotation order.

### Prepared batch storage

Prefetch depth bounds the number of reusable slots. Staged labels reserve
space for the largest record. A background-only split needs no label arena.
If host memory is tight, compare a smaller prefetch depth before adding
gather workers.

## Why compiled loading is fast

Compilation pays decode and resize costs once. The index locates planar
float RGB directly. [Transfer selection](gpu-dma.md#select-a-reader) decides
how those bytes reach the model.

### Default H2D path

When direct transfer is unavailable, workers gather into pinned host
buffers and overlap CUDA copies with consumption of ready slots.

### GDRCopy path

On a supported host, compare `./mmltk bench --compiled ./compiled/train.bin
--batch-size 32 --epochs 1 --gdrcopy` against the same H2D workload.
Check the reported route and [functional checks](gpu-execution.md#functional-gdr-checks).

## Explore thumbnails and atlas residency

[Explore](gui-interaction.md#explore-gallery-and-displayed-geometry) prioritizes
visible tiles, then nearby rows in the scroll direction. A clean tile can
serve several overlay choices. Reroll keeps the prior image and matching
geometry visible until the replacement is ready. Detail has its own read
lane, so scrolling can continue while a full image loads.
