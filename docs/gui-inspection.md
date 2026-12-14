# GUI inspection

[Wiki index](README.md) · [Commands](commands.md) · [GUI architecture](gui-interaction.md)

The repository-local [GUI debugging skill](../SKILL.md)
combines this inspector with a practical interaction, visual review and log-query workflow.

Enable the local inspector when starting the packaged GUI:

```sh
MMLTK_GUI_INSPECT_PORT=2828 ./mmltk --gui
./mmltk --gui-inspect layout
./mmltk --gui-inspect snapshot --out build/validation/gui/live
```

The snapshot writes `live.png`, `live.layout.json` and `live.html`. Open the HTML
report to search control IDs/text and highlight each observation against the
image. `captureStable` compares the layout and UI interaction revision on either
side of the screenshot. A changing Live image can have a stable control layout;
this flag does not assert that the two layout requests sampled the same capture.

The tool runs in the existing development container through `./mmltk`, connects
only to loopback, and uses the packaged browser's opt-in inspector bridge. It never starts,
restarts or closes the GUI. Use `--port` for a nondefault port. A normal launch
does not enable the endpoint or collect inspection data. Relative file paths
are rooted at the checkout inside the tool container. Build missing/stale tools
with `./mmltk --build-tools`.

## Layout and input

Iced renders into a canvas. The diagnostic tree is an on-demand widget
**operation tree**, not a browser DOM or a duplicate application model. It
contains the IDs, parents, text, measured bounds, scroll offsets, clipping and
focus information exposed by Iced widgets. Private canvas primitives, colors,
fonts and widgets without operation callbacks are not synthesized. Input values
are omitted because the operation API does not distinguish password fields.
Inspect the screenshot and the owning Rust component for styling details.

Each text observation retains up to 4096 characters of the widget's source
text, including characters hidden by an ellipsis. An icon button can expose
an `accessible_name` node with its action name even when tooltips are off.
Use the screenshot to see what was actually painted. At 20,000 nodes the
traversal sets `truncated` if more nodes remain. `bounds` are Iced logical
coordinates after ancestor scroll offsets. `css` maps those bounds into CSS
pixels. `visible` additionally clips to the enclosing scrollers.
Input by ID targets the center of the intersection with
the actual viewport. A collapsed disclosure can expose a zero-height layout
boundary. Covered page and modal controls can also report geometry, while
only the foreground surface accepts input. Scroll the owning list or pane to
reach an offscreen row. Coordinate input also supports controls without IDs.

```sh
./mmltk --gui-inspect click --id navigation.settings
./mmltk --gui-inspect click --id settings.close
./mmltk --gui-inspect click --id navigation.live
./mmltk --gui-inspect scroll --id workflow.setup.scroll --dy -50000
./mmltk --gui-inspect type --id live.profile.name --text 'Scope capture'
./mmltk --gui-inspect highlight --id live.profile.name
./mmltk --gui-inspect highlight --id ''
```

Click, type and scroll synthesize trusted Gecko input, passing through normal
Iced input handling. Typing selects all and replaces the field.
`actions --actions FILE` accepts the WebDriver-shaped `actions` array for mouse,
key and wheel sources: move/down/up, key down/up, scroll and pause. Coordinates
use viewport or pointer origins; element origins and touch are unsupported.
Durations are bounded to 1000 ms per action. For a single wheel gesture, the
file can also set `"verifyWheel": true` for Ctrl or `false` for plain wheel.
Include the actual key press and release in the action sequence. The actor
checks that one trusted wheel event carried the requested modifier and that
the browser viewport, device-pixel ratio and page scale stayed stable. Actions
settle through rendering callbacks. Use the resulting pixels or scroll offset
to identify what the application did with the gesture.
`script --script FILE` executes a JavaScript function body in the
application page and prints its return value as JSON. The page also exposes
`window.mmltkInspector.layout()` and `highlight(id)` as asynchronous functions.
Pending layout requests coalesce. Disconnects or timeouts reject them and a
later request can recover. A script can request `layout({products: true})`
for product evidence alongside the tree. When matching draw observations are
available, `products.slot` identifies a visible Explore tile and its CSS click
coordinates, `selectedDataset` and `selected` identify the paired detail, and
`completedBasic` identifies a completed Basic upscale. Live and Annotation
can supply drawn identities under `products.live` and `products.annotation`.
Dataset identities and the Annotation document epoch are decimal strings.
[Product observation](../src/frontend/iced/src/integration_control/probe.rs)

The [inspector bridge](../src/frontend/iced/src/gui_inspector.mjs) also
exposes `window.mmltkInspector.observeWorkspace` for scoped
[packaged performance measurements](validation.md#packaged-performance-comparisons).
The harness follows encoder passes, canvas color or resolve attachments,
workspace draws and queue submission. A submitted canvas mark identifies
the drawn product. Physical display timing still requires separate compositor
feedback. A package with only the layout endpoint cannot supply these
measurements.

## Visual review

```sh
./mmltk --gui-inspect resize --width 1020 --height 800
./mmltk --gui-inspect snapshot --out build/validation/gui/desktop-minimum
```

`resize` requests a content viewport in CSS pixels and prints the measured
width and height after painting. Each dimension accepts 1–8192 pixels, up to
16,777,216 pixels total. The compositor can limit the request. Record
the original viewport and use the returned extent, UI `scale` and `canvas`
bounds to compare logical widths. Check the full viewer as well as its
surrounding controls at the desktop minimum and on a wide display. Restore
the original viewport after the comparison.

Capture the state of interest, inspect its PNG and layout report, edit the owning
Rust/Iced component, then rebuild through `./mmltk --build`. Compare captures at
the same viewport, scale and scroll position. Check clipping, alignment, spacing,
text overflow, focus visibility and whether busy/error states move controls.
For a long checkpoint filename, inspect the fitted title and its hover tooltip
in the PNG with Appearance tooltips enabled and after the configured delay.
Compare the pasted text with the selected filename to verify the
clipboard result. Use the rendered image to assess contrast and typography,
and a screen reader to check spoken announcements.

[Native client](../tools/diagnostics/gui_inspect.cpp) ·
[Iced traversal and bridge](../src/frontend/iced/src/gui_inspector.rs) ·
[Browser bridge](../src/frontend/iced/src/gui_inspector.mjs).
The [host](../src/frontend/iced/src/gui_inspector_host.sys.mjs) owns the bounded,
nonblocking loopback connection and compositor screenshots; its
[content actor](../src/frontend/iced/src/gui_inspector_actor.sys.mjs) owns input
and page-script execution. These modules load only when inspection is enabled.
The `browser-app` suite covers traversal and bridge lifetime. Packaged Wayland
cases use the inspector for populated Live/Explore widths, chart tiles,
Settings in a short viewport and the actual Status Copy result. The mask case
keeps its `build/validation/gui-inspector.*` report. [Desktop geometry and capture locations](validation.md#packaged-wayland-acceptance) · [Clipboard case](validation.md#packaged-clipboard-access)
