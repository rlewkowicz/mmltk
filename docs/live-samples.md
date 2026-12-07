# Collect and review Live training samples

[Wiki index](README.md) · [Start screen or camera capture](gui-interaction.md#live-capture-and-analysis) · [Directory output](datasets.md#live-training-segments)

Apply a capture crop and enable a model on the Live page. **Classes**,
**Regions** and **Assist** control how Live interprets the model's proposals.
**Samples** controls where the whole crop and its training annotations are saved.
The same controls work with a monitor or video device.

## Choose what to save

In **Samples**, choose a destination outside any existing Directory dataset.
The default is `./live-samples/`. **Preferred capture crop (px)** sets the
centered starting crop for a capture session. **Saved image size** controls
the dimensions written to disk.

| Saved image size | Geometry used by the writer |
| --- | --- |
| **Match compiled dataset** (default) | Use the validated dimensions of the compiled split selected in Explore. **Select bin** overrides it for Live. **Use selected dataset** restores the Explore selection. |
| **Capture size** | Use the width and height of this sample's committed crop. |
| **Custom** | Use the saved width and height entered here. |

**Resize geometry** independently selects **Match dataset**, **Letterbox** or
**Stretch**. With no existing bin, **Capture size** and **Custom** use Letterbox
when resize is set to match. **Match compiled dataset** needs an existing bin.
Live reports an inspection error on a selected file when its dimensions or
resize mode are required. Check the displayed dimensions, resize mode and
destination before collecting. Saving requires an identified foreground
catalog with class names that fit the Directory format. Raw output slots
remain inspectable. [Sample controls](../src/frontend/iced/src/view/live/samples.rs) · [Geometry resolution](../src/controller/subsystems/live/live_system.cpp)

## Classes and regions

**Classes** lists the admitted model catalog, including classes with no
detections. Each named class inherits global **Confidence**, initially 0.25,
until you set an override. **Inherit global** clears it. An override follows
the class name and joint schema across compatible models. The panel contains
class controls only; detections are drawn in the workspace. Use **Refine in
Annotation** to inspect a held proposal's confidence, evidence and decision.

The **Labels**, **Masks**, **Boxes** and **Skeletons** checkboxes below the
workspace independently control visible overlays while capture continues.
They preserve the model results and training sample labels.

In **Regions**, choose **Draw class rectangle** or **Draw background**, then
drag on the processed capture. Class rectangles require a named class.
Background rectangles can apply to one class or all classes. A rectangle
remains bound to its source, capture session, geometry generation and crop.
Loading saved settings clears the old session binding. The page identifies
rectangles belonging to another mapping.

| Rule | Effect on a proposal |
| --- | --- |
| Class-allowed rectangles | An adjusted score at or above the class threshold can display if one enabled rectangle fully contains the original proposal. A class with no matching rectangles may display anywhere. |
| Background rectangle | Full containment excludes the targeted candidate from display and training. If either its raw or adjusted score reaches the threshold, it triggers automatic collection while collection is active. |
| Partial background overlap | Semantic drawing is clipped inside background regions. A crossing object can retain its training label and carries an overlap flag for review. |

Live checks containment on the full proposal before clipping to the image. An
allowed-region display restriction still preserves qualifying training objects.
[Class controls](../src/frontend/iced/src/view/live/classes.rs) · [Region controls](../src/frontend/iced/src/view/live/regions.rs) · [Decision rules](../src/backend/media/live/live_detection_policy.cpp)

## Live assists and selections

Assists run on the live feed. **Hold drawn frame** retains the analyzed image
currently on screen; **Hold next analysis** waits for the next eligible result,
including an empty result. Capture continues. **Resume** follows capture again.

1. In **Assist**, add a layer and choose **Boost** or **Suppress**, strength,
   and affected classes. Choose the whole image or **Pick region in image**,
   then **Inside** or **Outside**. Inversion complements selection within that
   chosen area; it does not swap the boost/suppress effect.
2. **Pick color in image** samples clean pixels. Apply the swatch and adjust
   **Color tolerance**. Lower/upper HSV core and falloff controls remain available
   for asymmetric matching. Hue wraps; white/gray samples use saturation/value.
3. Choose Canny, Sobel or Scharr and adjust smoothing and thresholds. Enable
   **Select connected regions** for **Wand add** and **Wand subtract**. Edges
   bound traversal; **Include the edge boundary** also includes the adjacent
   barrier pixels. **Paint add/subtract** places soft circular brush dabs, with
   radius and hardness. Enabled color and edge criteria constrain each dab to
   its clicked component. With both criteria off, brush dabs are unrestricted.
4. **Solid coverage** controls how much of a fuzzy match is fully selected.
   **Grow**, **Shrink** and **Close** adjust the selection; **Feather / bleed**
   softens it spatially. Operations share ordered undo/redo. Recipes retain a
   bounded click history and re-evaluate its coordinates on later frames; this
   is not object tracking.
5. **Workspace overlay** offers combined influence, layer influence, wand
   selection, and edges. Orange boosts, blue suppresses, and white shows
   selection/edges. Selection opacity shows fractional coverage. Threshold,
   effect and recipe edits update decisions without another forward pass.
   **Save assist settings** persists the draft; **Discard changes** restores
   the saved recipe.

Live clicks acquire the exact displayed source if it is still available,
without pinning a history of GPU frames. An expired frame is refused; retry
or hold the image for precise work. The tolerance, solid-coverage, grow and
feather controls follow the interaction concepts in
[Krita's contiguous selection tool](https://docs.krita.org/en/reference_manual/tools/contiguous_select.html).

Live sums the applicable layer contributions at each pixel, clamps the result
to `[-1, 1]`, and averages it over the candidate's nonempty mask support
or its clipped box when no mask pixels contribute. It adds gain times evidence
to the raw log odds, preserving the raw confidence for inspection. A missing
assist result leaves the raw score available with a failure detail. Held edits
can evaluate the same candidates again using their original pixels.
[Assist controls](../src/frontend/iced/src/view/live/assist.rs) · [Shared selection controls](../src/frontend/iced/src/view/shared/image_assist.rs) · [GPU image assistance](gpu-execution.md#image-assistance)

## Collect, keep or review

| Action | What gets saved |
| --- | --- |
| **Start collection** | Each admitted inference whose initial decision triggers a background rule supplies one full crop. The writer removes the designated background proposals and keeps other qualifying objects. With none left, it writes a valid background image with an empty label file. |
| **Keep** | Save the held frame with the decisions paired to the drawn selection. Automatic collection can be idle. Repeating Keep on an already admitted completion shows its existing receipt. |
| **Refine in Annotation** | Open an independent editable document from the held training selection. Use the normal object, mask, keypoint and history controls to correct it. **Save reviewed training sample** publishes the chosen document revision in a fresh segment. |

In Annotation, inspect an original proposal to see its model decision and its
pre-clip and visible boxes. Pick a clean color or add/subtract seeds, then use
**Preview selection**. With that preview drawn, **Replace**, **Add** or
**Subtract** edits the selected object's mask. **Create** makes a mask for the
selected class. Applying is a document edit with undo/redo. **Return to Live**
returns to capture. A reviewed save records which output labels came from
model proposals and which objects were added by hand.
[Annotation review](../src/frontend/iced/src/view/annotation/review.rs) · [Reviewed publication](../src/controller/subsystems/annotation/annotation_training_writer.cpp)

**Stop collection** lets admitted writes finish. Under storage pressure Live
waits before submitting further model work while capture keeps taking input.
The Samples panel shows pending and failed frames, the last receipt and the
**Compilable segment** path after publication. Choose that directory as the
Directory compiler source. A reviewed save with uncertain publication offers
**Check original publication** to verify the existing result.
[Writer and segment contents](datasets.md#live-training-segments)
