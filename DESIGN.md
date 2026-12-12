---
name: mmltk proofing studio
description: The shared visual system for the Linux desktop application.
colors:
  surface-light: "#F8F8F5"
  shell-light: "#E9EAE6"
  ink-light: "#24313D"
  selection-light: "#DDE8EE"
  primary-light: "#35668C"
  surface-dark: "#202A34"
  shell-dark: "#171E26"
  ink-dark: "#E4E9ED"
  selection-dark: "#293F53"
  primary-dark: "#386A91"
---

# Design system

## Overview

The proofing studio keeps the source image, annotation or chart at the center of
the work. Flat panels surround it with controls for the current task. Use
short headings, aligned fields and stable space for frequently used actions.

## Colors

Warm mineral surfaces in light mode and blue-black surfaces in dark mode give
the image a quiet surround. Selected tools use a blue tint, accent-colored ink
and a continuous outline. A filled blue button marks the execution action.
Stop, preparation and success use their respective status colors. Both themes
reserve a neutral outline for a disabled execution action.

## Typography

The application loads Inter and uses its semibold weight for panel and section
headings. The default body size is 14 logical pixels. The standard secondary
size is 12. Wrap explanatory labels at their available width. A fitted model
name or status line keeps its complete source text for the tooltip and copy menu.

## Layout

Setup, work and inspection form the three desktop columns. The standard split
is 19%, 62%, 19% from the supported minimum width of 1020 logical pixels.
Explore retains its gallery proportions. In Annotate and Live, give the center
the available height and fit the full source at its own proportions. Keep the
setup footer pinned and let each side pane scroll. Reserve the Annotation
toolbar footprint as tools change. In Live, keep the crop strip directly below
the video and the display controls below the strip. Use 10 pixels of card padding, 6
between related controls and 4 between field labels and their controls.
Numeric inputs use up to 112 pixels. The tallest wrapped label in a grid row
sets a common input baseline.

## Elevation & Depth

The shell, panel fill and outline establish ordinary depth. Card titles use two
one-pixel strokes around the heading surface. The workspace
surround is dark in both themes. Modal surfaces use a soft shadow. Tooltips
have a nearly opaque panel fill and fully opaque text so a small label remains
legible over either theme and over images.

## Shapes

Ordinary controls use a four-pixel corner radius. Paired augmentation groups
have a neutral vertical divider centered in their gap. It occupies three
quarters of the pair's height and tapers from three pixels wide at the middle
to one at either end. Stacked groups use their normal vertical spacing.

## Components

- Text buttons have a minimum height of 32 logical pixels and grow with
  wrapped text. Enabled buttons distinguish hover, press and keyboard focus.
- Tool buttons place a 20-pixel line drawing in a target of at least 36
  pixels. Their tooltip names the action and its assigned shortcut. Keyboard
  focus and hover expose the same label after the configured delay. The
  overlay passes through pointer input. Keep a readable name for each icon
  action independently of tooltip visibility.
- The model card groups presets by the native task of each model. The catalog
  scrolls within the card. Choosing a preset or dismissing the catalog by
  keyboard returns focus to the chooser.
- TTD keeps its two local checkboxes on the right of the card heading. Timing
  labels align left and quantities align right. Compact mode keeps the nine
  stage, budget and backlog rows visible during capture. Use **≈** for
  estimated screen timing and **—** for unavailable values. Over-budget
  values use the warning text color and retain their signed millisecond value.
- Ordinary wheel input scrolls. Ctrl-wheel controls image and expanded-chart
  zoom. Fit and pointer pan belong to the current image workspace.

The theme and control owners define the colors, geometry and interaction
used in the application. [Theme](src/frontend/iced/src/fluent_theme.rs) ·
[Shared controls](src/frontend/iced/src/view/shared/controls.rs)
