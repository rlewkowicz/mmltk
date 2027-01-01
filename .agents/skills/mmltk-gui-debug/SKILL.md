---
name: mmltk-gui-debug
description: Inspect and debug the mmltk Iced GUI using the repository's GUI inspector, screenshots, measured widget tree, real input, and log queries. Use for reproducing interaction bugs, visual layout reviews, Live rendering issues, or choosing focused mmltk wrapper diagnostics and checks.
---

# Inspect and debug the mmltk GUI

Work from the checkout containing `./mmltk`. Follow [AGENTS.md](../../../AGENTS.md)
for wrapper execution and [CONTRACT.md](../../../docs/CONTRACT.md) for ownership. Use the
[inspector reference](../../../docs/gui-inspection.md) for commands and formats.

## Connect to the GUI

Attach to the running GUI first. The default port is **2828**. Append
`--port N` for another port.

```bash
./mmltk --gui-inspect --help
./mmltk --gui-inspect layout
```

An ordinary GUI has no inspector endpoint. The inspector never starts,
restarts or closes the app. A connection failure alone doesn't justify a
restart. **Launching `--gui` replaces this checkout's runtime session.**
If launching is in scope, enable the inspector at startup.

```bash
MMLTK_GUI_INSPECT_PORT=2828 ./mmltk --gui
```

