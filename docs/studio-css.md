# Studio styles and layout

Studio resolves styles into Iced layout and paint. To find the accepted
vocabulary for the installed version, use the [compiler reference](studio.md).
For a misplaced control start with the [workspace atlas](layout.md).

## Layout stylesheets

The [layout index](../src/frontend/iced/site/layouts/index.studio.html)
orders sheets for each choice. Dock, Sheet and Stage share
[common.scss](../src/frontend/iced/site/layouts/common.scss). Put a change
that belongs to only one layout in its last sheet.

A later layout assignment replaces an earlier one for the same token and
theme before rules resolve. Match the existing class or give a wrapper a
distinct name. A broad selector can reach several pages.

### Layout exports

Share a measurement with Iced through a declared export. Keep the installed
name and unit when [previewing](studio.md#preview-local-values). Check both
the styled box and the corresponding measured region.

| Change | Check together |
| --- | --- |
| Navigation height or rail width | Route space, body and modal offsets |
| Sidebar or inspector fraction | Minimum and maximum widths, dividers and remaining content width |
| Command row or drawer | [Pane slots](../src/frontend/iced/site/components/Panes.studio.html), input suspension and focus return |
| Filmstrip, image or plot dimensions | Bounds, selection mapping and the available center area |

The [export definitions](../src/frontend/iced/studio-compiler/src/layout/exports.rs)
and [layout reader](../src/frontend/iced/studio-compiler/src/layout.rs)
validate the catalog.

### Train chart sizing

The [dashboard](../src/frontend/iced/src/view/metrics.rs) uses the available
frame, plot minima, column limit and gap to decide how many plots fit.
The frame ratio can change the row count. Compare an ordinary page, an
incomplete last page and an expanded tile. Verify the chart's hit area
after resizing and [check the readings](gui-interaction.md#reading-and-navigating-the-plots).

## Previewable values

Try changing an existing pixel gap in [theme.scss](../src/frontend/iced/site/theme.scss)
or a hex color in the affected component. Keep the property, selector,
token references, unit and shorthand shape intact. A change from pixels
to percentages changes layout behavior and needs a rebuild in a compiled
sheet. For layout-only overrides, follow the [catalog procedure](studio.md#add-a-workspace-layout).

## A responsive group

Measure against the local container. A wide browser can still have a
narrow inspector. The [common layout](../src/frontend/iced/site/layouts/common.scss)
stacks a property caption and its editor until there is room for two tracks.

```scss
.property-row {
  display: grid;
  grid-template-columns: 1fr;
  align-items: center;
  gap: 3px 8px;
}
@container (min-width: 206px) {
  .property-row { grid-template-columns: 1fr 1fr; }
}
```

### Responsive forms

Size the box participating in the track and let the editor fill that box.
Keep captions outside the scrolling text field. Use matching tracks so
the last field in an incomplete row stays aligned with earlier rows.

- Use [LabeledField](../src/frontend/iced/site/components/LabeledField.studio.html)
  for stacked and inline labels.
- Share limits and gaps through [control styles](../src/frontend/iced/site/components/controls.scss).
  For a group of related edits see [augmentation](../src/frontend/iced/site/pages/Train/AugmentationGroup.studio.html).
- Check both sides of a wrap threshold, the longest caption, keyboard
  focus and the largest UI scale. Inspect the parent if a taller child
  overlaps its neighbor.

## Scope and cascade

Follow a rule from the component outward.

1. Find the element that creates the node. Its embedded styles are local.
   Slotted content keeps its caller's scope. A forwarded part class resolves
   in the receiving component.
2. Check shared imports and state predicates. Selectors operate on classes
   and supported states. Nested `&__label` on `.card` selects
   `.card__label`. It does not traverse children.
3. Compare specificity, then source order. Reordering names inside a
   class attribute will not resolve a conflict. Inspect the selected
   layout's overrides after compiled styles.

See the [sheet reader](../src/frontend/iced/studio-compiler/src/layout/sheet.rs)
and [style compiler](../src/frontend/iced/studio-compiler/src/style.rs).

### Tokens, units and bounds

Use nonnegative logical pixels for lengths. Give a percentage a definite
parent size. Use a unitless number for a flex factor and a whole number
of milliseconds for duration. Resolve tokens in both themes. Vary paint
between themes and keep geometry consistent. Prefer a shared role for
a common appearance and paired hex colors for custom paint.

## Defaults and inheritance

Check the [Iced defaults](../src/frontend/iced/src/studio/style.rs) and
the nearest styled parent. A child can inherit text behavior without
inheriting the parent's box. If a label wraps differently after extraction,
compare font, size, line height, available width and the scope of its
shared classes.

## Layout reference

| Goal | Approach |
| --- | --- |
| Keep a toolbar visible | Give the scrolling body the remaining finite space |
| Let a child shrink beside a fixed action | Set the flexible child's minimum size on the constrained axis |
| Keep equal editors | Use grid tracks and a bounded parent |
| Place a drawer above work | Use a relative stack with a normal-flow base and an absolute layer |
| Preserve a measured footprint during a visual change | Check visibility and input state separately |

### Flex and grid

Use flex when siblings share remaining space and grid for aligned tracks.
Include borders, padding and gaps in the available extent. Use
`box-sizing: border-box` when authored dimensions must include insets.
A field whose width comes from a typed measurement must have one sizing
owner. Check [typed assignments](../src/frontend/iced/studio-compiler/src/layout/values.rs)
before adding another constraint.

### Layers and scrolling

Follow [Stage](../src/frontend/iced/site/layouts/stage.studio.html).
A relative base sets the size. An absolute layer uses `inset: 0` and
does not contribute to the base measurement. Group its children and
suspend covered input. Verify keyboard traversal and dismissal.

Choose the scroll axis explicitly. A scroller gives its child unbounded
space on that axis. Introduce a finite inner box before using fill,
percentages or fractional tracks there. Check clipping with input as well
as paint. Plain `overflow: auto` requests vertical scrolling.

## Text and paint reference

Use wrapping for instructions, ellipsis for bounded one-line labels and
selectable text where users need a path or diagnostic. Test actual font
metrics in both themes. Keep a way to read shortened values.

Use a paint role or `#RRGGBB` with optional trailing alpha. Compare idle,
hover, focus, selected and disabled states. Keep visible keyboard focus.
See [navigation](../src/frontend/iced/site/components/Navigation.studio.html)
for a focus border that preserves button geometry.

### Which elements accept a declaration

Check the [target rules](../src/frontend/iced/studio-compiler/src/layout/target.rs)
when the compiler rejects a declaration. Apply sizing to the containing
group, text treatment to the relevant text node and tooltip styling to a
titled element. Narrow a shared selector if only one target needs a rule.

## Motion and disclosure

Reuse [shared motion](../src/frontend/iced/site/components/motion.scss) for
a busy [run action](../src/frontend/iced/site/components/RunAction.studio.html).
Tie the active class to the operation. Keep keyframes ordered from start
to finish and animate one supported property. Verify that reversing a
disclosure preserves focus and that the settled state stops requesting
unnecessary frames.

## Common build errors

| Symptom | Inspect first |
| --- | --- |
| Unknown class in a layout | The sheets listed for that choice and each wrapper's literal classes |
| Conflicting token | Duplicate definitions in compiled imports or a missing theme value |
| Indefinite size | The nearest scroller, grid or conditional parent on that axis |
| Unsupported property or unit | The installed [compiler reference](studio.md) and target element |
| Works in one layout only | Export names and units, layer order, local container width and [parity captures](validation.md#studio-parity) |
