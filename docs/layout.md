# Workspace layout atlas

Use this map to find the owner of a control or to check a rendered layout.
For operation and input behavior, see [desktop controls](gui-interaction.md).

## Reading the evidence

Measure in logical pixels at the application canvas, with the same UI
scale and task state on both sides. The browser viewport can be wider
than the canvas. Use [GUI inspection](gui-inspection.md) to pair a screenshot
with its operation tree. Require a stable, untruncated tree and use the
same retry suffix throughout. Confirm painting in the screenshot. A hidden,
clipped or disabled control can still have bounds.

The dimensions below are observations at 100% scale and device pixel
ratio 1. Controls vary with content, fonts, device inventory and scroll
position. Use visible bounds to target input after any change.

## Shell and navigation

[Routes](../src/frontend/iced/site/App.studio.html) supply the destinations.
The [shell](../src/frontend/iced/site/Shell.studio.html) keeps Status,
connection, System Info and Settings outside the scrolling route list.

```text
Dock    navigation and utilities
        setup  | work                     | inspector
        action |

Sheet   rail | title and selection             action
             | setup  | work              | inspector

Stage   navigation and utilities
        Setup   title and selection            action
        [drawer over work]                | inspector
```

Measured Train panes on a **1,500 px wide canvas**, rounded to the nearest
pixel. The two one-pixel dividers in Dock and Sheet account for the gaps.

| Layout | Canvas height | Navigation | Setup width | Work width | Inspector width |
| --- | ---: | --- | ---: | ---: | ---: |
| [Dock](../src/frontend/iced/site/layouts/common.studio.html) | 1,100 | 52 px top | 291 | 877 | 330 |
| [Sheet](../src/frontend/iced/site/layouts/sheet.studio.html) | 1,080 | 78 px left | 280 | 821 | 319 |
| [Stage](../src/frontend/iced/site/layouts/stage.studio.html) | 1,080 | 48 px top | Closed | 1,124 | 375 |

In Stage open **Setup** and confirm covered panes stop receiving input.
**Close** or Escape after a focused child releases it should restore
focus to the trigger. The [pane template](../src/frontend/iced/site/components/Panes.studio.html)
owns the drawer. [Layout stylesheets](studio-css.md#layout-stylesheets)
own widths and spacing.

## How a control reaches the screen

```text
native setting → generated binding → component input
                                      ↓
page → layout slot → styled Iced widget → inspector bounds
                                      ↓
                         action → draft → native edit
```

For a missing control check its page and condition, then its slot and
clipping. For a visible control that ignores clicks check the foreground
surface, focus, lock state and action. Compare [a real field](studio.md#edit-a-real-field).

The following Dock observations use a 1,500 × 1,100 canvas. The setup
scroller measured 291 × 984, leaving the primary action below it on the
four compute pages, Live and Annotate. Changing to Sheet or Stage moves
the action into the command row.

## Train

[Training view](../src/frontend/iced/src/view/train.rs) ·
[Controls](../src/frontend/iced/site/pages/Train/) ·
[Plots](../src/frontend/iced/src/view/metrics.rs)

Choose the model and continuation mode before the dataset. Inspect
Training settings for epochs, batch and worker controls. The center
scroll area starts at (292, 100) and measures 877 × 1,000. With a saved
run, compare the displayed chart source with the active pass separately.

## Validate

[Validation view](../src/frontend/iced/src/view/validate.rs) ·
[Controls](../src/frontend/iced/site/pages/Validate/)

Check model, dataset and evaluation policy on the left. The results
area spans the 877 px work column. With retained samples, compare the
metrics and sample layers. Scrolling the table should leave inspection
controls reachable.

## Predict

[Prediction view](../src/frontend/iced/src/view/predict.rs) ·
[Controls](../src/frontend/iced/site/pages/Predict/)

Choose the source in setup. The waiting surface at (302, 110) measured
857 × 643. When a result appears, check scaling and annotation actions
below the image. Saving options belong with Output in the inspector.

## Export

[Export view](../src/frontend/iced/src/view/export.rs) ·
[Controls](../src/frontend/iced/site/pages/Export/)

Check model and output formats before precision and calibration. The
waiting area matches Predict. When toggling a format, verify its dependent
controls and confirm that the output destination remains accessible.

## Live

[Live view](../src/frontend/iced/src/view/live.rs) ·
[Region editor](../src/frontend/iced/src/view/live/crop_editor.rs) ·
[Classes](../src/frontend/iced/src/view/live/classes.rs)

Setup starts at (0, 52). Capture and model slots precede compute and
tracking. Scroll the 330 px inspector independently of the canvas.
While editing crops, compare the full source with each region's
coordinates. Check [review after Stop](gui-interaction.md#review-the-last-frame)
separately from active capture.

## Annotate

[Annotation view](../src/frontend/iced/src/view/annotation.rs) ·
[Tools](../src/frontend/iced/src/view/annotation/toolbar.rs) ·
[Properties](../src/frontend/iced/src/view/annotation/properties.rs)

The measured image area was 877 px square. Open or import an image,
select a tool and verify a mark against the displayed image after zooming.
Check object selection and properties separately from the saved document.
A [review](../src/frontend/iced/src/view/annotation/review.rs) also exposes
proposal decisions and sample publication.

## Explore

[Filters](../src/frontend/iced/src/view/explore/dataset.rs) ·
[Gallery](../src/frontend/iced/src/view/explore/gallery.rs) ·
[Detail](../src/frontend/iced/src/view/explore/detail.rs)

The gallery occupied (292, 143), 877 × 912. Filters and dataset details
scroll independently. After a resize or shuffle confirm that selection
follows the displayed tile. With a filmstrip, compare the featured image
and detail view after scrolling. Check [export](gui-interaction.md#export-visible-classes)
against the committed filtered order.

## Overlays

Open [Settings](../src/frontend/iced/src/view/settings.rs) and change the
layout without closing the dialog. Check the footer and focus at a short
height. Open a [file picker](../src/frontend/iced/src/view/file_dialog.rs)
and verify cancellation. [Status](../src/frontend/iced/src/view/status.rs)
must remain reachable over dialogs. Inspect the
[overlay stack](../src/frontend/iced/site/overlays/OverlayStack.studio.html)
if a covered element takes input.

## Capture index

Use the [Studio parity matrix](validation.md#studio-parity) for repeatable
comparisons. Keep captures under `build/validation/`.

| Question | Compare |
| --- | --- |
| Does the chosen layout persist? | Select it, close Settings and reopen. |
| Did the layout or scaling cause clipping? | Hold width fixed while changing scale, then test just above and below minimum width. |
| Did a drawer steal focus? | Compare Setup open and closed on the same page. |
| Did the image or data change? | Use the same saved chart, retained sample or held frame for both captures. |