Respect requests to keep the user's session running. Use a second terminal
for input and snapshots. [Bootstrap](../../../docs/build.md#native-tools-and-checkout-bootstrap)
a missing wrapper or refresh stale tools with `./mmltk --build-tools`.

## Inspect, interact, and capture

Find the control in the current tree. Save its starting state, perform
one interaction, then capture the result. Settings opens even when an
empty Status has no popup.

```bash
./mmltk --gui-inspect snapshot --out build/validation/gui/before
./mmltk --gui-inspect click --id navigation.settings
./mmltk --gui-inspect snapshot --out build/validation/gui/settings
./mmltk --gui-inspect click --id settings.close
```

Keep each **`.png`**, **`.layout.json`** and **`.html`** together under a
distinct prefix in ignored `build/validation/`. View the PNG and use the
HTML report to search IDs or text and highlight bounds. Treat visible
paths, images and pairing codes as private.

| Observation in the Iced [operation tree](../../../docs/gui-inspection.md#layout-and-input) | What to check |
| --- | --- |
| `nodes` | Parent index, kind, ID, text, scroll and focus. Preserve duplicate observations. Use the PNG and component source for canvas details, fonts and colors. |
| `bounds`, `css`, `visible` | Scrolled Iced logical coordinates, CSS viewport pixels and clipped CSS pixels respectively. Scroll a null intersection into view before clicking by ID. Check for a covering modal or folded parent. |
| `truncated`, `captureStable` | A truncated tree is incomplete. Stability compares layout and interaction around a PNG. Live capture can advance between observations. |

`click`, `scroll` and `type` take `--id CONTROL` or `--x X --y Y` in CSS
viewport pixels. `type` replaces the field by keyboard. Handlers can
persist state or start work. Editor values are omitted from the tree.
[Copy fields](../../../docs/gui-inspection.md#layout-and-input) only when changing
focus and clipboard contents is appropriate.

On Live, open Stage's **Setup** with `workspace.setup.toggle` if closed.
Scroll the setup pane to the top and check the name draft is visible before
replacing it. This edits a [Live setup name](../../../docs/live-samples.md#live-profiles).

```bash
./mmltk --gui-inspect scroll --id workflow.setup.scroll --dy -50000
./mmltk --gui-inspect type --id live.profile.name --text 'Scope capture'
./mmltk --gui-inspect highlight --id live.profile.name
./mmltk --gui-inspect highlight --id ''
```

For a width comparison, record `viewport` and `scale`, then use
`./mmltk --gui-inspect resize --width 1020 --height 800`. Compare the
viewer, panes and controls at the measured CSS size. Use Tab and Shift+Tab
through nested lists, checking focus and visible bounds. Restore the
original size. See [visual review](../../../docs/gui-inspection.md#visual-review).

For programmatic inspection, pass `script` a JavaScript function body.
The client prints the JSON result and can await a Promise.

```bash
mkdir -p build/validation/gui
cat > build/validation/gui/visible-controls.js <<'JS'
return window.mmltkInspector.layout().then(layout =>
  layout.nodes
    .filter(node => node.id && node.visible)
    .map(node => ({id: node.id, kind: node.kind, visible: node.visible}))
);
JS
./mmltk --gui-inspect script --script build/validation/gui/visible-controls.js
```

For drags or combined input, give `actions --actions FILE` a JSON object
with an `actions` array of pointer, key or wheel sources. Check [gesture
limits and trusted Ctrl-wheel verification](../../../docs/gui-inspection.md#layout-and-input).
Reproduce behavior through ordinary controls. Inspector input waits for
rendering callbacks, so measure capture and inference separately.

## Map a workspace

Use the [layout atlas](../../../docs/layout.md) to choose the page, control and associated
scroll pane. Record the initial destination, size and preferences. With a
settled session, click each of `navigation.train`, `navigation.validate`,
`navigation.predict`, `navigation.export`, `navigation.live`,
`navigation.annotate` and `navigation.explore`. Verify the destination
by its page controls. Capture a separate prefix per tab and state. At narrow
widths reveal clipped tabs with `navigation.scroll`. Use `--dx` in Dock
and Stage. Sheet uses `--dy` for the rail. A wide body has a separate
`application.horizontal.scroll`.

For a layout comparison, open `navigation.settings`, choose
`settings.layout.dock`, `settings.layout.sheet` or `settings.layout.stage`
and close with `settings.close`. Recheck geometry after each choice.
On Stage, inspect setup and the uncovered work separately. For Explore,
use the [product probe](../../../docs/gui-inspection.md#layout-and-input) to locate
a ready preview before clicking. Filmstrip and feature have distinct points.

For [learning profiles](../../../docs/rfdetr-workflows.md#learning-profiles), find
`train.profile.<key>` or `annotate.profile.<key>` in the tree. After selection,
verify `<page>.profile.details.<key>` and the displayed preset, sizes and
ordered classes. For a numbered Live sample inspect `live.samples.profile.<number>`.
On Train, check the checkpoint and chart source before starting any job.

Record **Current run** or **Saved history**, trajectory, aspect and page.
Compare [workflow and Studio captures](../../../docs/validation.md#training-chart-captures)
with [Train measurements](../../../docs/layout.md#train). Match each chart to
[Latest readings](../../../docs/gui-inspection.md#train-charts-and-readings).
Expand Loss with
`train.metrics.expand.Loss` and return with `train.metrics.back`.
Resolve `plot.area.`, `plot.legend.`, `plot.series.` and `plot.help.`
prefixes in the current tree. The full series list appears when the legend
is open. Use the plot area for pointer input and curve measurements.

Inspect `navigation.system_info` and `navigation.settings` separately.
Both use `settings.close`. Opening System Info does not require changing
the host. Restore the initial destination, size and preferences after the
walkthrough. Record any persistent side effects. The
[tree export procedure](../../../docs/gui-inspection.md#preserving-an-operation-tree)
keeps all roots, duplicate observations and original bounds.

## Investigate what the screenshot shows

Match viewport, UI scale, scroll and workflow. Check alignment, clipping,
overflow, focus, disabled states and movement during busy or error states.
Trace the [Studio template](../../../docs/studio.md) and [styles](../../../docs/studio-css.md)
to the [owning Iced component](../../../docs/architecture.md). Check [GUI behavior](../../../docs/gui-interaction.md)
against native facts in the generated bindings. Use [Studio parity](../../../docs/validation.md#studio-parity)
for repeated captures and [fixed-time inspection](../../../docs/gui-inspection.md#inspect-a-studio-state)
for motion. `window.mmltkInspector.layout({nodes: false})` returns canvas
metadata. Use the full tree for geometry.

For Live mask flicker, separate captured pixels, overlays and controls.
A PNG shows one state. Join source, frame and policy evidence in logs
to check ordering. For **Hold frame**, compare the requested revision
with [available offers](../../../docs/logging.md#live-measurement-records).
**Hold and annotate** selects the next eligible analysis.
If layout times out, retry after the interaction settles. Investigate
repeated failures with inspector and browser evidence.

## Capture and query logs

For a diagnostic launch, enable only the sinks needed.

```bash
MMLTK_GUI_INSPECT_PORT=2828 \
MMLTK_GUI_TRACE_FILE=.mmltk-data/logs/gui-trace.jsonl \
MMLTK_FIREFOX_LOG_FILE=.mmltk-data/logs/firefox.log \
./mmltk --gui
```

Native traces and Firefox output use separate files. Enable pixel tracing
only when needed with `MMLTK_GUI_PIXEL_TRACE=1` and a trace path. Query
with `--logs` before raw searches.

```bash
./mmltk --logs --help
./mmltk --logs .mmltk-data/logs --triage
./mmltk --logs .mmltk-data/logs --error 'Live capture session failed to start' --limit 30
./mmltk --logs .mmltk-data/logs/gui-trace.jsonl \
  -q '@event:live' --tail --limit 30 --format timeline
./mmltk --logs .mmltk-data/logs/firefox.log \
  -q '"gui.inspector"' --format jsonl --no-auto-correlate --limit 30
```

Quote the whole query. Use `=` for exact matching, `:` for substrings
and `AND`, `OR`, `NOT` for logic. Combine `--tail` and `--limit` for recent
matches. Timeline can add correlated records. `--no-auto-correlate` keeps
exact matches. JSONL retains full structured evidence. Select one capture
at a time because IDs can repeat. With no path, queries start at
`build/validation`. [Logging and provenance](../../../docs/logging.md)

## Useful wrapper commands and focused checks

| Command | Use |
| --- | --- |
| `./mmltk --build` | Build/package the optimized Release application |
| `./mmltk --build-gui` | Format and check Iced, rebuilding only its browser bundle |
| `./mmltk --build-tools` | Rebuild/publish the native wrapper and inspection tools |
| `./mmltk --test list` | Discover suites and selection options |
| `./mmltk --diagnose-processes` | Inspect this checkout's wrapper-container processes |
| `./mmltk --diagnose-processes test --follow-log` | [Follow the active test container](../../../docs/commands.md#process-snapshots) and read the test summary for results |
| `./mmltk --diagnose-gpu-environment runtime` | Inspect the existing runtime image's GPU/library environment |
| `./mmltk --tidy --rust-only` | Format the Rust packages for Iced, Studio and Phone |
| `./mmltk --tidy --file src/backend/media/live/drawing/live_compositor.cpp` | Focus native formatting/analysis on an affected source |
| `./mmltk --tidy-tools --file tools/diagnostics/gui_inspect.cpp` | Focus formatting/analysis on the inspector client |

Use `--rust-only` for Rust [formatting](../../../docs/validation.md#formatting-and-static-analysis).
Native `--tidy --file` accepts native files only. Run build, test and tidy
sequentially. On failure, check the printed `build/logs/` transcript.

After GUI changes, build and relaunch before rendered acceptance. Choose
focused checks for the changed behavior. Follow [plan validation](../../../AGENTS.md#final-validation-workflow)
when executing an action plan.

```bash
./mmltk --test browser-app -- --rust-package mmltk-studio-compiler
./mmltk --test browser-app -- --js-test-name-pattern 'GUI inspector'
./mmltk --test browser-app -- --rust-package mmltk-browser-app --lib -- gui_inspector::tests
./mmltk --test rfdetr --executable mmltk_backend_imaging_raster_tests -- '[raster][assist]'
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c live-screen-masks
```

The last command runs the unattended NVIDIA Wayland monitor fixture for
Live masks, inspector input and snapshots. Check
`build/validation/gui-inspector.{png,layout.json,html}` alongside
[desktop-width captures](../../../docs/validation.md#responsive-workspace-captures).
For signed crops and the Live, Train and Annotate profile controls, select
`-c live-screen-refused` on the same workflow test.
[Status Copy](../../../docs/validation.md#packaged-clipboard-access) checks pasted
text plus visible and accessible feedback. Query the resulting evidence.

```bash
./mmltk --logs --family latest-wayland-test --triage
./mmltk --logs --family latest-wayland-test --errors --format timeline --limit 40
```

Retain passing results and retry failed or affected cases through their
owning suites. Use the [section selectors](../../../docs/validation.md#focused-wayland-sections)
to keep a crop and resolution pair together. For timing, distinguish inspector
setup from [measurement windows](../../../docs/validation.md#packaged-performance-comparisons)
and use [publication traces](../../../docs/logging.md#wayland-publication-timing) only for
diagnosis. A new `--test all`, even filtered, replaces earlier tests owned by
this checkout. See [commands](../../../docs/commands.md) for path translation and
runtime admission and [build](../../../docs/build.md) for generated files.
