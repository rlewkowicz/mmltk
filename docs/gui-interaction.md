# GUI interaction and presentation

[Wiki index](README.md) · [Source guide](architecture.md) · [GPU execution](gpu-execution.md) · [Diagnostics](logging.md)

[CONTRACT.md](../CONTRACT.md) defines ownership. This page describes current
input, native-state, image and Iced behavior. Event-driven execution provides
no hard frame-rate or input-to-display latency guarantee.

## Workflow layout and navigation

Header order: **Train, Validate, Predict, Export, Live, Annotate, Explore**.
[Navigation](../src/frontend/iced/src/view/navigation.rs) owns visual order and
ordinary workflow traversal (excluding Explore). **Status** centers after Explore;
the connection label precedes bordered **Settings** at the right. These remain
outside the tab scroller. Narrow tabs retain button height; at minimum widths
connection text yields to Status/Settings. The Status popup follows measured
trigger bounds.

Destination pages select foreground sources. Validate→Explore restores Explore
even when Validation later updates. Upscale requests survive only for their
owning destination viewer. Dataset readiness does not imply drawable readiness.

The desktop canvas uses the available width with a minimum of 1020 logical
pixels. Below that width the page scrolls horizontally and the header remains
in the viewport. The standard columns allocate 19% to setup, 62% to the
workspace and 19% to the inspector. Train, Validate, Predict and Export share
a vertical page scroller. Live and Annotate fill the available editor height.
Their setup and inspector panes scroll independently, with Start/Stop or Save
pinned below setup. Fit shows the complete source at its own proportions.
Explore keeps two 12 px gaps. Up to 1500 logical pixels
its sidebars are 280 and 300 px wide. Above 1500 all three panes grow in the
same proportions as at 1500. The gallery and both sidebars scroll independently.
[Page canvas](../src/frontend/iced/src/view/mod.rs) · [Workflow columns](../src/frontend/iced/src/view/workflow/mod.rs) · [Explore panes](../src/frontend/iced/src/view/explore.rs)

On Annotate, choose the source, output, **Drawing tools** and object in setup.
**Save Annotations** stays at the foot of that pane. Undo, Redo, Hold, Fit and
Cancel gesture sit above the canvas. The toolbar reserves its brush-radius slot
when switching tools. Below the canvas, a still image shows its frame and size.
A navigable source also exposes its timeline controls. The right-hand **Object**
card shows class, document status and the edits applicable to the selection.
Held-sample review and assistance use that inspector. The object and class
lists each scroll within 196 logical pixels. [Annotation composition](../src/frontend/iced/src/view/annotation.rs)

Tab and Shift+Tab move through eligible controls and reveal the focused
control through its enclosing scroll panes. This works from numeric fields
and in nested class lists. Buttons and choices support keyboard activation.
Opening Settings, its reset confirmation, the file picker or Status gives
that foreground surface input and leaves the covered controls mounted. Status
stays in the modal Tab cycle. Closing restores eligible focus. In short
windows the Settings preferences scroll while Reset, save status and Close
stay in the footer.
[Foreground input](../src/frontend/iced/src/view/modal.rs) · [Focus reveal](../src/frontend/iced/src/view/shared/scroll.rs) · [Settings](../src/frontend/iced/src/view/settings.rs)

### File and folder selection

**Browse** opens the Iced file picker at its native launch root. The packaged
GUI shows the mounted host filesystem using familiar absolute paths. Use
**Location** and **Go**, a folder row, **Back**, **Up**, or the breadcrumbs
to navigate. Folders appear first, with names sorted within each group.
**Previous** and **Next** page through long directories. **Show hidden** includes
dotfiles. File pickers can show the target's filter or **All files**.

