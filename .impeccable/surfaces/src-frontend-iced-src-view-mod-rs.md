---
version: 1
slug: "src-frontend-iced-src-view-mod-rs"
primary_target: "src/frontend/iced/src/view/mod.rs"
related_targets: ["src/frontend/iced/src/fluent_theme.rs"]
---

# Working application redesign

Mode: Operate. Scope: the seven working pages, Settings, Status and shared controls.
Desktop widths start at 1020 logical pixels; native workspace proportions, content,
input ownership and all domain operations remain intact. Method: canvas inspection
(screenshots + measured widget tree + real input).

THESIS: Make the image, annotation or training chart the center of a precise
working environment, replacing stacked website cards with coherent tool panels.

OWN-WORLD: Proofing studio. Warm mineral light surfaces and ink-dark alternatives,
restrained blue selection, flat outlined panels, aligned controls and compact
semibold headings. Selection, ordinary actions and execution have distinct weight.

STORY: Choose a source, inspect the actual work, adjust the adjacent controls and
run or save explicitly. Selected tools stay legible and keyboard accessible.

FIRST VIEWPORT: A quiet navigation strip spans the top. Standard workflows use
19/62/19 columns. Explore retains its gallery proportions. Annotate and Live
give their center canvas the available height, fit the complete source at its
true proportions and keep surrounding controls stable. Their setup and
inspector scroll independently. Annotation tools sit in setup and each editor
keeps its primary action in a pinned setup footer. Live shows the video first
with its crop strip and display controls directly below. Train retains its
dashboard allocation. Plain wheel scrolls and Ctrl-wheel zooms eligible work.
Small Validate, Predict and Export settings groups live in the right inspector.
Numeric fields stay bounded; related values and augmentation groups share rows.

FORM: Print proofing, grounded candidate 5; seed:dff6ebcdedddc2ea. Code-led.
Direction confirmed by the user through the inline choice. Donated disciplines:
concourse alignment, J-card type rhythm, catalog image dominance, specimen type scale.

FINISH: Compare rendered geometry, input and source containment across supported
desktop sizes, both themes and larger typography. Record the visual system in
DESIGN.md and keep acceptance evidence with the checkout's validation artifacts.
