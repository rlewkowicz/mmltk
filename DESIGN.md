---
name: mmltk proofing studio
description: The shared visual system for the Linux desktop application.
colors:
  surface-light: "#FFFFFF"
  shell-light: "#E9EDF3"
  ink-light: "#19283C"
  selection-light: "#E3EDFF"
  primary-light: "#144FC7"
  surface-dark: "#202126"
  shell-dark: "#15161A"
  ink-dark: "#F3F4FA"
  selection-dark: "#383654"
  primary-dark: "#B1ABFF"
---

# Design system

## Overview

The proofing studio keeps the source image, annotation or chart at the center of
the work. Flat panels surround it with controls for the current task. Use
short headings, aligned fields and stable space for frequently used actions.
The [layout atlas](layout.md) records actual control footprints, clipping and
scroll regions. The [interaction reference](docs/gui-interaction.md) covers
keyboard behavior, focus, overlays and native actions.

## Colors

The swatches above describe [Dock](src/frontend/iced/site/layouts/common.scss).
In dark mode, violet marks selection and mint marks the primary action.
Light Dock uses blue and green. [Sheet](src/frontend/iced/site/layouts/sheet.scss)
uses a navy rail and a filled blue tab. [Stage](src/frontend/iced/site/layouts/stage.scss)
uses warmer surfaces and amber or russet accents. Preserve each layout's
light and dark roles for text, panel, selection, action and image surround.
Stop uses the danger treatment. An unavailable idle action uses a neutral
outline. Preparation keeps its warning surface and outline even while the
Stop action is unavailable.

## Typography

The application loads Inter and uses its semibold weight for panel and section
headings. The default body size is 14 logical pixels. The standard secondary
size is 12. These are [site styles](src/frontend/iced/site/theme.scss).
For unstyled elements, see the [Studio defaults](docs/studio-css.md). Wrap explanatory labels at their available width. A fitted model
name or status line keeps its complete source text for the tooltip and copy menu.

## Layout

Dock puts setup and its pinned action to the left of the work and the
inspector to the right. Sheet adds a navigation rail and moves the action
to the command row. Stage puts setup in a drawer. Reserve space for
navigation and the action as content scrolls. Side panes have width limits,
leaving the remaining space to the work. Use the [layout exports](docs/studio-css.md#layout-exports)
for geometry and [measured bounds](layout.md#shell-and-navigation) for examples.

In Annotate and Live, fit the full source at its own proportions. Reserve the
Annotation toolbar footprint as tools change. In Live, keep the crop strip
directly below the video and the display controls below the strip. Reduce
the picture height as needed to keep the controls accessible.

Explore gives each preview a gutter and distinguishes hover from the heavier selection border. Keep
captions out of dense grids and the filmstrip.
Let fields use their available track width. Stack labels and controls
in narrow property rows. Sheet pairs them when space permits.

## Elevation & Depth

A one-pixel line separates panes. Raised headings and quiet backgrounds
distinguish control groups. The Stage drawer casts a shadow over the work.
Modal surfaces use a soft shadow. Tooltips
have a nearly opaque panel fill and fully opaque text so a small label remains
legible over either theme and over images.

## Shapes

Ordinary controls use a five-pixel corner radius in Dock, three in Sheet
and four in Stage. Paired augmentation groups
have a neutral vertical divider centered in their gap. It occupies three
quarters of the pair's height and tapers from three pixels wide at the middle
to one at either end. Stacked groups use their normal vertical spacing.

## Components

- Standard text actions use a 32-pixel minimum and grow with wrapped text.
  The workflow action keeps a one-pixel inset as its label reflows.
  Busy actions show a moving border without changing the available space.
  Compound choices, number editors and pick lists have their own metrics.
  Enabled buttons distinguish hover, press and keyboard focus.
- Drawing tools use 32-pixel square buttons. Their tooltip names the action and its assigned shortcut. Keyboard
  focus and hover expose the same label after the configured delay. The
  overlay passes through pointer input. Keep a readable name for each icon
  action independently of tooltip visibility.
- The model card groups presets by the native task of each model. The catalog
  scrolls within the card. Choosing a preset or dismissing the catalog by
  keyboard returns focus to the chooser.
- Join Train tiles along thin separators. Keep the compact title, colored
  reading and inline legend above the data in both the grid and expanded
  view. Draw quiet horizontal rules, emphasize the leading curve's endpoint
  and keep isolated samples visible. Use the [layout palette](docs/studio-css.md#layout-exports)
  for the tile and curves.
- Frame timing keeps its two local checkboxes with the heading. They wrap
  on narrower cards. Timing
  labels align left and quantities align right. Compact mode keeps the nine
  stage, budget and backlog rows visible during capture. Use **≈** for
  estimated screen timing and **—** for unavailable values. Over-budget
  values use the warning text color and retain their signed millisecond value.
- Ordinary wheel input scrolls. Ctrl-wheel controls image and expanded-chart
  zoom. Fit and pointer pan belong to the current image workspace.

The theme and control owners define the colors, geometry and interaction
used in the application. [Theme](src/frontend/iced/src/fluent_theme.rs) ·
[Shared controls](src/frontend/iced/site/components/controls.scss) ·
[Workflow action](src/frontend/iced/site/components/RunAction.studio.html) ·
[Motion](src/frontend/iced/site/components/motion.scss)
