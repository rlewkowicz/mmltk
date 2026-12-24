---
name: mmltk-gui-debug
description: Inspect and debug the mmltk Iced GUI using the repository's GUI inspector, screenshots, measured widget tree, real input, and log queries. Use for reproducing interaction bugs, visual layout reviews, Live rendering issues, or choosing focused mmltk wrapper diagnostics and checks.
---

# Inspect and debug the mmltk GUI

Work from the checkout containing `./mmltk`. Read [AGENTS.md](AGENTS.md)
for execution policy and [CONTRACT.md](CONTRACT.md) for ownership.
The wrapper owns container execution; use it instead of host toolchains or
direct Docker commands. This skill is a working recipe; the linked wiki pages
own detailed command and format reference.

## Connect to the GUI

Reuse an existing inspector-enabled session. The default port is **2828**;
append `--port N` to inspector commands for another port.

```bash
./mmltk --gui-inspect --help
./mmltk --gui-inspect layout
```

Inspection must be enabled at GUI startup. When launching the GUI is within
the task's scope, use:

```bash
MMLTK_GUI_INSPECT_PORT=2828 ./mmltk --gui
```

`--gui` replaces the current runtime session; it is not an attach command.
Respect any instruction to leave the user's GUI running. `--gui-inspect`
attaches without launching, restarting, or closing the app. A connection
failure alone is not a reason to restart it. An ordinary launch has no inspector
endpoint. Rebuild missing/stale native tools with `./mmltk --build-tools`;
changes to the packaged app require `./mmltk --build`.

## Inspect, interact, and capture

Start with the current layout, identify the relevant control, perform one
interaction, then inspect its resulting layout and screenshot. Use IDs returned
by the current tree rather than guessing coordinates or stale IDs.

```bash
./mmltk --gui-inspect snapshot --out build/validation/gui/before
./mmltk --gui-inspect click --id navigation.settings
./mmltk --gui-inspect snapshot --out build/validation/gui/settings
./mmltk --gui-inspect click --id settings.close
```

Each snapshot writes **`.png`**, **`.layout.json`**, and **`.html`**. View the PNG
with the available image viewer. Open the HTML report to search IDs/text and
highlight measured bounds over the image. Keep captures under ignored
`build/validation/`, using distinct prefixes for before/after evidence.

The Iced UI is a canvas. `layout` exposes its on-demand **widget operation tree**,
not a DOM containing every painted object:

- `nodes` include parent indices, kind, optional ID/text, bounds, scroll and
  focus facts. Multiple observations may share a widget ID.
- `bounds` use Iced logical coordinates with scroll translation applied;
  `css` and `visible` use CSS viewport pixels. `visible` is the clipped
  intersection; a null intersection cannot be clicked by ID.
