# Desktop controls and presentation

Use the [workspace atlas](layout.md) to locate a pane and
[GUI inspection](gui-inspection.md) to check a running workspace. For
the training and deployment choices behind the controls, see
[RF-DETR workflows](rfdetr-workflows.md).

## Workflow layout and navigation

Open **Settings → Workspace layout**. Choose Dock for persistent setup,
Sheet for a navigation rail or Stage for a larger work area with a Setup
drawer. All seven destinations remain available. Layout and theme save
independently. Check the footer for the save outcome before closing.

[UI scale](../src/controller/contracts/workflow/view_state.h) changes the
logical space available to every pane. Release the slider or enter a
percentage to apply it. At narrow widths scroll the body horizontally.
On Live and Annotate scroll the side panes while keeping the canvas in
view. In Stage close Setup to return input to the work area.

### File and folder selection

Use **Location → Go**, breadcrumbs or a folder row to navigate within
the mounted launch scope. **Show hidden** includes dotfiles. Page through
long directories with **Previous** and **Next**.

- For a file, select a row or enter its name. Confirm **Replace** when saving
  over an existing file.
- For a folder, leave the path blank to select the current directory.
  **New folder → Create** opens the new child.
- Escape or **Cancel** leaves the original selection intact. For a rejected
  path, check access and [picker scope](application-wire.md#file-dialog-observations).

## Training, validation, and prediction

1. Choose a task and preset or load an artifact. Select the dataset or
   prediction source.
2. Set **Output** and **Compute** in the inspector. Check the destination
   before starting. Validate and Predict retain the saving choices made
   at Start even if the viewer changes later.
3. Start once. Settings may need to settle and weights may need preparation
   before work begins. Check the current operation and [Status](#session-status)
   if an action stays unavailable.

### Learning profiles in Setup

Choose a [learning profile](rfdetr-workflows.md#learning-profiles) to pair
ordered classes with a preset and native crop size. Check the restored
checkpoint and saved history. Profile selection leaves training idle.

### Training and validation progress

Read the active pass alongside the selected run. The progress display
can advance while charts show a saved run. During evaluation, compare the
pass purpose and selected weights before interpreting a metric change.
A missing evaluation produces a gap in the chart.

### Scratch and continuation controls

| Goal | Choose |
| --- | --- |
| Begin a new training trajectory | Scratch, then choose the initialization policy |
| Bring weights into a different run | Transfer and check the class mapping |
| Continue the same optimizer and session | Resume and confirm the complete session selected by inspection |

Selecting weights from a saved run can offer Resume from its latest
complete session. Check the continuation source before starting.
[Checkpoint selection](model-merging.md)

### Lane and recipe controls

Choose whether lanes share gradients or train independent models. Set
global batch, accumulation and worker placement. Compare the effective
batch per update with images per session round. A change in admitted
physical capacity need not change the logical update.

Use **Recipe scope** for global defaults or a particular model. Existing
overrides can survive an optimizer switch. **Use optimizer defaults**
resets overrides within that scope. Check [training semantics](rfdetr-training.md)
before changing merge cadence, sampling or supervision.

### Augmentation controls

Open **Data sampling and augmentation**. Check the GPU augmentation switch,
the final epochs without augmentation and each effect's probability and
strength interval. A zero probability disables the effect. Turning off
the group keeps the individual settings for later.

### Precision selection

For native execution choose a supported precision in Compute. Training
validation uses the training choice. A supplied engine constrains execution.
When preparing a new graph choose precision in Deployment. Mixed INT8/FP16
also needs calibration input. To deploy desktop training results, open
the selected weights in [Export](rfdetr-workflows.md#deployment-precision).

### GPU selection

Train uses the order in which devices were added as rank order. Retain
at least one device. Validate, Predict, Export and Live each select one.
If a saved GPU appears unavailable, check the current inventory and
choose an available device before starting.
[Device controls](../src/frontend/iced/src/view/workflow/gpu.rs)

### Dataset compilation controls

Check the compiled path first. To build a split, open **Compile dataset**,
choose the source, destination, dimensions and storage, then verify split
membership and overwrite policy. Check [benchmark choices](benchmark-datasets.md)
for optional sources and mask recovery. Wait for publication before
opening the new [compiled dataset](datasets.md).

## System Info

Open **System Info** to compare available devices, memory and transfer
capabilities with the route actually admitted at Start. A capability
alone cannot prove that a particular frame used it. Check **Status** for
a downgrade and use the [DMA guide](gpu-dma.md) before requesting host
changes.

## Live capture and analysis

Choose the GPU and source before **Start Live**. For Screen authorize
one monitor. For Video choose an available camera. For Phone follow
[pairing](phone-camera.md). Start with a raw preview to verify the source
and framing, then enable a model. Stop before changing the capture device
or GPU.

### Models and crops

1. Use **Add model** to prepare up to four slots on the capture GPU.
   Choose the artifact, engine and confidence for each active slot.
2. Open the crop editor. Inference pauses while the full input stays visible.
   Assign a slot and optional class filter to each region. Crops using the
   same slot need disjoint interiors. Different slots may overlap.
3. Apply a valid layout or cancel to retain the previous mapping. Applying
   an empty layout restores full-source processing. If a saved crop no longer
   fits, correct its position and size before applying it.

See [sample collection](live-samples.md) for a multi-crop setup, class
rules, mask assists and clean training output.

### Run and inspect models

Watch raw capture while a model prepares. A failed slot leaves its regions
without inference. Other ready slots can continue, but automatic collection
needs a complete analysis. Compare engine and precision with the requested
artifact before changing thresholds.

### Stitching and tracking

Live rejoins detections in source coordinates and suppresses duplicates.
Enable tracking to follow identities across crop boundaries. Smoothing
changes displayed geometry. Inspect original observations when deciding
which samples to keep.

### Edit while capturing

Adjust confidence or an assist layer, then release the slider or apply the
edit. A pending pixel selection needs the exact displayed image. If it
expires, select again. Use Retry or Cancel on failed delivery. Check the
active class and scope if a layer preview disappears.

### Frame pacing

Enable **Smooth boxes and masks**, choose at least two smoothing frames,
then select **Frame pace to annotations**. Live gradually adds delay to
align the image with centered observations while smoothed detections
remain visible. Compare annotation delay with total display age.

### Hold and annotate

**Hold frame** keeps the drawn result. **Hold next** waits for the next
analysis. Capture continues. On a held frame, choose **Annotate** to edit
the visible objects and masks. While following an analyzed stream, choose
**Hold and annotate** to open the next eligible analysis.

Use **Refine** for a training selection whose proposal
decisions must survive editing. Save the reviewed revision explicitly.

### Review the last frame

**Stop Live** clears the viewer. If Live retained a processed frame, choose
**Show last frame** to inspect, annotate or upscale it. **Hide frame** or
leaving Live ends review. A new capture waits for its own images.

### Reading Live TTD

Open **Frame timing** in the inspector. Clear **2s update** for the latest
completed measurements. Use the [timing view](../src/frontend/iced/src/view/live/performance.rs)
to distinguish unavailable, estimated and confirmed times.

```text
usable arrival → detector starts → last crop finishes → product → screen
               preparation       inference             post      display
```

Compare source interval with the elapsed time at each stage. A negative
budget means that stage finished after the next expected arrival. Concurrent
crops share the first-to-last detector interval. **Display frames behind**
counts newer arrivals. **Source to display** includes intentional pacing.
Check [GPU execution](gpu-execution.md) before attributing display age
to inference.

## Session Status

Open **Status** even over a dialog. Check the source, operation and latest
detail. Copy the message and verify the clipboard outcome. The warning
and error history is bounded, in memory and survives a transport reconnect.
Use [logs](logging.md) for durable evidence.

### Browser recovery

If the canvas fails, use the browser's recovery page. Reconnecting installs
current native snapshots. A replacement browser can lose local drafts
while native operations and committed documents continue. Verify the
operation before submitting it again.

## Shared form expansion and dividers

Expand a section before looking for its fields. At narrow widths, check
the pane scroller and wrapping before changing application scale.
[Responsive forms](studio-css.md#responsive-forms)

## Compact operational text

Enable tooltips to read shortened values. Use the underlying path or
full selection when comparing two similar display names.

## Shared primary actions

Dock keeps the main action below setup. Sheet and Stage put it in the
command row. Wait for acceptance or cancellation before starting again.
A stop request can arrive before workers and writers finish.

## Validation workspace and shared viewer

Compare results with retained samples. Toggle Ground truth and Detections
separately, then choose labels, boxes, masks or skeletons. A layer retains
its choices when hidden. Annotation import uses the sample's ground truth.

### Display confidence

Adjust **Display confidence (preview only)** to change the visible
detections. Lowering it can reveal retained predictions without rerunning
inference. Metrics, reports and ground truth stay unchanged.

## Original view and annotation import

Use Fit for the full image and Original to inspect source detail. Open
the displayed sample in Annotation and check geometry before editing.
Derived display sizes and zoom must preserve the source mapping.

## Training dashboard

Select a live or saved source and choose charts under **Plots**. A waiting
tile has no measurement yet. If the panel is empty, check that a chart
is selected and the chosen run has history.

### Reading and navigating the plots

- Click a title to expand its tile. Click again or use **Back to charts**.
- Open **Legend** to toggle curves. Hover or click to inspect a point.
  Escape clears picks.
- Drag to pan, right-drag to zoom and double-click to fit. The wheel scrolls
  the center pane. Ctrl-wheel zooms an expanded plot.
- Compare **Latest readings** with the last plotted point. Sampling and
  evaluation cadence can make their steps differ.

### Plot settings and history

Use **Epoch axis** for fractional progress or switch to optimizer steps.
**Step frequency** controls sampling. Log loss and outlier fitting change
the view while retaining the measurements. A gap can mean no evaluation
ran in the corresponding segment. See [plot ownership](architecture.md#training-plots).

## Numeric editing

A partially typed value can survive a redraw without changing the accepted
number. Complete the entry and wait for an edit to settle. Compare the
persisted result separately. Integer fields preserve exact seeds and
indices. See [field handling](../src/frontend/iced/src/view/workflow/fields.rs).

## Typed application boundary

The [presentation model](../src/frontend/iced/src/view_model) owns drafts
and routes typed actions. Native systems admit work. Follow the
[application protocol](application-wire.md) when a control updates locally
but the operation never starts.

## Shared immediate workspace input

Use the image and transform that were actually drawn. An input belongs to
that source and peer. A drag can continue across frame updates with the
same mapping. A new source or document ends it.

## Ordered annotation input and retained storage

[Annotation](../src/controller/subsystems/annotation) serializes document
edits. Undo and redo use retained edit history. Changing an overlay leaves
the underlying objects intact. Keep clean pixels available for export
while the workspace draws the edited result.

## Document commands and settlement

Finish a stroke before switching documents. Check the active revision
when saving and wait for the outcome. A successful edit and a successful
file write are separate decisions.

## Reduction, publication, and source changes

Logical state and displayed pixels can arrive at different times. A new
source needs a matching publication. Use attached image metadata for
selection and captions until that publication arrives.

## Native GPU custody and completion

A borrowed image stays live through the last physical GPU read. Replacing
a browser or cancelling work cannot release it early. See
[graphics ownership](CONTRACT.md#gpu-buffer-flow).

## Explore gallery and displayed geometry

Open a split, choose filters and ordering, then set the column count.
The gallery uses the available area to request a viewport. With the
filmstrip visible, scroll to a row and inspect its featured image.

### Check gallery readiness

Check dataset admission, a nonempty result, usable pane dimensions and
a matching publication. A collapsed pane can leave an open request waiting
for geometry. A newer filter count can arrive before its preview.

### Select the displayed sample

Select a tile in the visible atlas. The image's metadata supplies the
sample identity even if a new viewport is pending. Return from Detail to
check the restored scroll position and selected sample.

### Export visible classes

1. Settle the gallery filters and order. **Included classes** selects the
   image population. **Visible classes** chooses which objects to retain.
2. Select at least one annotation type. Each retained object needs every
   selected type. Labels control on-screen captions.
3. Choose a destination and **Export visible classes**. The job captures
   the full filtered order. Browsing can continue independently.

Check the published [Directory dataset](datasets.md). An empty result
publishes nothing. Cancel before publication to withdraw the job. Stop
closes the dataset after the writer and active reads settle.

## Browser draw eligibility and retained fallback

The browser can keep drawing the last completed image while a new one is
pending. Compare the visible sample, current source and actual presentation
before assuming the producer stopped.

## Browser redraws and FPS

Enable workspace FPS in Settings to inspect redraw cadence. Compare it
with capture and detector measurements separately. Idle views can stay
quiet while native work continues.

## Diagnostics and acceptance

Use [inspection](gui-inspection.md) to check focus, bounds and input.
For a visual change verify the [packaged workspace](validation.md#studio-parity)
in both themes and at narrow and wide widths.
