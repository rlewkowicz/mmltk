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

## Inspect a Studio state

To sample motion at a fixed elapsed time, launch with the inspector
and `MMLTK_STUDIO_ELAPSED_MS` from 0 to 60000. The optional
`MMLTK_STUDIO_FIXTURE` accepts `live` for a populated class catalog or
`preparing`, `busy` and `interrupted` for training states. For example,
to view Train during a sampled operation, use an idle workspace and run

```sh
MMLTK_GUI_INSPECT_PORT=2828 MMLTK_STUDIO_ELAPSED_MS=600 MMLTK_STUDIO_FIXTURE=busy ./mmltk --gui
```

These [inspection fixtures](../src/frontend/iced/src/gui_inspector/parity/fixture.rs)
install typed presentation observations. They start no camera or training
job. Regular controls still have their normal effects. Omit both variables
for ordinary inspection. In a sampled session a product query also returns
`studio`, including elapsed time, connection, pending operations, revisions
where available and a bounded effect history. Inspect its own `truncated`
flag. For independent packaged captures use [Studio parity](validation.md#studio-parity).

## Layout and input

Iced renders into a canvas. The diagnostic tree is an on-demand widget
**operation tree**, not a browser DOM or a duplicate application model. It
contains the IDs, parents, text, measured bounds, scroll offsets, clipping and
focus information exposed by Iced widgets. Private canvas primitives, colors,
fonts and widgets without operation callbacks are not synthesized. Input values
are omitted because the operation API does not distinguish password fields.
Inspect the screenshot, the [Studio component](studio.md) and its
[resolved styles](studio-css.md) alongside the Rust owner.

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

Open `navigation.settings` to inspect `settings.layouts` and the choices
`settings.layout.<key>`. The [layout key](studio.md#layout-document-grammar)
comes from the active site. Close with `settings.close`. Geometry changes on
selection. Use the [workspace atlas](../layout.md#shell-and-navigation) to
choose the scroll axis and pane. The example below assumes visible setup.
In Stage, click `workspace.setup.toggle` after opening Live, then
`workspace.setup.close` when finished. The drawer takes input over the work.

```sh
./mmltk --gui-inspect click --id navigation.settings
./mmltk --gui-inspect click --id settings.close
./mmltk --gui-inspect click --id navigation.live
./mmltk --gui-inspect scroll --id workflow.setup.scroll --dy -50000
./mmltk --gui-inspect type --id live.profile.name --text 'Scope capture'
./mmltk --gui-inspect highlight --id live.profile.name
./mmltk --gui-inspect highlight --id ''
```

To read a visible editor, use `copy-fields` with a JSON array of unique
input IDs. For example, with the Live profile name visible, run

```sh
./mmltk --gui-inspect copy-fields --ids '["live.profile.name"]'
```

The [client](../tools/diagnostics/gui_inspect.cpp) clicks each input,
rechecks focus and layout, then uses Ctrl+A and Ctrl+C to read its text.
This changes focus, selection and clipboard contents. Each field needs
a new clipboard write, even for identical values. The result maps IDs to
strings. Keep sensitive inputs out of this operation.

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
For viewport, canvas, device scale and revision alone, a script can use
`return await window.mmltkInspector.layout({nodes: false})`. This still
requires a completed Iced widget operation. It avoids converting individual
nodes into JavaScript objects, returning an empty `nodes` array when no
tree was requested. Use the default `layout()` for bounds, focus, IDs and
text. Concurrent callers share one promise. Any request for nodes or
product evidence upgrades that same pending operation for everyone.
Disconnects or timeouts reject the request and a later request can recover.
The page serializes script results before crossing the Firefox actor boundary.
Return JSON-compatible values.

A script can request `layout({products: true})` for product evidence.
Explore's `products.columns` records the current viewport request.
`products.slot` appears for a matching frame, dataset and viewport with a
ready visible preview. Its `index` is the first such compiled ID and `x`,
`y` are the center of its clipped preview in CSS pixels. Check `columns`
and `firstRow` against the intended view. `ready` means **all** reported
slots are ready. On the filmstrip, `featured` and `focusX`, `focusY`
identify the enlarged preview and its center. Hover can feature a
different sample from `index`.

After opening Detail, compare `products.selectedDataset` and
`products.selected` with the target. `completedBasic` identifies completed
Basic upscaling. Live and Annotation can supply drawn identities under
`products.live` and `products.annotation`. Keep dataset identities,
`slot.source`, `slot.presentation` and the Annotation epoch as decimal strings.
[Product observation](../src/frontend/iced/src/integration_control/probe.rs)

The [inspector bridge](../src/frontend/iced/src/gui_inspector.mjs) also
exposes `window.mmltkInspector.observeWorkspace` for scoped
[packaged performance measurements](validation.md#packaged-performance-comparisons).
The harness follows encoder passes, canvas color or resolve attachments,
workspace draws and queue submission. A submitted canvas mark identifies
the drawn product. Physical display timing still requires separate compositor
feedback. A package with only the layout endpoint cannot supply these
measurements.

## Preserving an operation tree

Start with a distinct prefix for each viewport, page and state. Keep the
original PNG, layout JSON and report together. A sidecar can present a
nested tree like the [workspace atlas](../layout.md#reading-the-evidence).
The inspector itself writes the flat array.

1. Require `captureStable` and check `truncated`. Keep incomplete records
   labeled separately. Record viewport, canvas, scale, device pixel ratio,
   theme, input state, active surface and scroll position.
2. Give each observation its array index and an empty child list. Append a
   null-parent node to the root list. Append every other node to the indexed
   parent's children in observation order. Reject invalid parents or cycles.
   Preserve all roots. A widget ID can appear on several operations.
3. Preserve anonymous nodes, nulls, strings, original parent indices and
   unclipped geometry. Keep full-precision numbers. Do not convert decimal
   identifier strings to floating point.
4. Check the round trip by placing each record back at its index, removing
   only the added index and children and comparing every field against the
   original array. Retain the top-level capture metadata.
5. Treat reports as private working data. File rows, device names and rendered
   images can include user data even though input text is omitted.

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

Capture the state of interest and inspect its PNG and layout report.
For a [layout edit](studio.md#add-a-workspace-layout), relaunch with the
inspector and `MMLTK_STUDIO_SITE`. Rebuild typed changes through
`./mmltk --build`. Compare captures at the same viewport, theme, layout,
scale and scroll position. Check clipping, alignment, spacing,
text overflow, focus visibility and whether busy/error states move controls.
For a long checkpoint filename, inspect the fitted title and its hover tooltip
in the PNG with Settings tooltips enabled and after the configured delay.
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
cases use the inspector for populated Live/Explore widths, [current-run
chart tiles](validation.md#training-chart-captures),
Settings in a short viewport and the actual Status Copy result. The mask case
keeps its `build/validation/gui-inspector.*` report. For repeatable saved
histories, inspect the [Studio reference](validation.md#studio-parity)
and its per-scene control tree. [Desktop geometry and capture locations](validation.md#packaged-wayland-acceptance) · [Clipboard case](validation.md#packaged-clipboard-access)
