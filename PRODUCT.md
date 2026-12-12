# Product context

<!-- impeccable:product-schema 1 -->

## Platform

web

The shipping application is a Linux Wayland desktop application. Rust/Iced
renders its workspace inside the packaged Firefox host.

## Users and purpose

The working application supports preparing computer-vision datasets, editing
annotations, training and evaluating models, publishing deployment artifacts,
and tuning live capture and inference. These workflows share the interaction
and visual conventions of a desktop creative tool.

## Product authority

[CONTRACT.md](CONTRACT.md) owns product capabilities, system ownership and
behavioral guarantees. [GUI interaction](docs/gui-interaction.md) owns the
current workflow and interaction reference. [AGENTS.md](AGENTS.md) owns
repository execution and validation policy. The visual conventions are
documented in [DESIGN.md](DESIGN.md).

## Operating context

Long desktop sessions use real images, masks, model files, charts and live GPU
workspaces. Keep the actual work visible and make settings and actions easy to
scan. Support light and dark themes, user typography preferences, keyboard
operation, and the supported desktop widths.

## Confirmed design brief

The proofing studio uses warm light or ink-dark panels, deep blue selection,
compact aligned toolbars and inspectors. Images and charts come from the
actual working data. Settings use short numeric inputs, related controls in
grids and small groups alongside the workspace.

Annotate and Live use the available center height for the actual source.
Fit shows the full image at its native proportions. Their setup and inspector
panes scroll independently, with Save or Start/Stop reachable in setup.
Annotators can switch tools in setup and edit the selected object in the
inspector while keeping the same canvas. Live keeps its crop and display
controls below the video. Its timing card shows where the measured frame
budget went, whether screen timing was estimated and how far the displayed
image trails capture. Train keeps its dashboard in the center. Explore keeps
navigation and readiness visible as the gallery scrolls. Plain wheel scrolls
and Ctrl-wheel zooms a supported image or expanded chart. Users can adjust
the delay for hints or turn them off. [Workspace interaction](docs/gui-interaction.md)

## Evidence

Use the packaged application's native inspector as described in
[the GUI debugging skill](SKILL.md). Review screenshots together with measured
widget geometry and real input. Retained review artifacts belong under ignored
`build/validation/`.