- Layout omits input values. [Copy visible fields](docs/gui-inspection.md#layout-and-input)
  only when focus and clipboard changes are appropriate. For canvas internals,
  fonts and colors use the PNG and the owning component.
- `truncated: true` means the tree is incomplete. `captureStable: true` means
  layout/interaction state matched around the screenshot; it does **not** mean
  a Live capture stopped or both observations refer to the same video frame.

On Live, open `workspace.setup.toggle` first if Stage's **Setup** drawer
is closed. Scroll the setup pane to the top to reach Profiles. Check the
visible bounds of the name draft before replacing it and highlighting it.

```bash
./mmltk --gui-inspect scroll --id workflow.setup.scroll --dy -50000
./mmltk --gui-inspect type --id live.profile.name --text 'Scope capture'
./mmltk --gui-inspect highlight --id live.profile.name
./mmltk --gui-inspect highlight --id ''
```

`click`, `scroll`, and `type` accept `--id CONTROL` or `--x X --y Y`.
Coordinates are **CSS viewport pixels**, not physical monitor pixels.
Scroll over the intended scrollable panel; `--dx` supports horizontal movement.
Offscreen controls must be scrolled into view before targeting their IDs.
`type` selects all and replaces the field through keyboard events. These are
real UI interactions: normal handlers, persistence and operation admission apply.
An empty Status control deliberately has no popup; Settings is a useful
unconditional control for checking input delivery.

For a desktop-width comparison, save the initial `viewport` and `scale` from
`layout`, then use `./mmltk --gui-inspect resize --width 1020 --height 800`.
Use its measured CSS dimensions for the next snapshot. Compare the viewer,
column proportions and control visibility, then restore the original dimensions.
Use Tab or Shift+Tab through nested lists and inspect both focus and visible
bounds. A zero-height disclosure or a control under a modal can appear in a
layout report while the foreground owns input. [Viewport and input reference](docs/gui-inspection.md#layout-and-input)

For programmatic inspection, `script` takes a file containing a JavaScript
**function body**, whose return value is printed as JSON. It can return a Promise:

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

For drags or combined input, `actions --actions FILE` accepts a JSON object with
an `actions` array of pointer, key or wheel sources. Supported actions and limits
are in [GUI inspection](docs/gui-inspection.md#layout-and-input), including
how to check a trusted Ctrl-wheel gesture or match a drawn product to a control.
Use normal controls to reproduce product behavior, not scripts that bypass the
application's state ownership. The inspector is for diagnosis, not measuring
capture/inference latency; its input commands wait for rendering callbacks.

## Map a workspace

Use the [layout atlas](layout.md) to choose the page, control and associated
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
use the [product probe](docs/gui-inspection.md#layout-and-input) to locate
a ready preview before clicking. Filmstrip and feature have distinct points.

For Train, record **Current run** or **Saved history**, the selected
trajectory, aspect and page. Compare the [workflow and Studio captures](docs/validation.md#training-chart-captures)
with the [Train measurements](layout.md#train). Expand Loss with
`train.metrics.expand.Loss` and return with `train.metrics.back`.
Resolve `plot.area.`, `plot.legend.`, `plot.series.` and `plot.help.`
prefixes in the current tree. The full series list appears when the legend
is open. Use the plot area for pointer input and curve measurements.

Inspect `navigation.system_info` and `navigation.settings` separately.
Both use `settings.close`. Opening System Info does not require changing
the host. Restore the initial destination, size and preferences after the
walkthrough. Record any persistent side effects. The
[tree export procedure](docs/gui-inspection.md#preserving-an-operation-tree)
keeps all roots, duplicate observations and original bounds.

## Investigate what the screenshot shows

Keep viewport, UI scale, scroll and selected workflow comparable between
captures. Check alignment, clipping, text overflow, focus, disabled states and
whether busy/error states move controls. Trace the [Studio template](docs/studio.md)
and [styles](docs/studio-css.md) into the owning Rust/Iced component. Native
domain facts come from generated bindings. Rebuild the package and relaunch
after an edit. Use [Studio parity](docs/validation.md#studio-parity) for
repeatable captures and [fixed-time inspection](docs/gui-inspection.md#inspect-a-studio-state)
for motion. A script can use `window.mmltkInspector.layout({nodes: false})` for canvas
metadata. Request the [full operation tree](docs/gui-inspection.md#layout-and-input)
for control geometry.
The ownership references are [GUI interaction](docs/gui-interaction.md)
and [source guide](docs/architecture.md).

For Live mask flicker, distinguish captured pixels from semantic overlays and
changing controls. A PNG proves one rendered state, not frame-to-frame ordering.
Join frame/source/policy evidence in logs to test ordering or stale-mask claims.
For **Hold frame**, compare the requested revision with the available
[Live offers](docs/logging.md#live-measurement-records). **Hold and annotate**
selects the next eligible analysis instead.
If layout times out, retry after the interaction settles; repeated failures need
inspector/browser evidence rather than a polling loop or automatic GUI restart.

## Capture and query logs

When starting a diagnostic session, enable only the sinks needed:

```bash
MMLTK_GUI_INSPECT_PORT=2828 \
MMLTK_GUI_TRACE_FILE=.mmltk-data/logs/gui-trace.jsonl \
MMLTK_FIREFOX_LOG_FILE=.mmltk-data/logs/firefox.log \
./mmltk --gui
```

The native GUI trace and Firefox output are separate. Pixel tracing is an
additional opt-in (`MMLTK_GUI_PIXEL_TRACE=1` with a trace path); use it only when
pixel evidence is needed. Ordinary operation leaves these diagnostics off.
Use the query tool before raw log searches:

```bash
./mmltk --logs --help
./mmltk --logs .mmltk-data/logs --triage
./mmltk --logs .mmltk-data/logs --error 'Live capture session failed to start' --limit 30
./mmltk --logs .mmltk-data/logs/gui-trace.jsonl \
  -q '@event:live' --tail --limit 30 --format timeline
./mmltk --logs .mmltk-data/logs/firefox.log \
  -q '"gui.inspector"' --format jsonl --no-auto-correlate --limit 30
```

Quote the full query for the shell. `=` is exact comparison, `:` is substring,
and `AND`, `OR`, `NOT` compose filters. `--tail` selects recent matches;
`--limit` bounds output. Timeline output can correlate related records;
`--no-auto-correlate` keeps exact matches. JSONL retains full structured evidence.
Use one capture at a time: repeated IDs across sessions do not establish identity.
No-path queries default to **`build/validation`**, not `.mmltk-data/logs`.
See [logging](docs/logging.md) for provenance, correlation and fatal reports.

## Useful wrapper commands and focused checks

| Command | Use |
| --- | --- |
| `./mmltk --build` | Build/package the optimized Release application |
| `./mmltk --build-gui` | Format/check Iced and build its browser bundle; this alone does not package a new runtime image |
| `./mmltk --build-tools` | Rebuild/publish the native wrapper and inspection tools |
| `./mmltk --test list` | Discover suites and selection options |
| `./mmltk --diagnose-processes` | Inspect this checkout's wrapper-container processes |
| `./mmltk --diagnose-gpu-environment runtime` | Inspect the existing runtime image's GPU/library environment |
| `./mmltk --tidy --rust-only` | Format the Iced application and Studio compiler Rust packages |
| `./mmltk --tidy --file src/backend/media/live/live_compositor.cpp` | Focus native formatting/analysis on an affected source |
| `./mmltk --tidy-tools --file tools/diagnostics/gui_inspect.cpp` | Focus formatting/analysis on the inspector client |

Native `--tidy --file` does not accept Rust files. Use `--rust-only` for
formatting; see [validation](docs/validation.md#formatting-and-static-analysis).
Build/test/tidy share checkout admission; run them sequentially. Read the
printed `build/logs/` transcript path when an operation fails.

For GUI changes, build the product before rendered acceptance. These are
focused selections, not a replacement for an active action plan's validation:

```bash
./mmltk --test browser-app -- --rust-package mmltk-studio-compiler
./mmltk --test browser-app -- --js-test-name-pattern 'GUI inspector'
./mmltk --test browser-app -- --rust-package mmltk-browser-app --lib -- gui_inspector::tests
./mmltk --test rfdetr --executable mmltk_backend_imaging_raster_tests -- '[raster][assist]'
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c live-screen-masks
```

The last command uses an unattended NVIDIA Wayland monitor fixture and checks
Live masks plus actual inspector input/snapshots. It retains
`build/validation/gui-inspector.{png,layout.json,html}` and desktop-width
captures. Inspect the relevant PNG with its measured layout. For a Status
Copy issue, the [packaged clipboard case](docs/validation.md#packaged-clipboard-access)
checks the exact pasted text and the visible and accessible button feedback.
Query the associated evidence with:

```bash
./mmltk --logs --family latest-wayland-test --triage
./mmltk --logs --family latest-wayland-test --errors --format timeline --limit 40
```

Retain passing results and retry failed or affected cases through their
owning suites. Use the [section selectors](docs/validation.md#focused-wayland-sections)
to keep a crop and resolution pair together. For timing, distinguish inspector
setup from [measurement windows](docs/validation.md#packaged-performance-comparisons)
and [trace publications](docs/logging.md#wayland-publication-timing) only for diagnosis. A new `--test all`, even filtered, replaces earlier test runs owned by
the checkout. For other commands, path translation and runtime admission, use
the [command reference](docs/commands.md); for bootstrap and generated
artifact locations, use [build reference](docs/build.md).
