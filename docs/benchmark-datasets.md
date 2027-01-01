# Built-in benchmark datasets

Choose a recipe in [Dataset](gui-interaction.md#dataset-compilation-controls)
or compile COCO mix from the CLI. Give [the cache](commands.md#benchmark-cache-selection)
and compiled output separate locations.

```bash
./mmltk rfdetr compile --compile-benchmark-dataset 432 \
  --output-dir ./compiled --cache-dir ./.cache/benchmark-dataset/v1
./mmltk info --compiled ./compiled/train.bin
./mmltk info --compiled ./compiled/val.bin
```

Compare both counts with `benchmark_manifest.json`. Record the recipe,
validation labels, recovery choice and [resize policy](datasets.md#resize-geometry)
when comparing training runs.

## Recipes and validation membership

All recipes map foreground classes to COCO80. Pick validation membership
before comparing metrics.

| Goal | Training | Validation |
| --- | --- | --- |
| COCO 2017 | Stock or COCONut masks on train2017, optional extras | Stock or relabeled val2017, independently selected |
| COCO mix | COCO plus deterministic Objects365 v2 and Open Images v7 samples | Stock val2017 |
| Full COCONut | B, Large and unique XL extensions | Stock or relabeled val2017, or relabeled val2017 with the Objects365 extension |

With enhanced COCO training masks, **COCO unlabeled** selects B instead
of S. **Objects365** adds Large and XL. Training extras leave validation
unchanged. Large takes precedence over XL for a repeated image.
Consult the [release catalog](../src/backend/data/benchmark/coconut/coconut_catalog.cpp)
for source files, sizes and integrity checks, and the
[mix recipe](../src/backend/data/benchmark/benchmark_custom_recipe.cpp)
for sampling and class mapping.

## Native import and provenance

```text
archive → physical image ──┐
                           ├─ match source, image, generation and geometry
labels  → normalized rows ─┘       → select membership → publish split
```

The join uses physical identity. A row number or filename fragment can
identify the wrong image. Keep original IDs, mask support, box, area, crowd
and ignore decisions independent of the mapped class. Equal boxes can
represent different objects. The [importer](../src/backend/data/benchmark/coconut/coconut_recipe.cpp)
excludes validation images from training.

### Rejections and incomplete ordinals

A valid background requires evidence that the image has no foreground.
Retain healthy labels when only some fail. If all required foreground fails,
geometry disagrees or pixels remain unreadable, the sample is excluded.

- Check the manifest for current omissions and `incomplete_ordinal_images`.
  If an earlier source extent is unknown, later annotation positions are
  local to the known extent.
- Look for `failed.txt` at the nearest `.cache` ancestor or custom cache
  root. It appends rejection details across attempts. Match by release,
  member and image identity before drawing conclusions.
- Run the [image diagnostic](commands.md#benchmark-image-geometry) to
  compare original labels, pixels and compiled geometry.

## Optional dropped-mask recovery

Enable **Recover missing masks** and recompile to recover eligible COCO
training or validation masks before resizing. This option is off by default.
It requires the matching stock instances split. Unlabeled and Objects365
images have no stock COCO recovery source.

[Recovery](../src/backend/data/benchmark/coconut/annotations/coconut_mask_recovery.cpp)
targets declared foreground without support or a box. A boxed empty mask
already has meaning. Within one category, crowd and ignore group, survivors
must match distinct originals unambiguously and the remaining originals
must fill the dropped slots exactly. Recovery retains segment identities
and subtracts restored pixels from surviving masks to avoid double labeling.

If optional originals are unavailable, check the warning and retry with the
same cache. Selecting stock masks makes those originals required.

## Overlapping acquisition, labels, and pixels

Acquisition, normalization and image conversion overlap on a
[shared worker pool](compile-execution.md#owners-and-ready-work). A completed
pixel can wait for labels or a replacement claim. A failed source withdraws
only dependent work. The [writer](../src/backend/data/benchmark/pipeline/benchmark_writer.cpp)
keeps the physical slot stable when a higher priority claim arrives.

## Persistent cache and publication

Keep downloads, extracted images, normalized indexes and locks across
retries. Keep source, cache, shards, staging and final output disjoint.
Both splits need healthy samples. A failed or cancelled compile preserves
previously published output. Review [publication boundaries](compile-execution.md#filesystem-publication)
before replacing a destination.

### Reuse and repair

1. Retry with the same cache. A valid normalized index can avoid reacquiring
   annotations. A valid image inventory can avoid archive traversal.
2. If an image is missing, check the selected group's proof and the
   retained archive. The compiler verifies pinned inputs before replacement.
   A matching artifact can contain a locally unusable row.
3. Allow bounded repair to finish. COCONut limits archive admissions to
   three. COCO mix can quarantine a member. Check the manifest for actual
   omissions. Address storage, permission and capacity failures before retrying.

### Generation and reader lifetime

Readers keep the bytes of their admitted generation through completion.
Repair settles affected borrowers and invalidates dependent proofs before
reuse. Leave locks and staged files to the owner. Replacing an archive
manually while it is open can separate labels from their image generation.

### Recovery-derived annotation caches

A recovery result binds its base inputs, physical namespace, policy and
stock annotation identity. Changing a dependency selects a fresh derived
index. Base images and valid original indexes remain reusable.

## Reading compilation progress

| Track | Read it as |
| --- | --- |
| Acquisition | Bytes transferred or admitted from cache. Directory sources skip acquisition. |
| Labels and masks | Import or sampling work for a recipe, prepared images for a Directory source |
| Pixels | Completed image slots across the requested splits |

Totals stay unknown while any contributing extent is unresolved. Repair
can withdraw completed work. If one track stands still, check the others,
then inspect [compilation traces](logging.md#benchmark-compilation-traces)
for resource waits or [final synchronization](compile-execution.md#file-preparation-and-settlement).

## Cache formats and capacity

Budget for downloads, expanded images, annotation indexes, intermediate
writes and final [compiled storage](datasets.md#compiled-binary-format).
RGB alone takes `12 × width × height` bytes per compiled image before
alignment. Include the previous generation during replacement. Treat
[normalized records](../src/backend/data/benchmark/annotations/benchmark_annotations.cpp)
and [inventory proofs](../src/backend/data/benchmark/coconut/inventory/coconut_inventory.h)
as compiler-owned data. Rebuild incompatible entries from admitted inputs.
