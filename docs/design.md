# Desktop design

Keep the image, annotation or chart in view while someone changes settings.
Reserve space for the primary action so it stays reachable when the setup
pane scrolls, a long label wraps or an operation starts.

## Choose a layout

| Layout | Where setup and actions live | Visual cues |
| --- | --- | --- |
| [Dock](../src/frontend/iced/site/layouts/common.scss) | Setup and action on the left, inspector on the right | Blue and green in light mode, violet and mint in dark mode |
| [Sheet](../src/frontend/iced/site/layouts/sheet.scss) | Navigation rail and a command row above the work | Navy rail and a filled tab |
| [Stage](../src/frontend/iced/site/layouts/stage.scss) | Setup drawer over the work | Warm surfaces, amber or russet accents |

Use [layout exports](studio-css.md#layout-exports) to keep the Iced theme,
Studio controls and charts in sync. The [theme](../src/frontend/iced/site/theme.scss)
sets text size and weight. Use Inter semibold for headings. Wrap explanations.
Keep the full value available to tooltips and the copy menu when a name or
status has to fit on one line.

## Arrange the workspace

- **Annotate and Live** fit the source at its native proportions. Keep the
  toolbar footprint stable when tools change. In Live, leave room below the
  picture for the crop strip and display controls.
- **Explore** uses gutters between previews. Give selection a stronger border
  than hover. Keep dense grids and filmstrips free of captions.
- **Train** fills each row with chart tiles. Keep the title, reading and legend
  above the data, including when expanded. Show individual samples and mark
  the leading curve's endpoint so a new run is readable immediately.
- **Frame timing** aligns labels left and values right. Keep the heading and
  checkboxes together as width shrinks. Distinguish estimates (**≈**) from
  unavailable values (**—**). Preserve the sign of an over-budget reading and
  use warning text. See [source-to-display time](gui-interaction.md#reading-live-ttd).

## Fit controls and feedback

Size peer editors for the longest caption or placeholder, including padding
and stepper space. Use equal tracks even on a partial row. Wrap labels outside
editors and scroll long values inside. See [form sizing](studio-css.md#responsive-forms).

Use the [shared controls](../src/frontend/iced/site/components/controls.scss)
for focus, hover, press and spacing. Keep keyboard labels available even
with hints disabled. Show the same hint on hover and keyboard focus. A
tooltip lets input through. A floating catalog reveals its focused row and
leaves its trigger in reach.

The [workflow action](../src/frontend/iced/site/components/RunAction.studio.html)
keeps its size while the [busy border](../src/frontend/iced/site/components/motion.scss)
moves. Use the warning state during preparation, danger for Stop and a
neutral outline for an unavailable idle action.

## Check a change

Use the [workspace atlas](layout.md#shell-and-navigation) to choose the
affected views. Check narrow and wide panes, both themes and a larger text
size. Verify [keyboard and pointer behavior](gui-interaction.md), then
compare [packaged Studio captures](validation.md#studio-parity).
