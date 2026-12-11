# Project-provided GUI inspectors

Use this path when the repository supplies a GUI inspection skill or command for a canvas-rendered application (for example Iced), and the requested widgets are not browser DOM elements. Read the repository's inspection skill and command reference first. Preserve its execution, session, privacy, and artifact rules.

## Review method

For a canvas application, use the native-style design review in the current context, backed by actual screenshots, measured widget operations, and real interaction evidence. The DOM detector and injected browser overlay do not assess the canvas's controls and are not substitutes. This adapter replaces those DOM-only steps and their A/B sub-agent orchestration; it does not override repository delegation rules.

Report the method as `Method: canvas inspection (screenshots + measured widget tree + real input)`. Identify any source-only portions or unobserved states. Do not call an unavailable capture, an incomplete tree, or an empty DOM scan a clean review.

1. Attach to an existing inspector session. If unavailable, discover the configured endpoint before launching. A command that replaces the user's running GUI needs existing authorization or a concise confirmation explaining the replacement.
2. Capture the current route, viewport, UI scale, theme and scroll position before interacting. Record the state that needs restoration.
3. Review each requested workflow in idle and available populated states. An idle native workspace remains a functioning product surface: never infer that it is decorative, obsolete, or safe to remove from an empty screenshot.
4. Use current returned IDs and visible bounds for real clicks, typing, scrolling and keyboard actions. Inspect after interactions. Inputs run ordinary handlers and may persist settings or start work; avoid expensive jobs or document mutations merely to populate screenshots. Reuse available data and name coverage gaps.
5. Read screenshot pixels for typography, color, density and hierarchy; read measured bounds for alignment, clipping and target geometry. Operation trees may omit private canvas internals and input values.
6. Check snapshot stability and truncation. Re-capture an unstable state after a meaningful settling observation; avoid polling loops. Layout stability does not imply that a live image has stopped or that screenshots share frame identity.
7. Reproduce reported interaction failures and distinguish a dispatched action from its outcome. For Copy, verify the resulting text or a user-visible failure; a pressed button is not proof of clipboard success. Do not read unrelated clipboard data.
8. Restore changed presentation preferences and return to the original route where practical. Keep user-authorized GUI sessions running; remove temporary overlays and fixtures. Retain review evidence only in the repository's designated ignored artifact directory.

Use the critique rubric for design judgment. When the user has already requested an action plan, consolidate findings into that deliverable without an extra command-selection interview. Preserve all explicitly stated layout and behavior constraints.

## mmltk adapter

When `./mmltk` and the repository-root `SKILL.md` describe `mmltk-gui-debug`, read that skill and `docs/gui-inspection.md`. The repository files own command syntax; these are examples, not a parallel specification:

```sh
./mmltk --gui-inspect --help
./mmltk --gui-inspect layout
./mmltk --gui-inspect snapshot --out build/validation/ui-review/before
./mmltk --gui-inspect click --id navigation.settings
./mmltk --gui-inspect snapshot --out build/validation/ui-review/settings
./mmltk --gui-inspect click --id settings.close
```

The snapshot creates PNG, layout JSON and interactive HTML evidence. Open the PNG with the available image viewer. Use `script --script FILE` for bounded summaries of `window.mmltkInspector.layout()`, not to bypass product state ownership. Run diagnostics through the wrapper and query logs with `./mmltk --logs` before searching raw logs.

For a desktop comparison, save the original viewport and UI scale. Use `./mmltk --gui-inspect resize --width 1020 --height 800` and a wider size appropriate to the display. Record the returned dimensions after the compositor responds and restore the original viewport afterward. Compare the populated viewer, surrounding columns and reachable controls. Inspect focus and ancestor clipping after keyboard traversal, especially in a scrolled list or when a modal closes. [Repository viewport and input reference](../../../../docs/gui-inspection.md#layout-and-input)

The default endpoint is loopback port 2828; use the documented `--port` option for another endpoint. An authorized fresh launch uses `MMLTK_GUI_INSPECT_PORT=2828 ./mmltk --gui`; this replaces the checkout's GUI session.

Store critique reports under `build/validation/` when AGENTS.md requires it; do not create the normal `.impeccable/critique/` archive in that case. For an application-wide review, retain a coverage matrix naming workflow, state, capture, finding and source owner. Keep common widgets, styling and layout primitives shared while retaining each workflow's interaction and native domain ownership.
