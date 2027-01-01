# Inspect a running workspace

[Handbook](README.md) · [Workspace atlas](layout.md) · [GUI debugging skill](../.agents/skills/mmltk-gui-debug/SKILL.md)

Try attaching to the current browser first.

```sh
./mmltk --gui-inspect layout
./mmltk --gui-inspect snapshot --out build/validation/gui/live
```

If the endpoint is off, **a new GUI launch replaces this checkout's running
application**. Start `MMLTK_GUI_INSPECT_PORT=2828 ./mmltk --gui` and attach
from another terminal. Append `--port N` for another loopback port. For missing
tools run `./mmltk --build-tools`. See `./mmltk --gui-inspect --help`.

Open `live.html` to match controls to `live.png`. In `live.layout.json`,
`captureStable` compares the viewport, nodes and interaction revision on
either side of the screenshot. Live pixels can still change. Use
`snapshot --device-pixels` to compare complete layouts including product
observations and capture at native resolution.

## Inspect a Studio state

In an idle workspace, freeze animation at 0–60000 ms. Use `live` for a
populated catalog or `preparing`, `busy` or `interrupted` for Train.

```sh
MMLTK_GUI_INSPECT_PORT=2828 MMLTK_STUDIO_ELAPSED_MS=600 MMLTK_STUDIO_FIXTURE=busy ./mmltk --gui
```

[Fixtures](../src/frontend/iced/src/gui_inspector/parity/fixture.rs) supply
presentation data. Interactions can still trigger real work. Omit the
fixture and time override for ordinary inspection. Use [Studio parity](validation.md#studio-parity)
to repeat a scene across builds.

## Layout and input

The inspector sees Iced's widget operation tree. The canvas also paints
text, icons and graphics outside that tree. Compare the screenshot with
the [template](studio.md) and [styles](studio-css.md).

| To check | Use |
| --- | --- |
| Logical layout | `bounds` after scroll offsets |
| Pointer position | `css` for viewport coordinates, `visible` for scroller clipping |
| Target by ID | Center of the visible area intersected with the viewport |
| Actual foreground | Screenshot, modal state and focus. Covered controls can still report bounds. |

Open the owning pane and recheck layout after changing it. In Stage, use
`workspace.setup.toggle` to reveal setup. These commands scroll to the top
and **replace** the Live profile name.

```sh
./mmltk --gui-inspect click --id navigation.live
./mmltk --gui-inspect scroll --id workflow.setup.scroll --dy -50000
./mmltk --gui-inspect type --id live.profile.name --text 'Scope capture'
./mmltk --gui-inspect highlight --id live.profile.name
./mmltk --gui-inspect highlight --id ''
```

Use `--x X --y Y` in CSS pixels for unnamed targets. Layout omits input
values. `copy-fields --ids '["live.profile.name"]'` focuses and copies each
visible field through the clipboard. Exclude sensitive fields.

### Gestures and scripts

Pass a JSON object with a WebDriver-style `actions` array to
`actions --actions FILE`. Use `snapshot --actions FILE` to hold input during
capture. For one wheel event, set `verifyWheel` to the expected Ctrl state
and include key presses and releases. Inspect pixels or scroll position
separately to verify the effect.

`script --script FILE` executes a JavaScript function body in the page.
Use a trusted file and return JSON-compatible data or a promise. For
example, `return window.mmltkInspector.layout({products: true})` includes
[drawn products](../src/frontend/iced/src/integration_control/probe.rs).

### Match controls to images

In Explore, check dataset, viewport, ready slots and selected index.
Filmstrip hover can change the featured preview independently. In Live
and Annotation match the drawn identity to the intended source. Keep
64-bit identities as decimal strings. A canvas submission shows what the
browser drew. [Compositor feedback](logging.md#physical-presentation-evidence)
establishes physical presentation.

## Preserving an operation tree

Keep PNG, JSON and HTML together under a unique prefix in ignored
`build/validation/`. These files can expose paths, devices and pairing
codes. Record viewport, theme, scale, scroll and foreground. Label captures
with `captureStable: false` or `truncated: true` as incomplete.

For a [nested tree](layout.md#reading-the-evidence), retain each array
index, append children to indexed parents in order and keep all null-parent
roots. Reject cycles and invalid indices. Round-trip to original order and
compare every field, including anonymous nodes and unclipped geometry.

## Visual review

```sh
./mmltk --gui-inspect resize --width 1020 --height 800
./mmltk --gui-inspect snapshot --out build/validation/gui/desktop-minimum
```

Record and restore the original size. Compare the **measured** viewport
after paint at minimum and wide widths. Hold layout, theme, scale and
scroll constant. Check clipping, overflow, focus, contrast, spacing,
busy states and error messages. Preview [layout edits](studio.md#add-a-workspace-layout)
with `MMLTK_STUDIO_SITE`. Rebuild typed changes with `./mmltk --build`.

### Train charts and readings

Select `train.profile.<key>` and check source, session path and saved
readings before starting work. Compare a chart and its matching readings
at the same completed epoch. Recheck [visibility and history](gui-interaction.md#plot-settings-and-history)
after changing pages, expanding a chart or hiding a series.

### Inspection components

[CLI](../tools/diagnostics/gui_inspect.cpp) → [loopback host](../src/frontend/iced/src/gui_inspector_host.sys.mjs)
→ [content actor](../src/frontend/iced/src/gui_inspector_actor.sys.mjs)
→ [bridge](../src/frontend/iced/src/gui_inspector.mjs)
→ [Iced traversal](../src/frontend/iced/src/gui_inspector.rs).
Use `./mmltk --test browser-app` for the bridge and
[packaged Wayland checks](validation.md#packaged-wayland-acceptance) for rendering.
