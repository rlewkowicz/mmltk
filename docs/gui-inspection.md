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

`bounds` are Iced logical coordinates after scroll translation; `css` and
`visible` are CSS viewport coordinates. All input commands target the visible
intersection of the requested control. Offscreen controls must be scrolled into
view first. Coordinate input also supports controls without IDs.

```sh
./mmltk --gui-inspect click --id navigation.status
./mmltk --gui-inspect click --id status.close
./mmltk --gui-inspect scroll --x 12 --y 250 --dy 400
./mmltk --gui-inspect type --id live.profile.name --text 'Scope capture'
./mmltk --gui-inspect highlight --id live.profile.name
./mmltk --gui-inspect highlight --id ''
```

Click, type and scroll synthesize trusted Gecko input, passing through normal
Iced input handling. Typing selects all and replaces the field.
`actions --actions FILE` accepts the WebDriver-shaped `actions` array for mouse,
key and wheel sources: move/down/up, key down/up, scroll and pause. Coordinates
use viewport or pointer origins; element origins and touch are unsupported.
Durations are bounded to 1000 ms per action. Actions settle through rendering
callbacks; the tool is for interaction inspection, not input latency measurement.
`script --script FILE` executes a JavaScript function body in the
application page and prints its return value as JSON. The page also exposes
`window.mmltkInspector.layout()` and `highlight(id)` as asynchronous functions.
Pending layout requests coalesce; disconnects/timeouts reject them and a later
request can recover.

## Visual review

Capture the state of interest, inspect its PNG and layout report, edit the owning
Rust/Iced component, then rebuild through `./mmltk --build`. Compare captures at
the same viewport, scale and scroll position. Check clipping, alignment, spacing,
text overflow, focus visibility and whether busy/error states move controls.
The report supplies evidence for critique; it does not infer contrast or font
metrics that Iced's operation API does not expose.

[Native client](../tools/diagnostics/gui_inspect.cpp) ·
[Iced traversal and bridge](../src/frontend/iced/src/gui_inspector.rs) ·
[Browser bridge](../src/frontend/iced/src/gui_inspector.mjs).
The [host](../src/frontend/iced/src/gui_inspector_host.sys.mjs) owns the bounded,
nonblocking loopback connection and compositor screenshots; its
[content actor](../src/frontend/iced/src/gui_inspector_actor.sys.mjs) owns input
and page-script execution. These modules load only when inspection is enabled.
The existing `browser-app` suite covers traversal/bridge lifetime, and the
`workspace-wayland` `live-screen-masks` case exercises the native client against
the packaged application, retaining a PNG/layout/HTML report under
`build/validation/gui-inspector.*`.
