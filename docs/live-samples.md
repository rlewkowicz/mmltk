# Collect and review Live training samples

[Start capture](gui-interaction.md#live-capture-and-analysis), apply your
crops and enable a model. Choose a target in **Samples**. Verify the
decisions with **Hold frame** before collecting automatically.

```text
capture → analyze each crop → apply class and region rules → refine masks
                ├─ numbered target → local proposals and native pixels
                └─ full image → stitched results and selected output size
                               ↓
                  Keep, collect or review → Directory segment
```

## Live profiles

A Live profile restores capture and display settings. A
[learning profile](rfdetr-workflows.md#learning-profiles) defines a training
catalog, native crop size and model preset.

1. Apply crop and assist drafts. Name the Live setup, then **Save** or
   **Update**. User profiles normally live in `.mmltk-data/live-profiles/`.
2. Stop Live before loading another setup. Check the source, devices,
   model assignments, class rules, assists and sample destination.
3. Start capture and authorize the monitor when prompted. Apply the crops.
   Spatial rules require matching source kind, dimensions and sampled rectangle.

## Xbox 1080p four crops

With Live stopped, load **Built-in · Xbox 1080p — Four crops**. Start Live,
check the rectangles and select **Apply and save**. The setup retains the selected
source, GPU and video device. With the [supplied profiles](../training-profiles)
the two sides share one model. The inset uses a separate model so it can
overlap the center.

| Crop | Size | Horizontal offset | Model and inference classes |
| --- | --- | --- | --- |
| 1 and 3 | 640 × 640 | −495 and +495 | Small, `person` only |
| 2 | 350 × 350 | Centered | Seg Medium, all classes |
| 4 | 100 × 100 | Centered | Seg Nano, all classes |

All three square sizes need matching profiles. The first match in catalog
order wins. Check the initial target, crop 1 under `./dataset/`, and save
a named copy to customize the setup.

## Choose what to save

Set a destination outside existing datasets. Confirm size, classes and
destination in the [target controls](../src/frontend/iced/src/view/live/samples.rs).

- **Full image** uses the bounding rectangle of applied crops and stitched
  training decisions. Match a compiled split, keep the capture size or
  choose custom dimensions. Check Letterbox or Stretch before saving. If
  using a split, retain it through review because publication rechecks its identity.
- **Numbered crop** requires an exact square profile match. The
  [sample writer](../src/backend/media/live/samples/live_training_sample.cpp)
  keeps clean native pixels and crop-local proposals before cross-crop
  suppression. Matching classes follow profile order. Find the segment in
  `<destination>/<profile-key>/samples-*`. Recheck the target after crop edits.

Incomplete analysis or refinement blocks saving. Raw output slots need a
named foreground catalog for training.

## Classes and regions

Choose a class, check its confidence threshold and inspect its count.
The detection cap and overlay switches affect display. Mask stacking also
changes saved geometry. Front classes cut covered pixels out of lower
masks. Equal levels retain overlap and holes stay open.

Draw a class rectangle to restrict display or a background rectangle
to reject contained proposals. The [decision policy](../src/backend/media/live/decision/live_detection_policy.cpp)
checks the original box before clipping. A crossing object can still
retain its training label. Enable **Allow cutoff** to accept positive
overlap, clip the mask and refit the box. Recheck regions after changing
source geometry.

### Collect whole background crops

Mark negative crops **Background** and select **Include in saves** for each
one to collect. Enable **Save FPs**. A detection meeting its threshold
triggers one clean image with empty labels per qualifying crop. With no
whole crops selected, a background rectangle can trigger a sample that
retains other positive objects. Check **images saved** for completed writes.

## Live assists and selections

Assists reevaluate each frame in layer order. Hold one image while tuning
the [selection controls](../src/frontend/iced/src/view/shared/image_assist.rs).

1. Select a class and scope. Refine an existing mask or box, or use a class
   region to author a mask without a detection.
2. Preview color or edge criteria. Use wand or paint to limit connected
   selection. Seeds stay at their image coordinates on subsequent frames.
3. Add, suppress, intersect or replace pixels. For a leaking fill, inspect
   the black and white edge preview, close gaps or require closed boundaries.
   Smart fill needs an existing hint. A layer restricted to prior suppression
   needs an earlier subtraction.
4. Check contour smoothing, minimum width, island filtering, enclosed holes
   and maximum width in that order. Inspect thin features and fitted boxes.
5. Verify the final mask, then **Save assist settings**. Hiding a preview
   leaves the edit active. Disable the layer to exclude it. Model confidence
   stays unchanged. Authored masks have no model score.

## Collect, keep or review

**Hold frame** requests the displayed analysis. If it expired, use **Hold next**
for the next complete result, even with zero detections. Wait for the held
image before acting. Capture continues. **Resume** returns to the live stream.

| Action | Result |
| --- | --- |
| **Start collection** | Save qualifying backgrounds automatically, even when a completed frame skips display |
| **Keep** | Save the held selection. A second request for the same accepted frame and crop returns its receipt. |
| **Refine** | Open an independent training review, edit objects and masks, then **Save reviewed training sample** in a fresh segment |
| [Hold and annotate](gui-interaction.md#hold-and-annotate) | Open an ordinary document from visible detections and authored masks |

**Stop collection** drains accepted writes. Check failures and the
**Compilable segment** path in Samples. If reviewed publication is uncertain,
choose **Check original publication** before retrying. Compile the
[segment directory](datasets.md#live-training-segments) to use it for training.
