# Collect and review Live training samples

[Wiki index](README.md) · [Start screen or camera capture](gui-interaction.md#live-capture-and-analysis) · [Directory output](datasets.md#live-training-segments)

Apply a capture crop and enable a model on the Live page. **Classes**,
**Regions** and **Assist** control how Live interprets the model's proposals.
**Samples** controls where the whole crop and its training annotations are saved.
The same controls work with a monitor or video device.

## Live profiles

Enter a name in **Profiles** and choose **Save profile**. An existing name
offers **Update profile**. Profiles include the Live source/device, crop sizes and
offsets, model and display settings, class rules, regions, assist layers and sample
settings. Apply crop and assist drafts before saving. Saving can run during capture;
stop Live before selecting and loading another profile. Other workflows stay unchanged.

Profiles are separate JSON files in `.mmltk-data/live-profiles/` beside the GUI
settings file. Resetting application settings preserves them. Profiles
retain saved values when new controls are added; absent fields use their declared
defaults, including fields inside assist layers. Invalid values are rejected
without applying the profile. Spatial recipes
reactivate only for the same source kind, source dimensions and sampled rectangle;
they bind to the new capture session after crop application. A differently sized
or positioned capture leaves those recipes inactive. Screen capture still uses
the desktop sharing dialog to select a monitor.

## Choose what to save

In the right-hand Live inspector, open **Samples** and choose a destination outside any
existing Directory dataset. The default is `./live-samples/`.
**Saved image size** and **Resize geometry** set the dimensions and mapping
written to disk. **Hold frame**, **Keep** and **Refine**
sit beside the viewer's other image actions and remain available across editor
tabs when their input is ready. The crop editor saves capture sizes and
offsets. With several inference crops, kept samples retain their bounding
union and stitched training annotations. Automatic per-crop negatives save
each selected crop. Display smoothing preserves the original training geometry.
[Crop editor](gui-interaction.md#live-capture-and-analysis)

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
detections. Search by name or raw output slot. The sort button cycles
**Catalog**, **A–Z** and **Most seen**. With a matching image, **In frame**
shows only classes with objects passing display rules. Most seen orders by
that count with catalog order breaking ties. These controls preserve the
original class identities.

Select a class to open its editor above the list. It shows the inherited or
overridden confidence and, when a matching analyzed image is available, the
number of objects passing display rules. Each named class inherits **Minimum model confidence**, initially 0.25,
until you set an override. **Maximum detections** keeps the highest model-score
eligible objects of that class after region filtering and stitching across all crops;
**0** means unlimited. An out-of-region object cannot consume a valid object's slot.
It affects displayed boxes, masks and skeletons, preserving training labels and
background collection. **Reset class overrides** clears confidence, maximum
detections and mask order. An override follows
the class name and joint schema across compatible models. The panel contains
class controls only. Detections are drawn in the workspace. Use **Refine**
to inspect a held proposal's confidence and decision in Annotation.
**Add assist layer** opens a new named layer targeting that class, with its own
color selection and mask refinement controls.

**Mask stacking** starts every class at **Back**. **Bring to front** places that
class above the current front class; **Send to back** restores level zero.
Higher classes cut their actual mask pixels out of lower classes after assist
refinement, across all capture crops. Holes in a front mask remain transparent.
Classes at the same level keep their overlaps. Confidence filtering still applies
to model detections, and stacking changes neither model scores nor thresholds.
Cutouts and fitted bounds are retained by Keep and Annotation; fully covered masks
produce no annotation. Stacking also applies to masks built by region layers.
The workspace respects this order after display smoothing. Settings retain the
order by class identity; adding this option leaves existing settings at Back.

The **Labels**, **Masks**, **Boxes** and **Skeletons** checkboxes below the
workspace independently control visible overlays while capture continues.
They preserve the model results and training sample labels.

In **Regions**, choose **Draw class rectangle** or **Draw background**, then
drag on the processed capture. Class rectangles require a named class.
Background rectangles can apply to one class or all classes. A rectangle
remains bound to its source, capture session, geometry generation and crop.
Loading saved settings clears the old session binding. The page identifies
rectangles belonging to another mapping. Loaded profiles explicitly permit rebinding
to their matching source geometry as described above.

Each applied crop also has **Background** and **Include in saves** checkboxes.
These take effect on subsequent decisions while capture continues. **Background**
designates the entire crop as negative; **Include in saves** selects which of
those crops can be collected. Turn on **Save FPs** to start the existing sample
writer, and turn it off to finish admitted writes. Any model detection
meeting its class threshold triggers one unlabeled image of that crop per
qualifying frame. Multiple detections in one crop still save one image; qualifying
left and right crops save independently, without including the center.
The fixed-width **images saved** counter beside **Save FPs** counts completed
image publications for the collection run. It remains visible after stopping;
starting a new collection resets it.

Crop choices follow their numbered positions in the saved capture layout. The
writer crops clean GPU pixels, applies the selected saved size and resize mode,
then publishes ordinary Directory segments under the Samples destination. Each
negative PNG has an empty label file and provenance recording its crop and source
frame. When crop choices are active, unchecked crops are excluded from automatic
collection; manually keeping a frame remains independent.

| Rule | Effect on a proposal |
| --- | --- |
| Class-allowed rectangles | A model score at or above the class threshold can display if one enabled rectangle fully contains the original proposal. A class with no matching rectangles may display anywhere. |
| Background rectangle | Full containment excludes the targeted candidate from display and training. If its model score reaches the threshold, it triggers automatic collection while collection is active. |
| Partial background overlap | Semantic drawing is clipped inside background regions. A crossing object can retain its training label and carries an overlap flag for review. |

Live checks containment on the full proposal before clipping to the image. An
allowed-region display restriction still preserves qualifying training objects.
The final GPU draw clips each class's masks and boxes to the union of its allowed
rectangles, including authored masks and tracking transforms. Constrained box
strokes sit inside the box. This display restriction does not erase other classes
or alter original inference facts.
Each rectangle has **Allow cutoff**, off by default. Enabling it accepts any
positive-area overlap and cuts the object's mask and fitted box to the allowed
region. Multiple cutoff regions retain their union, including empty gaps between
them. The clipped result is used for display, Annotation and saved samples. For background
rectangles, that also makes crossing detections qualify for negative collection.
[Class controls](../src/frontend/iced/src/view/live/classes.rs) · [Region controls](../src/frontend/iced/src/view/live/regions.rs) · [Decision rules](../src/backend/media/live/live_detection_policy.cpp)

## Live assists and selections

Under the workspace, **Neon masks** draws the final displayed masks in
RGB **0, 255, 0**. **Opacity (%)** starts at **70%** and updates live.
These display settings are saved with Live profiles. They leave clean images,
model scores and training mask pixels unchanged.

Integer-valued assist controls pair a slider with a numeric input. Type an exact
pixel count, island limit or percentage; both controls edit the same value.

**Only islands touching the current mask** keeps whole connected components of
the layer's selection when they overlap or touch the mask produced so far.
The base can be a detection or an earlier additive layer. Detached components
are excluded; accepted components keep their fractional preview strength. The
recipe's four/eight-neighbor connectivity controls diagonal contact. With no
base mask, this option adds nothing. Turn it off on the initial mask-building
layer to establish a base.
This selection option is disabled for **Fill from hint**, which grows directly
from the current mask instead of selecting independent color/edge islands.

For subtraction, **Only islands touching prior suppression** uses a separate
accumulated suppression field for the same class group. Detection pixels do not
seed it. Establish suppression with an unrestricted earlier subtraction layer,
then extend it with touching components. **Suppression group** previews the
group's accumulated subtraction support using the existing suppression color.
Selected-layer previews show the same filtered support used by the mask edit.
These preferences are saved with the ordered layers; existing profiles default
to unrestricted selection. Components and support remain in reusable CUDA
workspace storage and are recalculated from each frame's masks.

Assists run on the live feed. To edit one image, use the
[hold controls](#collect-keep-or-review).

1. In **Assist**, add and name a layer, choose its class and region, then choose
   **Refine detections** or **Build masks in region**. Refinement starts from the
   current detection mask (or box for a box-only model). Building requires a
   class and region; without a qualifying same-class detection in that
   region, an additive layer starts an empty class-labeled mask. A model
   detection must pass class/crop admission and the layer's containment or
   cutoff rule to replace that starting mask. Rejected overlapping proposals
   leave mask-building active. A region alone
   creates no annotation, and suppression alone cannot create one.
   **Use drawn region** selects an existing region from the displayed image,
   including during crop editing or while analysis is pending. Selecting a
   rectangle uses its geometry. Moving or resizing the region also updates
   the assist layers sharing its previous rectangle and capture mapping, during
   preview and on release. Their recipes and picks retain their source coordinates.
   Cancelling the edit restores the previous scopes. Use **Use drawn region**
   again if a layer already has a different saved rectangle. Pixel picks still use a
   retained analyzed image. **Inside**
   or **Outside** limits refinement; building operates inside its region.
   Inversion complements the selected pixels within that scope.
   A region-scoped assist refines only fully contained detections by default.
   Its **Allow cutoff** option admits crossing detections and removes their mask
   pixels outside the selected region, then refits the box. Layers still run in
   order; a later additive layer can add pixels again. A disjoint region does not
   erase an unrelated detection. Tracking retains identity, while clipped objects
   keep their current fitted geometry so temporal smoothing cannot move pixels
   across the boundary.
   Class-region cutoff is applied to the starting detection before layer
   containment, detected-box scopes and mask cleanup. Layers therefore operate
   on the admitted object shown in that class region. The class-region union
   also bounds the final mask, so refinement cannot grow outside it. Original
   inference boxes and confidence remain available in the retained model facts.
2. **Pick color in image** samples clean pixels and immediately updates the
   selected layer's color match. In both Live and Annotate's **Refine** panel,
   drag across the spectrum to move the hue or type **H** (degrees), **S**
   and **V** (0–1). **Ctrl+click** a color to center the match there. This
   turns on matching and keeps the current core and falloff on each side.

   The spectrum runs from red through the color wheel back to red. Tints are
   above the pure hues and shades below. The thin strip at the bottom uses
   the sample's exact saturation and value, so it also shows muted colors.
   The ring marks the sample. With **Match a color** on, matching colors
   stay bright and the rest dim. The ticks mark the hue limits. The light
   line below the strip shows strength even for dark samples. **Select** or
   **Suppress** indicates how the layer uses the match. Inversion reverses
   the preview. Edges, other layers and mask cleanup can change the final mask.

   **Color tolerance** changes the range on both sides of the sample. Open
   **Advanced color matching** for separate lower and upper bounds on each
   channel. The core matches fully and the falloff fades to zero. A hue range
   such as 340° → 20° crosses red at both ends of the strip. Gray and white
   samples ignore hue and use saturation and value alone.

   While following capture, clicks sample a retained current image in the same
   session and crop. Held images sample their exact selected frame. Overlay
   refreshes do not invalidate a pick. **Save assist settings** persists the draft.
3. Choose Canny, Sobel or Scharr and adjust smoothing and thresholds.
   **Close edge gaps (px)** closes small breaks in the edge map before connected
   selection or hint filling. Its default is zero; inspect the result with
   **Black & white edge preview** as you adjust it. Enable
   **Limit selection with wand or paint** for **Wand add** and **Wand subtract**. Edges
   bound traversal; **Include the edge boundary** also includes the adjacent
   barrier pixels. **Paint add/subtract** places soft circular brush dabs, with
   radius and hardness. Enabled color and edge criteria constrain each dab to
   its clicked component. With both criteria off, brush dabs are unrestricted.
4. **Solid coverage** controls how much of a fuzzy match is fully selected.
   **Grow**, **Shrink** and **Fill gaps** adjust the selection; **Feather / bleed**
   softens it spatially. Operations share ordered undo/redo. Recipes retain a
   bounded click history and re-evaluate its coordinates on later frames; this
   is not object tracking.
   **Closed boundaries only** rejects wand components that reach the image edge
   or the active region boundary. Use **Selected pixels** to inspect the clicked
   interior, and **Keep selected** to remove mask pixels outside that selection.
   **Invert selection within the chosen area** selects its complement. A gap in
   an edge can connect the interior to the exterior; adjust edge thresholds or
   image smoothing while viewing the edge map.
   Under **Shape and cleanup**, **Smooth mask contours** applies Gaussian
   smoothing at full pixel resolution. **Contour smoothing (px)** controls its
   radius; **Smoothed mask density (%)** sets how much coverage survives,
   starting at 50%. **Filter islands** keeps the largest components up to
   **Maximum islands to keep**, excluding components below **Minimum island size
   (pixels)**. These start at one island and one pixel. **Fill enclosed holes**
   fills background components that do not touch that scope's boundary.

   **Min width (px)** removes thin offshoots, even when they touch a larger
   island. Start at **2 px** for hairlines or **3 px** for two-pixel spurs.
   A pixel survives if it belongs to a fully matched square of that width
   within the active area. Zero and one leave the mask unchanged. This can
   trim diagonal tips and break narrow bridges. Use **Filter islands** to
   remove detached pieces by area after trimming.

   **Max width (px)** keeps a band of the remaining mask up to the chosen
   thickness. Zero turns the limit off. Use **From outside** for the outer
   perimeter, or **From inside** for the side facing a hole or open recess.
   For example, setting 2 on a five-pixel ring keeps the two pixels nearest
   the chosen edge. The center of an upside-down U counts as inside because
   rays across its opening meet the same island on both sides. Separate
   islands do not form a shared opening. An island with no inner contour
   uses its outer edge in either mode.

   Width is measured in square pixel steps. Interior gaps are found along
   rows and columns within the active region. This can include concave
   notches. Leave **Fill enclosed holes** off to retain a ring's inner edge.
   The limits work independently. For example, **Min 3** and **Max 1**
   remove narrow branches first and then keep a one-pixel outline.
   Cleanup runs after the layer's pixel operation, in the order of hint
   filling, smoothing, minimum width, island removal, hole filling and
   maximum width.
   Pixels outside the scope stay unchanged. These edits affect the saved
   mask using the existing mask format. The same controls clean Annotation
   selections.

**Smart fill → Fill from current mask** uses the mask entering that layer as
its hint. It works with a model mask or a mask built by an earlier color or paint
layer. An empty hint stays empty. **Color tolerance (%)** allows per-channel RGB
distance from the hint's sampled color; sampling discards the darkest and brightest
10% of values in each channel. The reference stays fixed during growth, avoiding
gradual color drift. **Maximum growth (px)** bounds the search around the hint.
By default, black areas in the edge map are fillable and white edges act as
barriers. **Fill white areas instead** reverses those roles for smart fill and
wand/paint connectivity without inverting the displayed edge map. The chosen
region and detection-box scope still apply. **Keep the shape best supported by
the hint**, on by default, retains
the connected component with the most original hint pixels. Turn it off to retain
all matching components touched by the hint. **Closed boundaries only** rejects
components reaching the processing area or active scope boundary;
**Include the edge boundary** restores adjacent matching boundary pixels.
Subsequent cleanup stays inside this fill's permitted support. These edits change
mask pixels and fitted boxes, preserving model confidence. Annotation applies the
same fill to its current color/wand selection.
   **Inside detected boxes** limits the layer to original model boxes meeting
   their class thresholds; no qualifying boxes means empty support. Class and
   authored region restrictions still apply.
   **Add pixels**, **Suppress pixels**, **Keep selected**, and **Replace mask**
   combine the selected pixels with that mask from the top layer downward.
   **Preview only** leaves masks unchanged. With color,
   edge and wand selection off, morphology operates on the detection mask itself.
   Refinement covers the detection box, with room for grow/close bounded by its
   inference crop. An additive or replacement region may extend that support
   through its explicit region within the crop. The resulting tight box and mask feed crop merging and
   smoothing. Empty refined masks disappear from the workspace. Changing the
   editing policy clears the coordinate average while retaining track identity;
   a held-frame edit uses its newly fitted geometry without stretching it back
   into the earlier smoothed box.
5. **Workspace overlay** offers all layers, the selected layer, selected pixels,
   and **Edge outlines**. The **Edges** button on each layer directly previews
   that layer's configured edge detector. Orange selects, blue suppresses, and white shows
   selection/edges. Selection opacity shows fractional coverage. Threshold,
   effect and recipe edits update decisions without another forward pass.
   Color and edge selection previews apply mask cleanup consistently whether
   a model detection is present or absent. Mask edits apply cleanup to the
   actual edited mask. Inverted selection previews clean the resulting
   selection after inversion. A cleanup-only layer previews its resulting
   mask when model or region-authored mask pixels are available.
   **Save assist settings** persists the draft; **Discard changes** restores
   the saved recipe.
   Each layer has **Hide / Show** and **Delete**. Hiding affects only its workspace
   overlay; disabling the layer stops its selection and mask
   refinement. Preview and selection failures appear in **Status**, without
   inserting rows into the control cards.
   **All layers** includes class-targeted selections even when their classes
   have no current detection. Edge previews follow the selected algorithm and
   thresholds on each captured frame; selecting an edge preview reveals its layer.
   The **Black & white edge preview** checkbox shows the selected layer's white
   barriers on an opaque black background, independent of overlay opacity.
   Clear the checkbox or choose
   **Off** to return to the image. It visualizes the detector before wand,
   inversion, morphology and mask cleanup; neon masks show the resulting mask.

Live refinement changes displayed and saved mask geometry. **Keep** and
**Refine** include refined and region-authored masks, with their
fitted boxes, on clean resized image pixels. Authored masks have class labels
without a fabricated confidence value. Their layer identity is saved in provenance.
Each new frame starts from its own model results and evaluates the current
region recipes in layer order. Region admission precedes stitching and class
caps. Only the final decisions paired to that exact frame can enter drawing;
masks are not propagated as if their pixels tracked an object. The compositor
reuses fixed clean-image and alpha-overlay buffers sized for the capture's crop
union. It clears the overlay once per submitted result and publishes the pair
after drawing completes. The shared workspace finalizer blends those planes on
the GPU. An unchanged frame and display revision does not submit another draw;
explicit policy, display or manual-overlay edits can redraw a retained frame.

The tolerance, solid-coverage, grow and feather controls follow the interaction concepts in
[Krita's contiguous selection tool](https://docs.krita.org/en/reference_manual/tools/contiguous_select.html).

Layer operations never change model confidence. Thresholds filter the original
model score; color selection is pixel evidence for editing a mask, not a new
probability that an object exists. A failed refinement preserves the original
candidate for inspection and reports the failure in Status. The workspace keeps
its last completed image instead of displaying original or partly edited masks.
A preview-only failure can omit that overlay while still displaying completed
mask edits. Held edits evaluate the same
source pixels again without another model forward pass.
[Assist controls](../src/frontend/iced/src/view/live/assist.rs) · [Shared selection controls](../src/frontend/iced/src/view/shared/image_assist.rs) · [GPU image assistance](gpu-execution.md#image-assistance)

## Collect, keep or review

**Hold frame** requests the native analysis on screen at the click. If a newer
result has arrived, Live can redraw that exact analysis while it remains
available. An expired selection reports an error. **Hold next** waits for the
next eligible analysis, including one with zero detections. Wait for the held
image to appear before choosing **Keep** or **Refine**. Capture continues.
**Resume** returns to following capture.

For an ordinary document with visible detections and authored masks,
use [Hold and annotate or Annotate](gui-interaction.md#hold-and-annotate).
The training actions below use the held training decisions, which can
retain proposals excluded from ordinary display.

| Action | What gets saved |
| --- | --- |
| **Save FPs** / **Start collection** | Selected background crops each save an unlabeled crop when a detection qualifies. Without crop choices, a background rectangle triggers one full sample with its other qualifying objects retained. |
| **Keep** | Save the held frame with the decisions paired to the drawn selection. Automatic collection can be idle. Repeating Keep on an already admitted completion shows its existing receipt. |
| **Refine** | Open an independent editable document from the held training selection. Use the normal object, mask, keypoint and history controls to correct it. **Save reviewed training sample** publishes the chosen document revision in a fresh segment. |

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