Select a file row or type a filename, then choose **Open** or **Save**. An
empty **Folder or path** selects the current directory with **Select folder**.
**New folder** reveals a name field. **Create** makes and opens that child
directory. Saving to an existing file asks for **Replace**. With a list row
focused, Up/Down moves and reveals the selection within the page and Enter
opens the folder or selects the file.
Escape or **Cancel** withdraws the picker. A browsing error appears in the
dialog so the location or name can be corrected. New edits made while a request
is in flight survive its reply. [Picker component](../src/frontend/iced/src/view/file_dialog.rs) · [Native selection and settlement](application-wire.md#file-dialog-observations)

## Training, validation, and prediction

Train, Validate, Predict and Export place **Output** above **GPU** on the right,
with setup and the primary action on the left. The model card they share with
Live shows the preset name or custom filename, its task when known and its
preparation state. A filename that exceeds the available width ends in an
ellipsis. With tooltips enabled, hover to read the full name. To copy it, click
the title and press Ctrl+A followed by Ctrl+C.

**Choose preset** opens a bounded, scrollable catalog grouped by Detection,
Segmentation and Keypoints. Choose a preset, press Escape inside the chooser,
or click **Hide presets** to close it. **Weights…** opens the file picker
directly, labeled **Artifact…** on Live. The chooser state
belongs to each workflow and survives ordinary settings updates. [Model card](../src/frontend/iced/src/view/workflow/model_card.rs) · [Workflow inputs, artifacts and continuation](rfdetr-workflows.md)

| Page | Controls/workspace |
| --- | --- |
| Train | Aspect-selected dashboard and separate live progress; Dataset inference/manual split fields with independent optional test; From scratch and Transfer/Resume; saved Output history; Advanced EMA, augmentation/perceptual, lanes/recipes |
| Validate | Dataset override or inherited validation split, with metrics and retained previews in a fixed-aspect workspace |
| Predict | Compiled/image/video sources; image-only RGB resize; threshold/aspect; video Pause/Resume/Stop; batch one, no batch field; source-specific saving disclosures retain choices |
| Export | Independent ONNX/TensorRT outputs, Deployment settings, weights or floating ONNX input, and an ONNX packaging inspector |

Validate, Predict and Export place deployment controls after their primary action
in setup. Their right inspectors include validation display settings, image
resampling for Predict's image-file source, and Export's opset and simplification
controls respectively.
Train retains its larger settings surface below the dashboard: bounded numeric
fields use responsive grids, encoder/augmentation switches share rows, and
augmentation groups share two columns where their labels fit.

Train/Validate/Predict hide H2D/NUMA controls while retaining native/generated
settings; Explore keeps loading controls. An explicit primary action retains
one request through settings settlement, model preparation and Start. Changing
inputs/leaving cancels unstarted work; repeated clicks cannot duplicate starts.
Unknown totals stay indeterminate. Video controls share pending-system admission,
including events before replies. Progress stays in setup except Train's live card;
card-to-action gaps remain empty. Preparation reports GPU connection, compiled
opening, sampling, initialization and optimizer setup before measurements exist.
Validate/Predict retain saving options captured at Start through preparation;
later viewer edits do not change them. Prediction inspection replies use the
same revision-aware reduction as events and cannot overwrite newer source facts.

### Training and validation progress

Train's live card follows the current local operation while the charts can show
another source or a saved run. **Training** shows the current epoch. Scheduled
validation shows **Validating** with the epoch and weight source. **Evaluating
selection candidate** and **Testing selected output** identify post-epoch work
and show the source being evaluated.

Training and evaluation use the same bar. A known positive image total shows
completed images, total and percentage. The card shows elapsed time and uses
the measured images per second to estimate time remaining. An unknown total
leaves the count visible without a bar. During warmup the rate has no measured
value. Classification, box and total losses appear only with a measured training
observation. Stopping clears the pass quantities, and the live card disappears
when the operation settles. Model preparation stays in the weights card.
Older validation records without an identified pass show the phase alone.
[Progress component](../src/frontend/iced/src/view/train/progress.rs)
· [Native pass records](rfdetr-workflows.md#live-training-progress)

### Scratch and continuation controls

Train's **From scratch** checkbox defaults off. When checked, its description is
**Pretrained base encoder; new RF-DETR detector weights.** Canonical presets stay
available; Weights… remains available to select saved artifacts.
Transfer/Resume remain visible but disabled until a saved artifact is selected.
The checkbox itself disables while settings or the primary action are busy.

Toggling either way submits one settings edit: select canonical weights, preserve
the preset, and clear detector, launch-only encoder, Resume and class-layout
paths. It does not start work. The complete generated
[selection identity](application-wire.md#canonical-declarations-and-generator-ownership)
includes scratch mode, so changing it invalidates stale preparation, continuation
inspection and queued starts. Other workflows retain their existing selection.

Prepared encoder and admitted checkpoint details can show optional source
provenance. Selecting an existing Output directory chooses its saved session for
Resume. Weights… turns scratch off on selection and offers continuation
from the containing run when available; the ordinary inspection/Resume flow
restores scratch-origin sessions without their original encoder file.
Native [initialization](rfdetr-workflows.md#training-initialization) and
[continuation](model-merging.md#encoder-provenance) own semantics; Iced owns labels,
checkbox/radio presentation, availability and interaction state.

### Lane and recipe controls

Train offers **Shared gradients**, **Independent models**, **Periodic averaging**.
[Native batch policy](rfdetr-training.md#logical-lanes-and-global-batch) owns
logical membership/effective batch/capacity. Training and validation lanes are
independent. Advanced groups batches/lanes, validation, recipes/schedules,
precision/encoder, sampling/augmentation, supervision and merging/soup. Dividers
have ten-pixel gaps here. The Advanced title/subtitle are 18/12 px; H2 is 16 px
with 8 px before settings; Recipe scope/optimizer H3 is 14 px with 8 px before
and 6 px after.

**Global batch (all GPUs)** edits microbatch images. Native facts supply
**Batch / GPU / microbatch** (range for uneven ranks), **Effective batch / model
update**, **Images / session round**. Calculated values use numeric-field size/
alignment without outline/callback. Revision-matched calculations remain during
preparation until admitted facts arrive; stale drafts/membership show **Updating**.
Validation distinguishes configured/admitted capacity. Rust does not duplicate
formulas. Independent/periodic modes display their experimental limitation.

Open **Model recipe and optimizer** to choose the global recipe or a stable
model ID. New models copy settled globals. Existing models retain overrides
through mode changes. Model scope adds seed and soup coefficient. Selecting
a preset or custom weights populates Train controls from the catalog.
[Training defaults](rfdetr-training.md#recipes-and-schedules)
AdamW/Muon/SGD use generated defaults; switching optimizer
preserves explicit overrides. **Use optimizer defaults** clears only that scope,
preserving optimizer. Native policy determines Step/Cosine/Ultralytics linear
availability; [recipe reference](rfdetr-training.md#recipes-and-schedules) owns
values/clocks. Task loss summaries show native coefficients, including joint
L1/findability/visibility/NLL and dataset-owned joint meaning. Unsupported
Match-Free/DN choices follow native task/decoder capabilities.

Class balancing offers Off/Stratified/Rare repeats + Stratified, revealing rare
limits when needed. Periodic cadence is Each epoch/Every N rounds. Final soup is
Mode default/Off/Uniform/Explicit/Validation-greedy. [Merging](model-merging.md)
owns resolution. Encoder-unfreeze and augmentation-disable final-epoch counts
are independent, zero-disabled edits, never implicit starts. Inference lanes are
separate for Validate/Predict/training validation; native admission may reduce
physical capacity, and single-image prediction admits one.

### Augmentation controls

Train's Advanced **Data sampling and augmentation** section exposes Geometry,
Resize, Color, Noise, Blur and Occlusion, each with Probability, Minimum strength
and Maximum strength. Copy-paste has a separate Probability field. Values use
the native unit interval; probability 0 disables an effect and 1 always applies
it. Strength edits keep the minimum at or below the maximum.

Turning **GPU augmentation** off bypasses the effects and keeps their values
editable. Perceptual downscaling and the final-epoch disable count have their
own settings. Edits lock during admitted training. [Advanced controls](../src/frontend/iced/src/view/train/advanced/augmentation.rs) · [Augmentation defaults and semantics](rfdetr-training.md#augmentation-preparation-and-transfer)

### Precision selection

Train, Validate, and Predict show **FP32**, **AMP FP16**, and **AMP BF16** radios
in the GPU card. AMP keeps operations requiring full precision in FP32 while
using the selected lower-precision format for eligible operations. AMP FP16 is
the default; selecting it never chooses BF16 implicitly. Training validation
uses the training choice. Controls disable during active/pending starts and
settings settlement. Native admission rejects unsupported device precision.
For ONNX/TensorRT inputs the radios disable with an explanation that the artifact
owns execution precision; the native-weight choice remains saved.

The **Deployment** card controls the exported graph. Export always shows the
precision choices. In Train, enable **Deploy selected model after training**.
In Validate, Predict or Live, enable **Prepare deployment artifact** to request
a build. Validate and Predict offer ONNX and TensorRT execution targets in
the card. Live uses the engine in its **Pretrained model** card. Choosing
Native in Live clears the optional deployment request.

Choose **FP32**, **FP16** or **Mixed INT8/FP16**. Floating graphs show a fixed
batch or profile optimum and a maximum dynamic batch. Mixed shows fixed batch
and calibration controls. **Browse** opens the picker for the selected source.
The image limit appears for directory and compiled inputs. Train initially
selects **Selected training split** for mixed deployment and also accepts an
explicit source. [Graph and calibration choices](rfdetr-workflows.md#deployment-precision) · [Shared controls](../src/frontend/iced/src/view/shared/deployment.rs)

Validate results, Predict and Live show the admitted artifact's precision,
recipe and calibration row count when available. An artifact with missing
provenance displays **provenance unavailable**. Train's Output card shows the
live or saved deployment outcome, published paths and any failure detail.
[Training outcomes](rfdetr-training.md#deploying-the-selected-model)

### GPU selection

The **GPU** card lists each CUDA ordinal, name and total memory in GiB. Validate,
Export, Predict, and Live select one GPU. On Train, checking a GPU appends it to
**Rank order**. Removing a GPU preserves the order and NUMA settings of the
remaining ranks. At least one training GPU must remain selected.

Device edits preserve other pending settings and lock while the primary action
or settings are busy. A missing saved device stays selected and marked
**unavailable**. An empty inventory shows **No CUDA GPUs available**. Native
preparation and execution use the settled selection. [GPU card](../src/frontend/iced/src/view/workflow/gpu.rs) · [Workflow device selection](gpu-execution.md#workflow-device-selection)

### Dataset compilation controls

The Dataset card shows the compiled directory or Train split, target size,
compilation progress and Compile/Cancel. Open **Compilation settings** below
the primary training action to edit inputs, splits and resize settings.
Dataset offers Stretch/Letterbox geometry. **Resize method** selects
AVIR, Perceptual downscaling, PyTorch bilinear, or PyTorch bilinear + antialias.
The group edits method/perceptual settings together; [data reference](datasets.md#rgb-resampling-methods)
owns native semantics/defaults. Predict Image file offers AVIR/two PyTorch methods,
retaining choice across source switches. Rust owns labels, native declarations
own values.

**Compile Benchmark Dataset Override** chooses Directory or built-in recipes,
disabling source text/Browse while on. **Coco custom** is default; **Coconut**
reveals validation (Coconut validation default, Stock validation, Coconut stock)
and default-off dropped-mask recovery. [Benchmark reference](benchmark-datasets.md)
owns membership/recovery; changed recovery requires recompilation. Coconut's
group is indented 16 px; descriptions/recovery use 12 px and radio-label alignment.
Hidden choices persist: Coco custom ignores Coconut options, Directory ignores
benchmark options. Edits never start compilation.

Compile requires settled settings/native admission and captures them for the
operation. While active, recipe/validation/recovery choices disable, other controls
retain their rules. The action becomes **Cancel compilation**. Progress shows
current work, Acquisition/Labels/masks/Pixels and source details with native
[units](benchmark-datasets.md#reading-compilation-progress). [Coalesced revisioned
snapshots](application-wire.md#dataset-operation-snapshots) preserve Stop/terminal/
reconnect ordering. Remaining work replaces Indexing captions; track state is
independent. After the tracks finish, Finalizing, Syncing and Publishing report
the remaining work before Compile completes. Rejected images/annotations
remain distinct from successful pixels and healthy-subset admission.

Progress reserves its greatest measured height per generation/width; width changes
remeasure, new generations reset. Native cancellation shows **Cancelling…**, hides
tracks/details and disables repeat Stop while retaining reserved space. Only the
native terminal settles it: Completed/Cancelled show supplied detail/path;
failure/refusal posts Status and collapses terminal body. Reservation releases
through the shared transition. Late progress cannot revive work or undo cancellation.

## System Info

Open **System Info** beside **Settings** to inspect GPU UUIDs, kernel,
driver, package, fixed source capacity, active transfers and Live facts.
**Check** refreshes host and storage facts. A saved comparison preference,
a launch override and the current reader route can differ. Starting batch
distribution and admitted training placement are shown separately.

Choose a workflow's loading route or Live camera, desktop and channel order
while that workflow is editable. Setup progress has its own operation
identity. Closing and reopening the panel or reconnecting refreshes
status. Only an explicit action requests installation, verification or
restoration. For requirements, cancellation and recovery, see
[DMA setup](gpu-dma.md#install-and-use).

## Live capture and analysis

Live defaults to **Screen**, **Source** frame rate and **Enable model**
off. Choose the GPU in the left setup pane before starting either source.
It defaults to CUDA 0 and handles capture even with the model disabled. Stop Live
to change the GPU, camera or input source. [GPU selection](#gpu-selection)

For a camera, choose **Video**. Live scans in the background and lists
V4L2 cameras by device path and, when available, driver-reported name. Choose
a camera that supports single-plane NV12 or BGR3 streaming. Live saves its path, which
defaults to `/dev/video0`. A missing path stays visible. An incompatible or
inaccessible camera shows the reason. Use **Refresh devices** after connecting
a camera or changing permissions. **Start Live** becomes available when the scan
finishes and the saved GPU and camera are available. Camera capture negotiates
the native capture configuration independently of the application window size
and opens the crop editor before processing.
The default camera size is 1920 × 1080. BGR3 is preferred, with NV12 fallback, and **Source**
requests the fastest advertised rate for the negotiated size and format. An
explicit FPS requests that rate; the displayed negotiated rate is what the
driver accepted. Available modes depend on the USB connection and camera.
[Video device controls](../src/frontend/iced/src/view/live/video_devices.rs)

For **Screen**, click **Start Live** and choose one monitor in the desktop
prompt. The preview shows the whole monitor with its cursor hidden.

Both sources open the same crop editor. The crop strip sits directly below the
full-source preview and scrolls horizontally when its controls exceed the width.

1. An empty saved layout uses the full source. Explicit rectangles keep
   their order and signed offsets. Each must fit the source and receiver
   with no overlapping interiors. A refusal preserves the draft for repair.
2. Choose a numbered crop in the dropdown. Drag its interior, edge or corner,
   or enter whole pixels in **W**, **H**, **X** and **Y**. X and Y are offsets
   from the source center. **Center selected crop** preserves its size.
   **Reset to saved layout** restores the layout admitted for this session.
3. Use **Add crop** or **Remove selected crop** to change the number of regions.
   Removing the last one selects full source. Geometry fields and handles
   disappear. Apply that choice when it fits, add a crop or choose
   **Discard draft** to resume the committed layout.
4. **Apply and save** commits the complete valid layout and resumes processing.
   **Edit crops** pauses analysis and shows the full source again.
   **Undo previous crop layout** restores the last changed layout once. A source
   geometry change clears that history. **Stop Live** also withdraws a pending chooser.

The picker measures source pixels (after orientation for screen capture). Window size, display scale and
letterboxing affect where the rectangle is drawn. The handles become active
when the preview on screen matches the current source geometry. A geometry
change clamps the committed region and starts a fresh draft. Leaving the
picker for another page discards the draft. A new capture session starts
with its saved layout. Iced draws borders and handles over
the preview, keeping captured pixels and model input clean.
[Live page](../src/frontend/iced/src/view/live.rs) · [Crop editor](../src/frontend/iced/src/view/live/crop_editor.rs)

**Frame rate** follows the source by default. A source that advertises a rate
adds **Full** and **Half** buttons. Enter a positive integer, decimal or fraction
such as `30000/1001` and choose **Apply custom frame rate**. You can change the cap during
capture. The card shows the negotiated rate when the source reports one.
Rate labels use up to two decimal places; capture keeps the exact fraction.
With no advertised source rate, **Source** and the custom cap
remain available.

In **Pretrained model**, open **Choose preset** or **Artifact…**, then select
**Native**, **ONNX** or **TensorRT** (the default) and turn on **Enable model**.
ONNX and TensorRT show **Precision** below the engine selector; weights default
to **FP16**. Changing precision prepares or reuses the corresponding cached
model automatically. **Mixed INT8/FP16** requires calibration data. Selecting
a custom ONNX model starts at **As supplied**, with explicit precision conversion
available. A selected TensorRT engine uses **As supplied** because its precision
is fixed at compilation. Native execution has no export-precision controls.
Live has its own saved model, engine, confidence and overlay settings. It acquires
the weights and prepares compatible artifacts automatically on the Live device.
You can switch models or engines during capture. Raw capture stays visible
during preparation. Model errors appear in **Status** while raw capture continues.
While the model is preparing, **Stop Live** turns amber and the model card shows
**Preparing model…** with the current activity in a reserved status area. Stop
remains available; the button returns to red when preparation finishes.
If a newer frame is waiting when a newly installed engine finishes its first
successful inference, raw capture stays visible and the engine takes the newer
input. A stationary scene can show that first result as soon as it completes.
An analyzed preview always pairs detections with the exact crop used for inference.
Capture continues at its own cadence and keeps only the newest waiting input
while the engine is busy. Switching the model off restores raw capture.
Re-enabling the same ready engine or moving/resizing crops reuses the engines.
Each crop has a nonblocking CUDA stream and persistent model input. All crops
submit before completion is observed. The workspace shows their bounding union.
Areas outside every applied crop appear black. The raised center crop leaves a
bar below it, while the lower side crops leave bars above them; overlapping areas
remain visible. These bars follow zoom and retained frames and affect only the
Live display, leaving inference inputs and saved images clean.
Boxes, masks and joints keep their crop offsets. Overlapping observations merge
before tracking as described below. Suppressed duplicates are excluded from
saved labels; displayed merging and smoothing preserve the selected
representative's training geometry, including explicit assist edits.
The current analysis interface admits up to 16 regions within receiver capacity.
[Supported model inputs](rfdetr-workflows.md#shared-weights-selection)

**Minimum model confidence** sets the inherited class threshold. **Labels**, **Masks**,
**Boxes** and **Skeletons** remain visible below the workspace and independently
control overlays during capture. Keypoint models also expose **Joint
uncertainty**. Overlay changes preserve the original candidates and clean
pixels. Hold and image actions sit below the display controls. The right
inspector opens with **Classes**, **Regions**, **Assist** and **Samples**. Select a class,
region or assist layer to open its properties beneath the selected row of
summaries. **Samples** groups the destination, saved geometry, collection
actions and receipts. Changing inspector tabs preserves the canvas bounds.
[Sample editing and publication](live-samples.md)

Ctrl-wheel zoom in Live stays centered on the pointer and persists, together with
right-drag pan, across incoming frames, overlay edits and Hold/Resume. Zoom ranges
from the centered full-frame fit to 16×; pan stays within the enlarged image.
A different capture session or sampled region resets the view. The crop editor
always fits the full source. Ordinary wheel input remains available to its
enclosing scroller. Fit, zoom and pan operate on the displayed image.
[Collect and review Live samples](live-samples.md)

The **Tracking** card independently enables **Multi-object tracking** and
**Smooth boxes and masks**. Tracking adds stable IDs to workspace labels. **Smoothing
frames** defaults to five recent observations; **Keep lost tracks (frames)**
defaults to 30 source frames. No forward extrapolation is displayed. Kalman
prediction and two confidence association passes follow the
[ByteTrack approach](https://github.com/FoundationVision/ByteTrack); the shared
native linear-assignment solver associates compact metadata already read for
Live policies. Association uses class and geometric overlap within each confidence
pass, so a small movement near the confidence threshold does not independently
reset smoothing. All crops join before tracking. Class-aware connected merging
combines overlapping observations, with intersection-over-smaller-area matching
for fragments touching an internal crop edge, following
[sliced-inference non-maximum merging](https://github.com/obss/sahi/blob/main/sahi/postprocess/combine.py).
When every crop sees only part of an object, matching compares the shared pixels
at facing crop boundaries. Connected fragments join through intermediate crops
into one box, combined mask and label, even if the outer crops do not overlap.
Final consolidation compares these stitched groups using IoU above 0.5 or
intersection-over-smaller-area above 0.8. The latter absorbs smaller detections
nearly contained by a main detection, even when their IoU is low. Each connected
group retains the strongest model confidence, union box and every contributing
mask, including multiple pieces from the same crop. Matching uses fixed group
bounds so growing unions do not create additional overlap connections during
this pass. Distinct classes and incompatible spatial policies remain separate.
This stitching also runs with tracking and smoothing turned off.

Images, masks and model inputs stay on the GPU. Current mask pieces are combined
at constant opacity and mapped to the same smoothed geometry as their shared
box. This stabilizes mask position and size; it does not average mask contours
across frames. Reusable pinned descriptors and bounded GPU drawing regions avoid
image readback and extra image history. No future frame is awaited; increasing
the history trades responsiveness for stability. Saved training geometry stays
at its original detected positions. New sources, crop mappings and model
generations reset temporal association. Repainting a held image does not add
another observation. Track storage retains up to twice the highest observed
candidate count, replacing the oldest unmatched identity if that capacity is
needed for new objects.

Selecting a region tool changes the local editing mode. A rectangle press
uses the last drawn native image's admitted geometry and checks it against the
current capture. Controls and active drags retain this mapping across incoming
frames and graphics-buffer reuse, without retaining pixel storage. A different
source, crop or derived image ends the stroke. A clean-color pick
or selection operation acquires the exact drawn source on either a following or
held image. Expired sources are refused without sampling a newer frame.
Live confidence and continuous assist edits update their local draft immediately
and use a 100 ms trailing debounce for native submission. Adjacent unsent values
for the same slider coalesce. Release/Apply flushes the final value; stale timers
and earlier replies cannot bypass a newer timer. A value whose timer expires
during an in-flight request sends after that request settles. Stop remains
admissible while a policy, preview or pixel-pick request is pending, and each
request retains its independent reply correlation.

The Assist panel groups workspace preview, ordered layers, class/region scope,
mask operation, color, edge and wand/paint controls. Detailed HSV controls use
an expandable section. Each layer's Edit button opens its settings immediately,
including while a pixel pick is pending. Close editor hides the settings without
changing the layer or its overlay. Loading a profile clears the previous editor
selection; select a restored layer to edit it. Saving or a failed load preserves
the editor. Add layer also updates the editor immediately during a pending pick;
native mutations wait for that pick to settle or cancel. Region buttons use
retained geometry through graphics-buffer handoffs. Failed edit delivery retains
the draft and presents Retry/Cancel before further editing. A disconnected draft
requires Cancel to restore the installed policy.
Selected-layer previews follow the layer's current class and scope; disabled or
empty layers have no overlay. Deleting the previewed layer clears its preview.
Preview requests are view state; mask edits use the same
GPU decision worker on each completed inference frame. Confidence filters
original model scores. **Build masks in region** requires a class and region;
it starts from empty support when that region has no qualifying model object.
The [Live sample guide](live-samples.md#live-assists-and-selections) defines layer
ordering, pixel operations and saved-mask behavior.
[Live input admission](../src/frontend/iced/src/view_model/presentation.rs)

**Upscale** takes the selected Live input. **Open in Annotation** imports
the drawn raw or upscaled image with its crop-local objects and named joints.
Opening the result materializes editable masks in Annotation and includes
objects hidden by the display settings. After Stop, both actions can use the
last processed crop. An accepted Upscale result stays selected while the
matching Live frame and document are retained, including between browser draws.
The image action buttons follow retained image availability; temporary GPU read
handoffs do not disable them. Dispatch still validates the exact readable image.
[Product selection](../src/frontend/iced/src/view_model/presentation.rs)
· [Native capture ownership](architecture.md#live-capture)

The Live capture card reports the selected camera's observed USB device path
and negotiated link speed. Device refresh and capture admission read these
facts; no per-frame USB probing runs. During capture it also shows the accepted
V4L2 pixel format, dimensions, negotiated frame rate and measured usable-frame
delivery rate. Missing USB facts are shown as unavailable. Delivery cadence
counts frames received from the card, which can include repeated HDMI images;
it does not establish the rate of distinct HDMI source frames.
For read-only link inspection and optional launch settings, see
[supervised camera capture](commands.md#supervised-camera-capture).

### Reading Live TTD

The **TTD** card sits above the tools in the right inspector. **2s update** and
**Compact** both default on. Clear **2s update** to see the latest completed
measurements. Both choices survive a page reload in the same browser profile.
If local storage is unavailable, the current component keeps them in memory.

| Compact row | What it measures |
| --- | --- |
| Time between frames | Interval between usable source arrivals, including skipped images |
| Time before detect | Source arrival to the first crop's detector start, after preprocessing |
| Time to detect | First crop's detector start to last crop's detector completion |
| Time to post process | Last detector completion to the matching native product commit |
| Time to screen | Native product commit to its confirmed Wayland presentation |
| Frame budget post detect | Mean source interval minus arrival-to-detector-completion time |
| Frame budget post processing | Mean source interval minus arrival-to-product-commit time |
| Frame budget post display | Mean source interval minus arrival-to-presentation time |
| Display frames behind | Number of newer usable arrivals since the source currently on screen |

A negative budget shows the overrun. **≈** marks a confirmed presentation whose
time on the capture clock is estimated. **—** marks an unavailable value.
The backlog is always current, including while a frame is held. Hiding Live or
replacing the browser clears it until another matched presentation. Lost feedback
can leave a two-second screen average unavailable even after the backlog recovers.
The card identifies held and stopped captures. Clear **Compact** for source and
upload ages, capture and completion rates, negotiated frame period and drop
counts. [Timing and clock definitions](gpu-execution.md#live-timing)

## Session Status

[Status](../src/frontend/iced/src/view/status.rs) is the single operational
warning/error surface. Empty history shows green **Ok**. Notices add a warning
triangle/white outline and pink two-second border pulse. Only visible active
motion redraws; reduced motion is static, hidden windows quiet. Arrival neither
opens the panel nor steals focus. Healthy hover-close restores borderless
appearance after pointer leave; keyboard use restores focus outline without
changing focus target.

With notices present, hovering over or clicking Status opens the panel. It
stays open as the pointer crosses the gap to the panel and closes when the
pointer leaves both. A panel opened with the keyboard or by touch stays open
after pointer exit, and activating Status again closes it.
Closing it with **Close** or Escape suppresses hover reopening until the
pointer leaves and reenters or the user activates Status again.

The panel uses the trigger's measured position and fits its rows. Width is at
most 60% of the viewport and 720 logical pixels. Rows scroll within the
available height, up to 600 px, with 12 px outer margins.
Each row shows its source, severity, title and wrapping, selectable detail.
Accessible row controls expose the same source, severity, title and detail.
**Copy details** writes the title, two newlines and the complete detail. The
button reports **Copying…**, then **Copied** or **Copy failed**. A failed copy
can be retried on the same row. **Dismiss** removes that notice.
Right-clicking detail text opens **Copy** and **Select All**.
The menu copies the selection, or the complete detail when nothing is selected;
the text remains read-only. Escape dismisses the menu first; clicking outside
the menu also dismisses it.

Status remains available over file dialogs while navigation is disabled.
It captures pointer/scroll/keyboard so underlying pages/modals/viewers/shortcuts
cannot act. Focus traverses eligible panel controls; restoration checks ownership,
including delayed annotation replies. A clipboard completion updates only its
own notice, content version and copy attempt. Packaged Firefox gives the
application page clipboard read/write access using the exact origin supplied
by the browser host at launch. [Clipboard policy and acceptance](validation.md#packaged-clipboard-access)

[NoticeStore](../src/frontend/iced/src/view_model/notices.rs) retains 128 ordinary
notices plus overflow in memory. Typed sources include native/transport/dialog/
checkpoint/provider/annotation/history/clipboard failures. Identity deduplicates
snapshot/event/reply occurrences, updating existing rows. Bounded acknowledgment
frontiers survive dismissal/eviction and prevent replay. Reconnect retains notices,
rebasing only changed owners; Bootstrap seeds old terminals without replaying
failures, while active work may later fail. Nothing persists.

Systems still own recovery/retry/Stop/results/resources; progress/paths/recovery
controls stay local. Static help remains local; diagnostics are separately opt-in.
The [emergency page](../src/frontend/iced/index.html) works when Iced cannot render.
Async WebGPU failure stops configuration/rendering and preserves first cause.
GPU OOM immediately offers manual reload while native work continues. Other device
failures allow one automatic reload/episode, then manual recovery; a healthy
interval clears the session-storage counter, independently of notices.

A Firefox root process segfault permits one automatic browser replacement while
native work and committed documents remain. The replacement reconnects to current
native snapshots; browser-local view state and unsubmitted drafts reset.
[Crash reporting](logging.md#firefox-sigsegv-recovery) remains active with logging
disabled and explains the recovery limit and retained record.

## Shared form expansion and dividers

[Transitions](../src/frontend/iced/src/view/shared/transition.rs) keep conditional
bodies mounted with stable widget identities, revealing natural-scale layout
through a top-fixed 200 ms ease-in/out clip. Reversal starts at current height;
first layout/width changes measure directly; unchanged updates do not restart.
Nested bodies follow reflow without double animation. Consumers: Dataset choices/
splits/size/progress, custom weights, Predict saving and diagnostics
(the latter retains its bottom Show/Hide trigger).

Drawing/input share reveal and scroller clips. Closing disables input immediately,
retires gestures without activation, releases hidden/partial focus and exposes
only eligible controls to traversal/operations. A collapsed disclosure can still
report its zero-height layout boundary. Its fields become keyboard and pointer
targets only within the revealed area. Popups require full reveal and offscreen
pressed controls still receive release cleanup. Only visible motion redraws.

[Section dividers](../src/frontend/iced/src/view/shared.rs) are full-width 1 px lines
in theme outline color, with 4 px above/below (9 px total). Dataset
places them after the entire benchmark override and after Overwrite, without
extra boundary spacing; Advanced uses the spacing specified above.

## Compact operational text

Status, progress and path text can tighten by up to 2 px in 0.5 px steps to
fit one line, down to 12 px or the user's smaller starting size. Further
overflow uses an ellipsis. With hints enabled, hover reveals the original text. Line breaks appear
as spaces on the fitted line and survive selection and copy. Card headings,
help, fields, tables and Status notices keep their ordinary wrapping.

Under **Settings → Appearance**, **Tooltips** defaults on and **Tooltip delay
(ms)** defaults to 1000. A nonnegative whole number sets the delay, with zero
for immediate hints. Turning hints off preserves the saved delay. Hover a
visible target or focus a supported control to read its hint. Scrolling it fully
out of view hides the hint. Returning to it starts a fresh hover delay. Icon
actions keep a readable name with hints off. [Appearance settings](../src/frontend/iced/src/view/settings.rs) · [Tooltip construction](../src/frontend/iced/src/view/shared/tooltip.rs)

Text fitting uses a bounded binary search and caches measurements by content,
width, starting size, font and scale. Intrinsic and finite widths have separate
cache entries. The fitted text retains its paragraph and selection across
redraws. [Status text](../src/frontend/iced/src/view/shared/status_text.rs)

## Shared primary actions

| Workflow | Blue enabled idle | Red enabled active |
| --- | --- | --- |
| Train | Start Training | Stop Training |
| Validate | Start Validation | Stop Validation |
| Predict | Run Predict | Stop Predict |
| Export | Run Export | Stop Export |
| Live | Start Live | Stop Live |
| Annotate | Save Annotations | Save-only; duplicate save disabled |

[Primary action](../src/frontend/iced/src/view/workflow/primary_action.rs) uses
native activity and accepted preparation/save state; Stop preserves owner policy.
Train/Validate/Predict/Export retain an empty 10 px card gap in every state;
progress stays in cards, failures in Status. Active visible buttons animate ten
light blue segments clockwise in a 2 px band around the 4 px corners.
Disabled actions use the neutral disabled treatment. The retained renderer
uses small per-widget uniforms/shared device pipeline, narrow strips/corners,
no per-frame mesh, native field or polling. Settled/hidden buttons stop redraws.

The shared application button constructor supplies consistent padding; responsive
action cells center their labels. Selected choices use a pale blue surface and
blue text, distinct from filled execution actions. Flat panels use compact
semibold headings and a tinted header. The [design reference](../DESIGN.md)
records the visual tokens; [theme](../src/frontend/iced/src/fluent_theme.rs)
and [shared controls](../src/frontend/iced/src/view/shared/controls.rs) own them.

## Validation workspace and shared viewer

Validate's center is fixed at 16:9 regardless of other pages' aspect. Equal 8:9
halves contain the COCO metrics table and a non-scrolling 2×3 atlas with
4:3 cells and explicit empty slots. The metrics table scrolls independently
and right-aligns values under each metric type. Once results arrive, recall rows show the
actual detection cap for each populated metric column. Before then, a single
recall row reserves space. [COCO summaries](rfdetr-workflows.md#evaluation-metrics-and-retained-samples) · [Table rows](../src/frontend/iced/src/view/validate/results.rs)

**Metrics** and **Validation preview** share a heading strip. The preview heading
includes the number of available samples in the paired atlas. The atlas uses shared
containment/padding/border/spacing/hits, preserving source aspect; sample ownership
stays Validation-local. Capture continues during detail; closing returns to retained
population. [Sample retention](rfdetr-workflows.md#evaluation-metrics-and-retained-samples)
owns generation/refusal behavior. Boxes and available Masks/OKS columns retain
their actual native detection caps and unavailable values.

Explore/Validate share the [image-viewer panel](../src/frontend/iced/src/view/image_viewer.rs):
Sample, Previous/Next, Fit, Ctrl-wheel zoom, right-drag pan, overlays, Close,
Basic/Fast/Neural Upscale, Open in Annotation. Validation navigates retained samples
only. Its opaque modal covers headings/center while leaving sidebars visible.
Selection uses displayed atlas metadata; a held target is admitted once until
it changes/release, not on every publication. Requests use common connection/
settings/system admission. Upscale targets selected native sample; Annotation
captures drawn sample/view and imports GT (including masks/joints), not detections.

Groundtruth/Detections checkboxes control complete layers, retaining finer Labels/
Masks/Boxes/Skeletons. Labels are Iced-local; native plane changes recompose
retained products. Joint uncertainty is independently selectable. Atlas groups
sit under preview, not metrics; complete groups wrap with 20 px gaps. Explore
keeps Fit/Original left and overlays right with ≥20 px separation. Hidden atlas
controls retain measured footprint during detail without duplicate identities/input.

GT RGB complements Det RGB per channel (`255−value`) with existing alpha. Native
mask/outline overlap sums saturated RGB (Linear Dodge), then applies alpha;
complements yield white before alpha. Captions use painter order GT then Det,
including Det backgrounds above GT glyphs. Font/contrast/alpha stay shared.
Validation owns this dual-layer policy; Explore uses its single palette/layer.
[Caption preparation](../src/frontend/iced/src/presentation_surface/labels.rs)
retains separate GT/Det collections, shared paragraphs/colors and derived bounds;
hidden layers paint nothing. Diagnostic visits preserve original sample/label order.

### Display confidence

Advanced **Display confidence**, help **Preview only**, accepts finite `[0,1]`,
default 0.4, with 450 ms debounce. Decimal precision survives native float storage;
there is no 0.01 quantization, button/wheel/arrow increment. Partial text survives
rebuilds; empty/out-of-range input cannot replace accepted setting.
[ValidationDisplaySettings](../src/controller/contracts/validation_display.h)
persists under `workflows.validate.display`, separately from evaluation request.
Scores ≥threshold recompose retained detection labels/boxes/masks/joints;
GT/raw predictions/inference/metrics/reports/import are unchanged. Lowering reveals
retained detections without evaluation. Image metadata records the completed
setting, so pending newer edits cannot misfilter old captions.

## Original view and annotation import

Explore **Original content**/Validate **Original** restores source aspect using
completed pixels: Stretch uses full content, Letterbox crops stored padding.
Off shows whole product at native input-canvas aspect, even for restored Upscale
pixels. Missing source extent falls back to sampled pixels. It opens no source
file and recovers no discarded detail.

Paired `VisualFrame` contains canvas/content/source extents and optional resize
provenance. Upscale separates native/prepared/output geometry. [Surface geometry](../src/frontend/iced/src/presentation_surface/geometry.rs)
applies a coherent transform to pixels, boxes, masks, joints, labels, fit/pan/zoom,
clipping and inverse input while distinguishing sampling from displayed aspect.
Original reuses completed pixels without launching/changing processing.

Basic/Fast/Neural Upscale uses current selected native detail/document, even while
an older fallback remains visible. Shared [input preparation](gpu-execution.md#upscale-input-preparation)
restores known Stretch before processing and retains Letterbox, independently of
Original. Derived products retain source identity/extent and prepared/scaled
geometry; the same view preference applies.

Open in Annotation captures exact drawn image, crop and target extent at dispatch,
including derived output. `AnnotationOpen` does not reinterpret later settings.
Target aspect fits sampled extent and rounds to integer dimensions; screen zoom/
clipping does not change import. Receiver copies settle before borrow release;
continuous annotations/joints/uncertainty use the same crop/aspect mapping.
Navigation/preferences cannot alter accepted import. Masks have support independent
of boxes, including pixels beyond them and present-empty masks. [Materialization](../src/controller/presentation/visual_document.cpp)
validates before replacing the editable document.

## Training dashboard

Charts fit the measured plot width, available height and selected aspect.
The aspect defaults to 16:9 and also offers 9:16, 4:3, 3:2, 1:1 and 16:10.
The source selector identifies the live or saved history and its selected
model and weight trajectory. **Charts** shows the selected count. **Plot
settings** holds the axis and sampling controls. Opening a selector leaves
the plot's aspect intact.

| Charts group | Available tiles |
| --- | --- |
| Training | Loss (epoch mean), learning rates, class/cardinality errors |
| Evaluation | AP, average recall, precision/recall/F1, area breakdowns |
| Performance | Epoch-average images/second, plus one GPU tile for utilization, memory and temperature |

**Reset to main charts** restores loss, learning rates, AP, average recall and
precision/recall/F1 and returns to the grid. Tiles use one or two columns and
as many rows as the plot can accommodate. Numbered **Chart pages** expose
the remaining selected tiles.
Activating a tile title expands it within the same plot. **Back to charts**
returns to the grid. Empty history, an empty selection, and a metric awaiting
validation have distinct messages. Loss components and task-specific box, mask
and keypoint scores share their corresponding charts. AR labels use actual
caps. Unavailable measurements leave gaps. Picked-point labels use the
Appearance tooltip setting and show four significant figures or scientific
notation. Disabling hints keeps the point marker. Selected output shows its method, path, ingredients and
validation independently of the curves. [Chart catalog](../src/frontend/iced/src/view/metrics/catalog.rs) · [History and sources](rfdetr-workflows.md#saved-history-and-plots)

The horizontal axis defaults to epoch with fractional live positions and can
switch to optimizer steps. Short vertical labels leave room for ticks. The loss
heading identifies epoch means, throughput uses images/second, and GPU legend
entries give %, GiB or °C. Log scale applies to loss. A loss-scale
change preserves non-loss cameras/legends/geometry, including hidden/saved views;
reapplying the same value does not invalidate. Preparation keys retain effective
per-chart scale.

Plots retain series/camera/legend through expansion, hiding and navigation.
Unchanged remounts preserve view; data/limit/scale changes follow autoscale.
Wheel or trackpad input over the grid scrolls the page. In an expanded plot,
Ctrl-wheel zooms and plain wheel scrolls. The packaged browser reserves
Ctrl-wheel for the application, keeping the browser page scale stable.

[Metrics history](../src/frontend/iced/src/view/metrics/history.rs) retains ≤128
endpoint/extrema buckets per curve, independently live/saved. Sequence gaps,
unavailable values, missing records and new attempts break lines; isolated points
remain markers. Retired disconnected summaries post Status omissions and remove
their extrema; coalesced live data preserves pending gaps, saved history is
unchanged. Hidden charts ingest without geometry work; visible changed charts
prepare, retaining plots/series/GPU capacity.

Owned [iced_plot](../third_party/iced_plot/src/plot_widget.rs) preserves settled
state outside transient widget trees. Axis text is outside shaders, rotated Y
and themed. Cursor captions reconcile after camera/bounds, share immutable
publication payloads and clear once on leave. Rendering uses painter-order
content/highlight/crosshair in one chart-sized MSAA pass/resolve, then clipped
composite. [Picking](../third_party/iced_plot/src/picking.rs) bounds GPU readbacks
and never reuses unsettled mappings. These are ownership guarantees, not measured
performance claims.

## Numeric editing

Editors with a trailing delay own a [one-shot subscription](../src/frontend/iced/src/view/shared/debounce.rs).
A newer edit replaces the pending generation. An unrelated update leaves
the deadline intact, and a stale expiry cannot submit a later draft.
Submission does not depend on a continuous redraw loop.

Integer fields have no increment buttons/wheel mutation; keyboard edit/select/
paste and bounded arrows remain. [Typed fields](../src/frontend/iced/src/view/workflow/fields.rs)
retain native signed/unsigned identity/constraints without floating conversion.
Numeric inputs use a 112 px width, clamped by their available cell; paths retain
the full field width. Numeric grids reflow without stretching the input itself.
Explore min/max instances are paired 0–10,000 fields, clamping to each other;
first/last compiled indices also share a row where space permits.
Seeds/index inputs preserve exact u64/range policy. Compiled ranges address
physical IDs through `slot_count−1`, not eligible `image_count−1`; filters/
navigation skip holes.

Explore presents submitted drafts or ready snapshots. Its sample filter
controls retain their drafts and keyboard focus as the pending and committed
summaries change. Class checklists derive membership once per list, retaining
All/None/Subset without per-row vector scans.

Vendored NumberInput retains child text/modifier trees through diff/layout and
row/column padding changes. Incomplete/equivalent spellings (empty text, `0.`, `0.40`) survive
unrelated rebuilds while accepted value is unchanged. Changed authoritative values
replace it; rejected numbers restore accepted text. Display confidence additionally
disables arrow increments.

## Typed application boundary

[Application wire](application-wire.md) owns schema/generation, record formats,
limits and connection failures. Compatible complete Bootstrap precedes native
state installation. Generated dispatch reaches handwritten reducers; Rust owns
presentation/interaction. WebSocket carries controls/logical facts; independent
FD graphics carries completed images with schema/frame/product/source metadata.
Firefox transports it opaquely. [Metadata decoding](../src/frontend/iced/src/presentation_surface/metadata.rs)
checks extent/schema/exact image/product pairing. Invalid candidates preserve
safe read custody and last valid image.

## Shared immediate workspace input

[Input capture](../src/frontend/iced/src/workspace_input.rs) records movement,
all button edges, enter/leave, wheel and cancellation across workspaces; click
count belongs to press, giving one native effect per gesture. Iced transforms
coordinates and retains pan/zoom/hover; native Annotation resolves editing targets.
Passive products use the same vocabulary without tools.

Annotation maps drawing input through the geometry of the last encoded
Annotation image. A replacement or a reused buffer supplies the new coordinates
when its image is drawn. Fit applies the current view transform. Pixel sampling
and transfers also require the matching readable image. [Canvas geometry](../src/frontend/iced/src/presentation_surface/renderer.rs)

```text
Iced capture → ordered connection → generated compact interaction
    → native owner queue/effects → dirty render → completed graphics image
```

Mouse records and commands retain order even before Bootstrap epoch, reuse
encoding storage and survive temporary pressure. Admission waits on neither
frontend credits nor document/display settlement. Essential allocation/transport
failure closes the peer rather than shortening a stroke.

## Ordered annotation input and retained storage

[WorkspaceInputQueue](../src/controller/presentation/workspace_input.h) starts
at 64, grows geometrically, retains capacity and pops O(1). Annotation queues
mouse/document/peer records together; its input worker owns document/reducer/
history and synchronization. Peer admission is checked; stale-document records
cancel; accepted path-dependent samples are preserved. Peer replacement queues
gesture cleanup before replacement input.

Undo/Redo directionally reads the journal then moves the entry after admission/
live-payload preparation, preserving bounded history, editor facts, stable runtime
object/element identity and full payloads without reversed copies.

## Document commands and settlement

Open/Edit/Save follow admitted mouse/commands. Edits/save settle independently of
display. Opening/color sampling use GPU continuations that suspend dependent
document effects while transport/other systems progress; Stop remains available.
`busy=true` means queued admission; later state reports completion with separate
revisions and potentially reversed reply/event arrival. Neither proves texture
validity or GPU read settlement. Rejection, wire/resource failures and cancellation
retain typed outcomes.

Named class/joint schemas preserve connections, flip meaning and visibility.
Skeleton controls select/edit connections and set Unannotated/Occluded/Visible;
skip selects next and reset clears the selected point to Unannotated. Known
schemas initialize all named joints and retain matching joints by name on category
changes; free-form skeleton editing remains available. Import/save/history keep
joint meaning independently of labels.

[Saving](../src/controller/subsystems/annotation/annotation_persistence.cpp) writes
named CBOR through exclusive sibling staging, file sync, rename and parent sync.
Directory destinations use document-identity filenames. Publication failure keeps
the incumbent; failed parent sync after rename reports uncertain durability.
[Decoding](../src/controller/contracts/annotation_serialization.cpp) also admits
older documents without joint schemas, converting boolean node visibility to
Visible/Unannotated without inventing joint names. Explicit Load can attach
legacy constant-resource documents only to a ready image with matching geometry;
it reports that conversion and never falls back from a malformed modern document.

## Reduction, publication, and source changes

Annotation input captures immutable scene/editor/preview descriptions for a
separate renderer. Three reusable descriptions cover scratch/newest pending/
active GPU work; only unsubmitted newest work coalesces. Occupied output retains
baseline/pending work and arms actual availability while input proceeds.
[Document reduction](../src/controller/subsystems/annotation/annotation_reducer.cpp)
keeps four revisioned immutable scene backings, separately capturing editor/
gesture facts. Readers can hold old content; replacement invalidates even equal
revision numbers.

[Raster execution](../src/controller/subsystems/annotation/native_annotation_algorithm.cpp)
tracks packed geometry/masks separately from allocation-local damage. Reuse checks
content, offsets, dimensions and capacity; changed words upload one enclosing
range, removed/disabled objects invalidate membership. Upload events protect
staging; growth/failure requires refill. Raster clips conservative bounds to
damage, including mask support/handles, preserving painter order; flat runs visit
only admitted pixels.

Logical UI follows latest committed document; frame facts describe completed
pixels even when input leads. Full UI and compact frame progress have separate
revisions; preview-only events omit document. Bootstrap restores logical facts
independently of graphics. Import/size validation precedes committed replacement.
Press resolves current document/tool with selected-handle precedence/image
coordinate tolerances, then retains that target through samples/history. Runtime
identities are not saved. Fractional boxes truncating to empty raster skip only
outline, preserving gesture/mask/selection/damage.

Mask hits find one normalized row/start predecessor in O(log R), preserving
painter/handle order. Cleanup caches disk reach per absolute row offset across
erosion/dilation; preview construction accumulates exclusive support bounds while
writing, retaining empty/HSV semantics without another scan.

All six visual producers share [VisualRuntimeOwner](../src/controller/presentation/visual_runtime_owner.h).
Input/content, workspace admission and actual completion wake dirty work;
planes/damage/geometry/staging reuse capacity. Idle renderers have no repeating
timer. Browser redraw does not rerun domain processing. Producer events notify
Presentation directly; frontend selects only on viewed-product changes.
Presentation retains one submitted/latest pending selection/notification. Newer
source facts can retry a refused borrow. Unchanged unavailable state waits
for notification. The [visual control queue](application-wire.md#connection-compatibility-and-failure-behavior)
can stall or reconnect while the active graphics selection continues.

## Native GPU custody and completion

Only an explicitly bound Firefox `WebGPUParent` actor opens the workspace
channel. A process-exclusive claim and serialized bind/unbind protect generation/
device/owner admission. Supersession closes old admission while reads/submissions/
callbacks retain obligations; claim lasts until final physical owner releases.
Replacement gets a fresh connection. Peer loss is authoritative; logical selection
never proves GPU completion.

| Producer | Retained raw products | Display |
| --- | --- | --- |
| Explore | Thumbnail cache, clean/semantic atlas, separate detail | Fused finalization; changed atlas regions |
| Annotation | Copied clean baseline and immutable scene planes | Fused raster finalization |
| Predict | Latest pixels/annotations and owned preview | Fused visual-runtime finalization |
| Validate | Six captures, progressive/displayed selection | Fused reusable atlas/detail |
| Live | Clean captured pixels and paired semantic output | Composes the selected raw or analyzed input and its display overlays |
| Upscale | Copied clean/semantic input, document, derived cache | Fused selected-result finalization |

Explore's raw pool has three slots, Live and Upscale have four each, and the
other producers have two. These pools retain inactive results. Validation
captures are separate. In Live the slots
can hold an older reader, a committed crop, a displayed preview and its next
replacement. [Live receiver](../src/controller/subsystems/live/native_live_algorithm.cpp)

Foreground graphics owns two persistent display buffers,
reused across selection; growth/replacement retains older backing through readers.
Raw reads and browser acquisition protect distinct storage. Clean-only same-device
work may alias final storage when lifetimes permit; otherwise independent raw
work continues despite display pressure. Semantic products retain both planes.
Front/back changes need not copy, and allocation identity is not product revision.

Live and fresh/warm Upscale overwrite every active pixel via `PublishRetained`;
semantic-only Upscale preserves clean through ordinary Publish. Partial producers
retain initialization rules. Pending finalization holds its completion-draining
owner even after cross-device raw read release: workspace replacement/writes
still wait for final display work. [GPU interop](gpu-execution.md#shared-workspace-interoperability)
owns admission/layout/growth and physical imports.

BorrowFrame/BorrowDocument receivers complete copies before release; device
mismatch uses producer-owned peer/pinned transfers, separate from display.
Presentation borrows exact metadata and admits finalization on the producer;
Firefox owns allocation, native writer import/publication/timeline. There is no
extra Presentation pixel pass. Offers alone grant no browser read.

[Native writer](../src/controller/presentation/native_presentation_writer.cpp)
waits GPU readiness, signals odd ready value, publishes exact frame/metadata then
eventfd. Firefox nonblockingly acquires latest completed offer without matching
application snapshot/unfinished work. Misses retain fallback and retry on a
readiness edge. Direct samples GENERAL; copy mode writes one reusable sample.
Source reuse requires the final Vulkan ownership release's even timeline signal
and actual native settlement. Acquired, ReleaseSubmitted and ReadSettled are
different receipts. Callbacks wake the worker; ordinary pumping is nonblocking,
initialization/terminal retirement synchronize where required.

Ready-flag visibility does not prove callback return. Counted completion retains
backing until callback settlement. Outstanding ownership defers retirement via
wake notifications; unproven completion retains custody/closes unsafe admission.
Dead-browser cleanup cannot await its timeline. Source/arena identities differ:
≤2 sources/arena, ≤6 records total, ≤3 active/candidate/retiring arena generations.
High-water growth prepares unpublished candidates without losing fallback.

Copy uses two Primary sample slots (fallback/incoming), shared across rotation;
direct retains control identity without arena pixels/copy. Copied source may
retire while sample remains; direct fallback holds source. Page/draw/source/
arena obligations settle independently. Vulkan devices/FDs/CUDA contexts outlive
registry/IPC removal and partial failure. Browser exit is not completion. Canvas
DMA-BUF descriptors/semaphores retain actual [submission custody](gpu-execution.md#browser-canvas-descriptors-and-submission-custody).
Live rate controls capture/consumption; Firefox queue/swapchain/compositor/Wayland
controls display. Reuse adds no intentional frame delay or hard one-frame promise.

## Explore gallery and displayed geometry

**Dataset & filters** contains the source, included classes, sample filters,
order and compiled index range. **Show loading options** reveals loader
settings. **Dataset details** contains the visible classes, export summary,
current export and optional **Show render details**. The two class checklists
have independent scroll and All/None controls. Included classes select images.
Visible classes select overlays and the objects eligible for export.
[Dataset and filters](../src/frontend/iced/src/view/explore/dataset.rs) · [Dataset details](../src/frontend/iced/src/view/explore/details.rs)

Gallery navigation and the readiness caption remain visible at narrow widths.
**View options** contains Columns, overlays and augmentation. It starts closed
below 620 logical pixels of gallery width and open at 620 or wider.
An explicit choice survives resizing. Ordinary wheel input
over the gallery scrolls its own pane. [Gallery toolbar](../src/frontend/iced/src/view/explore/gallery.rs)

Stop is available during opening/open/Detail, cancels/closes and retires resources
after reads, then returns **Waiting for a dataset** with saved settings. Detail
Close returns retained gallery. [Dataset residency](datasets.md#explore-thumbnails-and-atlas-residency)
owns caching/tile admission. Demand includes partial rows, so measured N/N+1 rows
may alternate without card raster changes.

Eligible image_count differs from physical slot_count. Matches/navigation count
eligible filtered samples; displayed IDs, selection, donors/cache retain physical
IDs. Holes are never background/dense substitute samples. A ready nonempty gallery
without paired drawable pixels shows Preparing visible tiles while work/readiness
is pending, otherwise Restoring gallery. Refused/failed presentation shows Gallery
unavailable; domain failure keeps its own cause. Logical status is Dataset ready.
Counts/scroll persist, and the GPU/input surface stays mounted beneath status so
first/replacement binding can form.

[Routing](../src/frontend/iced/src/app/presentation.rs) retains restoration for
current dataset/frame. Return requests publication; reply settles selection but
only matching paired drawable metadata satisfies restoration. Obsolete Detail
retirement still protects SampleRead/encoded draws. Capacity waits for real
readers. Rejected offers retain exact product through settlement/reconnect gaps;
receipts are consumed once and stale duplicates cannot displace newer gallery
work. Recovery uses retained products/notifications without reopening/polling.

The gallery sensor measures under Detail, retaining size/capacity/columns/row/
fraction without submitting viewport edits. Return reconciles via native events,
including repeated orientation changes. First usable measurement wakes pending
Open; zero capacity keeps it pending without another click/event. Independent
gallery/detail handles preserve unchanged gallery revision under newer domain
observation; changed requirements resume cache work without discarding neighbors
or waiting for unrelated disk lanes.

Paired `ExploreAtlasLayout` records first row/count/capacity/origin/columns/card
extent. Visible rows differ from high-water storage. Pending/displayed metadata
controls cropping, captions, circular placement and hits, even with newer layout
pending. Identified placeholders can hover/select before thumbnail readiness;
blank final-row padding cannot. Same-image revisions preserve transforms/identity.
Zero paired matches adds an opaque No samples match the filters overlay without
retiring native empty publication/read custody.

Labels use local checkbox over paired geometry; toggling needs no GPU image and
persists with view settings. Boxes/Masks/Skeletons dirty native planes, including
idle viewport. Augmentation replacements preserve clean pixels/meaning until
completion. Metadata installation prepares shared caption text/paragraph/color/
contrast; category index is O(1) and constructs referenced categories only.
Detail folds selection into that index. Pending edits cannot recolor older captions.

Select/Next/Previous/Close cancels departed derived work while retaining last
frame. While requests settle, navigation accumulates bounded net offset modulo
match count; opposite clicks cancel, explicit select/Close clears, admission later
drains it. Route teardown releases display custody. Original preference remains
with same image through routes/reconnect; another image uses its own preference,
even while fallback is displayed.

### Export visible classes

1. Open a compiled split in Explore. Under **Included classes**, choose the
   image population and settle the gallery filters and order.
2. In **Dataset details**, choose **Visible classes**. Check **Boxes**, **Masks**
   or **Skeletons** in the viewer. Each retained object must have every checked
   type. For example, checking Masks and Skeletons keeps objects with both and
   includes their boxes. **Labels** controls on-screen captions.
3. Choose **Auto Output** or browse to an output root, then click **Export
   visible classes**. Start requires a ready dataset, settled settings and
   filter edits, at least one visible class and at least one annotation type.

Explore freezes the full matching order, visible classes and annotation choices
at admission. Later filter edits, scrolling, viewport changes and augmentation
affect the gallery while the worker reads the original selection. Progress shows
matches checked and images written. Export progress updates independently of
the preview. Completion displays the published dataset path on success.
**Cancel export** withdraws work before publication. An empty result produces
no dataset. Opening another dataset also requests cancellation. **Stop** starts
asynchronous closure. Explore releases its dataset and previews after export
and active reads settle. [Directory export files and provenance](datasets.md#directory-datasets-exported-by-explore)
· [Output roots](rfdetr-workflows.md#run-output-directories)

## Browser draw eligibility and retained fallback

Graphics acquisition returns immutable metadata/read permission; Iced derives
labels/layout from that pair. Logical snapshots never grant draw permission.
The [workspace primitive](../src/frontend/iced/src/presentation_surface/renderer.rs)
samples the direct source or copied arena slice inside Iced's active render
pass. Each prepared draw retains its own geometry, clip, bindings and sample
through encoding, including multiple draws prepared before the same pass.
Queue ordering allows drawing after submitted copy before callback. Direct completed
acquisition can become fallback immediately; copy requires actual completion.
Obsolete completion cannot promote another source/release newer sample/metadata.
Capacity retry may retain logical publication with newer physical transfer sequence.

SampleRead independently protects fallback, encoded draws and enabled probes.
Vendored Iced resource batches attach to the actual encoder and release after
submission settlement/abandoned encoding, including screenshots. View construction/
diagnostic callbacks cannot release encoded reads; work-done means settlement,
including failure, not successful rendering.

| Event | Permission |
| --- | --- |
| Command admission/completion | Logical state change |
| Image publication | Expose completed pixels/metadata |
| Acquisition + valid metadata | Direct draw or queue copy-ordered draw |
| Source-release submission | Arm even-value observation; no reuse |
| Actual even settlement/ReadSettled | Settle exact physical source read |
| Direct acquisition/completed copy + matching metadata | Promote exact fallback |
| Encoder/submission settlement | Release independent draw hold |
| Final display/draw/probe release | Release page sample; direct reuse also needs read settlement |

[presentation_surface](../src/frontend/iced/src/presentation_surface.rs) owns page
custody/draw preparation; its gallery module retains atlas pairing, app routing
owns source/view transitions. Last completed pixels remain drawable during work,
growth/copy. Fit/pan/zoom/clipping/redraw reuse them. Same-image revisions preserve
transforms; changed source or connection identity resets, even with repeated revisions.

Renderer caches actual TextureViews/bind groups, reusing returning direct views.
Replacement refreshes affected bindings before backing release; teardown drops
bindings before texture retirement. View equality authorizes binding reuse only;
SampleRead/completion still govern lifetime. Redraw skips unused coordinate
projection but reconciles input cancellation/view/FPS; pointer input maps fully.
Unacquired offers require no read settlement; rejected acquisitions still release
GPU ownership. Hidden/pressure state does not acquire unused offers. ArenaTexture
explicit retirement waits for views/bindings/probes/readers, not JavaScript GC.

## Browser redraws and FPS

Iced retains the shaped paragraphs and clipped placements for Live and Predict
captions. The widget reuses placement while the paired label content, drawable
frame, source region, view transform, clipping and scale agree. Changed content
or layout recomputes the affected placement. In an upscaled view, it maps
anchors and Live background exclusions from the same source coordinates. A
caption is hidden if its visible background or glyph footprint intersects an
excluded rectangle. Reusing a layout still draws the current frame on each
visible redraw. Live requests successive frames while following capture.
A held result settles unless a matching assist or view edit is pending.
After Stop, a TTD click or view change can repaint the retained labels and
then settle. A visible FPS meter or a fallback draw awaiting its target can
also sustain redraws. Empty galleries and fully clipped views skip this work.
[Live demand](../src/frontend/iced/src/view_model/presentation.rs) ·
[Caption layout](../src/frontend/iced/src/presentation_surface/labels.rs)

Visible browser redraw may continuously reuse fallback; native dirty rendering
progresses independently. Canvas resize and real Wayland fullscreen entry/exit
retain layout/configuration/presentation during compilation; a document fullscreen
flag alone does not prove window resize. [Validation](validation.md#dataset-presentation-and-lifecycle)
and [gated observations](logging.md#dataset-presentation-evidence) define evidence
without driving work/redraws.

Show FPS counts actual queue submissions containing workspace draws, once per
meter/submission; clipped/abandoned/unsubmitted work counts zero. Encoding,
presentation and work-done are separate. [FPS owner](../src/frontend/iced/src/workspace_fps.rs)
refreshes retained text every 500 ms, six pixels inside upper-right. Disabling
removes meter/clock/counter/submission observer. It is a product setting independent
of diagnostics; rendered placement checks use asynchronous capture.

## Diagnostics and acceptance

Diagnostics never authorize input order, drawing, cache validity or lifetime.
Ordinary `./mmltk --gui` leaves collection/probes off. [Logging](logging.md) defines
activation/formats and independent acceptance control/reporting; [validation](validation.md#gui-behavior-and-evidence-ownership)
maps causal native tests and actual packaged Wayland evidence.
