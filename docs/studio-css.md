# Studio styles and layout

[Author a component](studio.md) · [Site theme](../src/frontend/iced/site/theme.scss) · [Shared controls](../src/frontend/iced/site/components/controls.scss) · [Style compiler](../src/frontend/iced/studio-compiler/src/style.rs) · [Iced defaults](../src/frontend/iced/src/studio/style.rs)

Studio uses a closed CSS-like language. The host compiler generates
typed Iced styles for components. The selected layout adds rules for
its own wrappers and for classes on those components. Both paths share
the [selector and token parser](../src/frontend/iced/studio-compiler/src/layout/sheet.rs),
[value definitions](../src/frontend/iced/studio-compiler/src/layout/values.rs)
and [target checks](../src/frontend/iced/studio-compiler/src/layout/target.rs).
Firefox receives an Iced canvas. Sass, browser stylesheets and DOM queries
are outside this system.

## Layout stylesheets

Use the [layout example](studio.md#add-a-workspace-layout) to add a design
without rebuilding. List sheets in the index. The packaged layouts start with
[common.scss](../src/frontend/iced/site/layouts/common.scss). Each choice
has its own token scope and rule order. Later sheets replace earlier token
definitions with the same name and theme before **any** rules resolve.
For example, overriding `$mast-height` updates both the mast and the space
above a dialog. Override theme-specific colors in `@theme light` and
`@theme dark`. Resolve every token in both themes. Only hex paint can vary.

The reader matches layout rules to wrapper classes and to compiled
class sets at installation. This includes conditional and forwarded part
classes. Use distinctive names for new wrappers. A rule targeting `.action`
also reaches existing controls bearing that class, so check every matching
target. Rules in this layer apply after compiled styles. Within the layer
the number of class and state predicates determines priority, then source
order. Inner text inherits the wrapper's font, size, weight, line height,
alignment and wrapping across slot boundaries.

- Use [box, flex and grid properties](#layout-reference) including overflow,
  scrollbar controls, the equal-column container query and auto-fill.
  Only new layout wrappers can acquire `position` and `inset` here.
  For a relative stack, keep the root block free of gaps and give each
  absolute layer `inset: 0`. Put layout and sizing on the base or descendants.
- Use [text and paint](#text-and-paint-reference) including color, background,
  borders, radius, shadow and opacity. Keep `appearance`, `visibility`,
  `user-select`, `box-size`, `column-rule`, tooltip properties, effects,
  animation, `@keyframes` and `@use` in compiled sources.
- Only passive **compiled** decorations such as `.route-icon` or
  `.indicator` can use `display: none` in layout sheets. Selectors with
  states require matching compiled controls. Use `.navigation__tab:selected:hover`
  for selected hover, and `:focus-visible` independently. Generic paint
  preserves disabled, selected, busy and invalid cues. A disabled control
  requires a matching disabled selector to change those colors. Typed data
  colors and active preparation or Stop feedback take precedence.
  [Paint application](../src/frontend/iced/src/studio/layout/apply.rs)

### Layout exports

Each choice must export the same names and units exactly once. Inherit
the declarations from `common.scss` and override their **values**.
Keep custom tokens private. The [application bindings](../src/frontend/iced/studio-compiler/src/layout/exports.rs)
consume paired hex colors and the following measurements. Use `px` even
for zero pixel exports.

| Variables | Use |
| --- | --- |
| `$rail-width`, `$mast-padding`, `$mast-gap`, `$route-font`, `$brand-size` | Navigation and dialog placement in pixels. A positive rail width reserves the side strip. Keep `.header-space` consistent with the chosen shell. |
| `$sidebar-portion`, `$inspector-portion` | Percentages of page width after the rail. |
| `$sidebar-min`, `$sidebar-max`, `$inspector-min`, `$inspector-max`, `$pane-gap`, `$work-padding` | Pixel bounds, gaps and work inset used by authored boxes and measured viewers. |
| `$command-height`, `$drawer-width` | Positive pixel values enable command context and the Setup toggle respectively. Supply the corresponding structure as in [Sheet](../src/frontend/iced/site/layouts/sheet.studio.html) or [Stage](../src/frontend/iced/site/layouts/stage.studio.html). |
| `$control-radius` | Application control corners in pixels. |
| `$lead-plot`, `$plot-columns`, `$plot-min-width` | Train lead share as a percentage, unitless column count and minimum plot width in pixels. |
| `$plot-min-height`, `$plot-gap` | Minimum row height and space between tiles in pixels. The shared defaults are 180px and 1px. |
| `$plot-surface`, `$plot-loss`, `$plot-ap`, `$plot-recall`, `$plot-rate` | Paired light and dark colors for the tile and four starting series colors. |
| `$strip-height`, `$tile-inset`, `$caption-height`, `$caption-min` | Explore filmstrip, tile and caption geometry in pixels. A positive strip height enables the featured view. |

The palette supplies surfaces, ink, edges, disabled and selected states,
action variants, danger, success and the viewport. See [Sheet's overrides](../src/frontend/iced/site/layouts/sheet.scss)
and [Stage's two palettes](../src/frontend/iced/site/layouts/stage.scss).
A preview must preserve the export signature installed in Wasm.

The [Train grid](../src/frontend/iced/src/view/metrics.rs) measures its
inner slot after the inset and accounts for the gap on both axes. It fits
as many columns as the minimum width allows, up to the layout limit
(clamped to 1–8). With one column the row minimum is capped at 140 px.
The first tile spans a separate row only with multiple columns and tiles
and enough height for both portions after the gap. Otherwise rows share
the height equally. A lone tile fills the space. Tiles below 180 px use
compact padding.

| Layout | Lead | Columns | Minimum width | Surface |
| --- | ---: | ---: | ---: | --- |
| Dock | 0% | 2 | 280 px | `$panel` |
| Sheet | 56% | 3 | 230 px | `$panel` |
| Stage | 60% | 3 | 280 px | `$ground` |

[Common styles](../src/frontend/iced/site/layouts/common.scss) paint
`.plot-grid` with `$edge` and `.plot` with `$plot-surface`. The
[chart catalog](../src/frontend/iced/src/view/metrics/catalog.rs) starts
Loss and GPU with `$plot-loss`, AP, confidence and throughput with
`$plot-ap`, average recall and errors with `$plot-recall`, and rates and
area with `$plot-rate`. Subsequent series cycle through those colors,
then mix them with ink, the surface or another hue. Slots are assigned
before filtering so missing or hidden series keep the others' colors stable.
[Measured examples](../layout.md#train) · [Packaged chart checks](validation.md#training-chart-captures)

## Previewable values

Outside `layouts/`, use [local preview](studio.md#preview-local-values) to try
values in existing declarations. For example, change the minimum height or padding
of `.action` in [controls.scss](../src/frontend/iced/site/components/controls.scss)
or the light and dark hex values in
[BenchmarkDataset](../src/frontend/iced/site/pages/Train/BenchmarkDataset.studio.html).
This works in imported sheets and embedded or nested rules.

Keep selectors, property names, token references, exported dimensions and
rule order fixed. A literal can change when it resolves to an existing
typed length or color slot. Use pixel lengths and hexadecimal colors.
Keep both axes of a gap and every part of a shorthand in the same form.
An edit that changes the generated assignment, such as switching a width
from a pixel value to a percentage, needs a build. The same applies to
flex factors, grid definitions, keyframes and container thresholds.
The preview compiler validates the same declaration and target rules.
Check the parent when changing a shared control's size. For example,
[AspectOptions](../src/frontend/iced/site/components/AspectOptions.studio.html)
gives its row a fixed height. A taller button can extend beyond that
row. Increase the row height too, or use a build to change the sizing rule.

## A responsive group

This complete template places two controls side by side when its content area
has room. The buttons lack actions, so they appear disabled. Use a bound
`on:press` from the [component guide](studio.md#actions-and-delivery) to enable one.

```html
<template>
  <div class="choices">
    <button class="choice">Choose preset</button>
    <button class="choice">Weights…</button>
  </div>
</template>
<style>
  $space: 6px;
  @theme light { $accent: #176447; }
  @theme dark  { $accent: #9ddcb1; }

  .choices { display: grid; grid-template-columns: 1fr; gap: $space; }
  @container (min-width: 226px) {
    .choices { grid-template-columns: 1fr 1fr; }
  }
  .choice {
    appearance: studio;
    min-width: 0;
    padding: 5px 8px;
    border: 1px solid transparent;
    &:focus-visible { border-color: $accent; }
    &:disabled { opacity: 0.7; }
  }
</style>
```

In the product, use `class="grid grid--pair"` and `class="action"` for the
shared versions. [ModelSelector](../src/frontend/iced/site/components/ModelSelector.studio.html)
uses a full-width disclosure and a scrollable catalog. The preset buttons
inside use `grid--pair-wide`. Changing a class changes layout or paint. Event bindings, keys
and field ownership remain separate.

## Scope and cascade

- In compiled components, load a shared module with `<use style="./controls.scss" />` in a template
  file or top-level `@use "./controls.scss";` in a stylesheet. Paths are
  relative to the importing file. The compiler resolves imports depth first,
  once per canonical path. Imported sheets contribute to the **project-wide**
  shared rules. A file's own `<style>` rules apply to the nodes it authors.
  A fill keeps its caller's scope. A declared `part` accepts extra class names
  from a caller, resolved in the receiving component's scope.
- A selector requires at least one class. Use `.card`, `.action.affirm`,
  `.action:disabled:selected` or comma-separated lists. In a rule, prefix a
  nested selector with `&__part`, `&--modifier`, `&.class` or `&:state`.
  These concatenate with each outer selector. For instance,
  `.card { &__label { color: secondary; } }` selects `.card__label` anywhere
  in scope. It performs no descendant search. Class names accept ASCII
  letters, digits, underscores and hyphens, starting with a letter.
- Use `class="action wide"` for unconditional classes and
  `class:affirm={ready}` for a Boolean predicate. Each class must occur in
  an in-scope selector. Duplicate names have no extra effect on the element.
  The compiler checks possible combinations even when a condition is false.
- Each primitive starts with its defaults and inherited text settings.
  Resolve each property **after expanding shorthands**. More class and
  pseudo-class predicates win. Later declarations break ties, with local rules
  following shared ones. An imported `.action.affirm` beats a local `.action`.
  Neither attribute order nor class-list order matters. The compiler emits
  conditions and direct writes, without a runtime selector search.
- `:disabled` is available on buttons, inputs, selects and images.
  `:selected` is available on buttons and images. Use a conditional class for
  a checked input or selected list value. A missing button or radio press and
  a locked field can disable a control. `:busy` and `:invalid` read like-named
  Boolean attributes. An explicit attribute needs a matching rule. None of
  these predicates grants edit or launch permission.
- Ordinary buttons also expose `:hover`, `:active` and `:focus-visible`.
  A press satisfies both hover and active. Focus is independent of selection.
  Disabled buttons skip these draw-time overrides. These predicates can change
  only `color`, `background`, `border-color` and `opacity`. Reserve border space
  in the base style. The native `interaction` button supplies its own input
  and paint policy. It rejects state selectors, including on shared layout
  properties such as margins.
- `paint:color={row.color}` accepts a typed color or optional color on a
  `div`, ordinary button, text element or checkbox. `paint:background` is for
  a `div` or ordinary button. A present value takes precedence over matching
  style rules for that property, including pointer rules. An absent value
  leaves the cascade intact. See [ClassLabel](../src/frontend/iced/site/components/ClassLabel.studio.html).

Use `/* … */` comments. Selectors by tag, ID or attribute, ancestor and
sibling combinators, arbitrary pseudo-classes, style attributes, `!important`,
mixins, functions such as `calc()`, CSS variables and general at-rules are
outside this grammar. Invalid declarations fail the build.

### Tokens, units and bounds

Declare `$gap: 6px;` or `$compact: $gap;` at stylesheet scope. A token can
replace a full value. Padding, margin and gap also resolve individual lengths,
a border resolves its width and color, an effect its width and an animation
its duration. Do not interpolate strings or build names dynamically. Local
tokens take precedence over shared tokens. Within each scope a top-level
`@theme light { … }` or `@theme dark { … }` assignment takes precedence over
the unqualified token. Theme blocks contain tokens only. Both themes must
resolve, and only paint may differ. Use paired hexadecimal values for
theme-varying colors. Unknown and cyclic references, repeated definitions in a
scope and ambiguous shared tokens or keyframes are errors.

`@export $gap;` in a compiled shared sheet exposes a theme-independent measurement
to native layout code as `GAP`. Hyphens become underscores. A pixel length
exports its number, as in [shell.scss](../src/frontend/iced/site/shell.scss).
A percentage exports its fraction. Keep purely visual values
in the site.

| Value in the tables | Accepted spelling |
| --- | --- |
| Length | Nonnegative decimal logical pixels up to `1000000px`, or bare `0`. Positive lengths exclude zero. |
| Percentage | `0%` through `100%` in the size positions described below. |
| Factor | Finite, nonnegative, unitless number. |
| Fraction | Unitless number in [0, 1]. |
| Paint | `#RRGGBB`, `#RRGGBBAA` with alpha last, or one of the roles below. |
| Duration | Positive whole milliseconds fitting a 32-bit unsigned integer, e.g. `2400ms`. |

Use `transparent` for zero alpha and `inherit` to leave paint to the underlying
style. Other paint roles are `primary`, `secondary`, `surface`, `success`,
`warning`, `danger`, `navigation`, `card`, `card-header`, `card-header-inner`,
`modal`, `shell`, `header`, `backdrop`, `sidebar`, `sidebar-header`, `workspace`
and `workspace-header`. Some select a full panel or button appearance, with
theme-supplied border, text and interaction variants. CSS color names,
three-digit hex, gradients, negative margins, `em`, `rem`, viewport units,
seconds and percentage padding are unsupported.

Stylesheet nesting and token chains are bounded at 64 levels, selector
expansion at 256 entries per list and expanded declarations at 8,192 per
sheet or merged group. A selector can contain up to 32 predicates and
512 bytes. A comma list consumes one entry per selector for
each declaration.

## Defaults and inheritance

[Style initialization](../src/frontend/iced/src/studio/style.rs) distinguishes
ordinary HTML-like defaults from the shared application classes. There is no
implicit document body or body margin. An unstyled text root starts with the
theme's canvas ink, DejaVu Serif at 16 px and weight 400. A normal box has
content-box sizing, intrinsic sizes, automatic minima, unbounded maxima, no
margin, padding or gap, full opacity and visible content.

| Element | Starting behavior |
| --- | --- |
| `div`, bare text, `span`, `label` | A block for the group, inline for text and labels. |
| `h2`, `h3` | Bold blocks at 1.5 and 1.17 times the inherited size. Default top and bottom margins use 0.83 and 1 times the final font size respectively. Each authored edge wins, including zero. |
| Ordinary `hr` | Inset rule with a 1 px edge and half the inherited font size above and below it. The automatic width fills the block. A narrower rule centers between automatic side margins. |
| Ordinary `progress` | Inline block. The content defaults to ten times the inherited font size wide and one font size tall, plus a 1 px edge. A full height uses the containing content height if definite and the intrinsic height otherwise. |
| `img` | Inline block sized by the asset or glyph. |
| Ordinary button and select | Inline block, border-box, control face at about 13.33 px, 1 px vertical and 4 px horizontal padding, 2 px border allowance. Buttons center text. The closed select uses a single line and measures the longest label plus its arrow. |
| Ordinary text and number editors | Control face, content-box, 20-column intrinsic content width, 1 px vertical and 2 px horizontal padding plus 2 px border allowance. |
| Ordinary checkbox and radio | Inline-block markers, 14 px with a 3 px gap by default. Captions use inherited text metrics and can wrap. The marker and actual caption fragments form one activation target. |
| Ordinary range | 2 px margins, intrinsic width of 12 control font sizes, 20 px thumb and keyboard focus. |
| `appearance: studio` | Explicit application widget styling. Controls use the primary role at 14 px, border-box and widget-specific padding, width and keyboard policy. For instance, a Studio range uses hover keys alongside its keyboard-editable number. Constrained Studio editors retain stepper sizing. |

The border allowance of a platform-like control can exceed the painted outline.
See [control metrics](../src/frontend/iced/src/studio/control.rs) and
[editor behavior](../src/frontend/iced/src/studio/field.rs). The shared
`.site` establishes primary 14 px text and border-box sizing, `.headline` and
`.subheading` reset heading margins, and `.control`, `.action`, `.rule` and
`.icon` opt into Studio appearance. These are ordinary classes. Assign them
explicitly.

Font role, size, weight, line height, text alignment, white-space and
selection inherit through authored nodes unless reset, for example by a
control. Text color follows the enclosing draw style unless overridden.
Display, box sizing, margins, padding, gaps, dimensions, scrolling and
decoration start afresh on each box. A separately mounted native slot can
supply its own defaults.

## Layout reference

| Property | Values and effect |
| --- | --- |
| `display` | `block`, `inline`, `inline-block`, `flex`, `inline-flex`, `grid`. Use a branch to omit content. |
| `appearance` | `auto` or `studio`, unconditional on a button, input, select, progress bar or rule. |
| `box-sizing` | `content-box` adds padding and border to the declared size. `border-box` includes both, with their sum as a floor. |
| `margin`, `padding` | One to four lengths in CSS order, all, vertical/horizontal, top/horizontal/bottom or top/right/bottom/left. Each accepts the four longhands with suffixes `-top`, `-right`, `-bottom`, `-left`. |
| `width`, `height` | Length, percentage, `auto`, `shrink`, `fill` or a positive integral Iced fill portion `1fr` through `65535fr`. |
| `min-width`, `min-height`, `max-width`, `max-height` | Length. An explicit zero minimum allows shrinking below intrinsic content. A conflicting minimum wins over a maximum. |
| `gap`, `row-gap`, `column-gap` | One length for both axes or two for row then column in `gap`. One length per longhand. `row-gap` is unconditional. |
| `position`, `inset` | `relative` stack base or `absolute` layer with `inset: 0`. Both positioning properties are unconditional. |
| `visibility` | `visible` or `hidden` on a group. Hidden keeps a measured footprint without exposing its controls. |
| `overflow`, `overflow-x`, `overflow-y` | `auto` scrolls the axis on a group. `hidden` and `clip` enable clipping. Bare `overflow` uses the vertical scroll axis. |
| `scrollbar-spacing`, `scrollbar-width` | Unconditional lengths on a scroll viewport. |

A typed measurement attribute such as `width={panel.width}` supplies logical
pixels. The same dimension cannot also come from CSS. A percentage below
100 needs an immediate parent with a provably definite axis, such as a fixed
length or typed measurement. Studio checks the declaration at compile time.
Layout uses the assigned content extent after flex growth, shrink, size
limits and border-box insets. A grid or a scroll viewport on that axis cannot supply
this basis. A conditional size may invalidate the proof. `100%` and `fill`
request the available extent. In flex they supply a preferred size, subject
to shrink. `auto` and `shrink` request natural sizing. A normal block still
consumes its available width after margins. Use `flex` for proportional
authored children. The track solver treats authored fill portions as a full
preferred extent. Native Iced fill slots carry their own growth factors.

In [block flow](../src/frontend/iced/src/studio/flow.rs), adjacent vertical
block margins combine by maximum. A run of inline text and atomic boxes
shares line boxes. An automatic block width deducts margins, while a
percentage refers to the enclosing content width before margins. There is
no general float, positioning, z-index or CSS margin-collapse algorithm.

### Flex and grid

| Property | Accepted values |
| --- | --- |
| `flex-direction` | `row` (default) or `column`. |
| `flex-wrap` | `nowrap` (default) or `wrap`. |
| `flex-grow`, `flex-shrink`, `flex-basis` | Factors for growth and shrink, `auto` or length for basis. Initial values are `0 1 auto`. |
| `flex` | `initial` = `0 1 auto`, `none` = `0 0 auto`, `auto` = `1 1 auto`. One factor means grow with shrink 1 and basis 0. A single px basis means `1 1` with that basis. Two factors set grow/shrink with basis 0. A factor and a px basis or `auto` imply shrink 1. Three values give grow, shrink, basis. |
| `align-items` | `stretch` (default), `start`, `left`, `center`, `end`, `baseline`. |
| `justify-content` | `start`, `left`, `center`, `end`, `space-between`. |
| `grid-template-columns` | From one to 32 space-separated `1fr` tracks, default one, or `repeat(auto-fill, minmax(74px, 1fr))` on a regular grid. A typed `columns={count}` can supply a dynamic count instead, clamped to at least one. |
| `grid-auto-rows` | `auto`, `1fr` or the literal `minmax(0, 1fr)` on a regular grid. The last removes the intrinsic minimum. |
| `column-rule` | `none` or `separator`, unconditional. A separator needs a two-column grid. |

[Track layout](../src/frontend/iced/src/studio/flow/tracks.rs) uses Taffy
with Iced intrinsic and final measurements for each child. A flex container
must set `display: flex` or `inline-flex`. Direction alone does not switch
layout. Positive free space follows growth factors. Negative space follows
shrink factors and basis, subject to the padding floor and size limits.
Content can force an automatic minimum. For a shrinking label next to a
fixed button, use `flex: 1; min-width: 0;` on its box and `flex: none` on
the button. With `flex-wrap: wrap`, size the basis for the desired break
and set explicit gaps. Wrapping repositions the same children in source order.
Adjacent text and interpolations form one anonymous item in flex and grid.
Formatting whitespace alone occupies no track. Each explicit element
keeps its own position.

A regular grid uses its declared columns, including empty tracks, with
automatic row placement. With `repeat(auto-fill, minmax(74px, 1fr))` the
track count fits the available inner width including gaps, clamped to
1–32. The minimum is a literal length of at least 1 px. Empty tracks
remain. Use this outside container queries. For a single breakpoint use
`@container (min-width: 226px) { .pair { grid-template-columns: 1fr 1fr; } }`.
This is one threshold on the grid's own available inner width. Below it
the grid uses one column. At or above it the declared list applies. The
condition accepts only this property with at least two equal tracks. The
threshold is a literal length. A winning unconditional column list clears
an earlier threshold. There is no nested query, general media
query, named container or series of independent breakpoints. Set the base
grid explicitly. A `detail-after` grid places its fixed first div after the
row containing a selected summary. Paired separators and detail grids use
special Iced layouts and exclude `grid-auto-rows`. See
[LiveClasses](../src/frontend/iced/site/pages/Live/LiveClasses.studio.html).

### Layers and scrolling

A relative group measures one normal base. Following absolute groups cover
it without contributing to its size. The absolute group requires `inset: 0`
and cannot set either dimension or its minimum or maximum. Keep the stack
free of grid, row and gap layout. Place those rules on its base or its
layers. Use `inert={open}` on the covered base when focus and pointer
activation must be suppressed. An overlay can use `opaque={true}` to stop
pointer events reaching underlying content.

The cascade resolves both axes before sizing. The shorthand replaces
both earlier values. Use `overflow-x: auto` or `overflow-y: auto` to choose
a viewport, or both longhands to scroll both ways. Studio's plain
`overflow: auto` requests only a vertical scrollbar. For automatic flex
and grid minima, `clip` retains the intrinsic contribution and `hidden` or
`auto` allows shrinking. With a scrolling or hidden opposite axis, `clip`
computes to `hidden` and a visible axis sizes like `auto`. A clipped edge
also limits pointer input. Only requested scroll axes receive scrollbars.

A scroll viewport gives its contents an unbounded extent along its scrolling
axis. A child cannot fill an unbounded axis. Introduce a finite inner box,
a limit or a measured layer first. `remember={…}` requires a viewport and
borrows the owner's scroll memory. Padding sits inside the scrolling
content. See [EditorPanes](../src/frontend/iced/site/components/EditorPanes.studio.html).

## Text and paint reference

| Property | Accepted values |
| --- | --- |
| `font-family` | `primary`, `secondary` (regular application face), `mono` (Source Code Pro), `serif` (DejaVu Serif), `control` (DejaVu Sans). |
| `font-size`, `line-height` | Positive length. Line height also accepts `normal` for face metrics. |
| `font-weight` | Multiples of 100 from 100 through 900. The available faces determine the rendered weight. |
| `text-align` | `start`, `left`, `center`, `end`, `right`. |
| `white-space`, `text-overflow`, `user-select` | `normal` or `nowrap`, `clip` or `ellipsis`, `none` or `text`, respectively. |
| `tooltip-font-size`, `tooltip-width`, `tooltip-max-width` | Positive lengths on an element with `title`. A fixed panel width respects the maximum. |
| `tooltip-overflow-wrap` | `normal` or `anywhere` on a titled element. The latter permits glyph breaks. |
| `box-size` | Positive checkbox marker length. |
| `color`, `background`, `border-color` | Paint. |
| `border`, `border-radius` | One length, `solid`, then paint, as in `1px solid #395970`. Radius takes one length. |
| `box-shadow` | `none`, `small` or `medium`. |
| `opacity` | Fraction. Fades the participating paint, without compositing a whole subtree into a new surface. |

[Inline layout](../src/frontend/iced/src/studio/inline.rs) collapses adjacent
ASCII spaces, tabs, form feeds and line endings to one space and drops them
at line edges. A nonbreaking space stays nonbreaking. In a div or button,
a line ending between adjacent inline text elements supplies a collapsible
space in the parent's font. It has no hit area or widget of its own.
Adjacent spans without whitespace can form one word. Unicode breaking, shaping, bidirectional
placement, baseline alignment and parent line metrics apply across the run.
A long unbreakable word can overflow. `nowrap` avoids soft wrapping.
Constrain the width of a single-line text leaf for ellipsis. Selectable
status text uses its own selection, copy and hint behavior. There is no
general letter spacing, tracking, line clamp, preformatted text or arbitrary
font stack. [Typography](../src/frontend/iced/src/studio/typography.rs) uses
resolved Iced faces and fractional glyph advances. Matching line boxes does
not imply identical Firefox glyph rasterization or platform widget paint.

### Which elements accept a declaration

Start with the property table, then check the target. Matching a class to
an incompatible target is a compile error. All elements admit margin,
box sizing, flex item properties and the motion hooks below. A matching
hook still needs a renderer for the chosen paint. Tooltip properties need
a passive title.

| Target | Additional CSS |
| --- | --- |
| `div` | Layout and panel properties, except `appearance`, `box-size` and `text-overflow`. |
| Ordinary `button` | Layout, text and panel properties except positioning, inset, visibility, scrolling with `auto`, `text-overflow` and `box-size`. |
| `button` with `interaction` | Size bounds, padding shorthand, alignment, font, line height and white-space for its authored child. Use the native control for interaction paint. |
| `span`, `label`, `h2`, `h3` | Display, size bounds, align-items, color, opacity, text alignment, typography, white-space, selection and text overflow. Wrap in a div for padding, background or border. |
| `progress` | Appearance, width, height and their bounds. Use `.control` for Studio paint without native insets and `.progress-bar` for the shared 30 px height. |
| `hr`, `select` | Appearance, width and its bounds, padding. |
| `input` | Appearance, width and its bounds. Checkbox adds color, gap, box-size and font-size. Radio adds font-size. Checkbox, text and unconstrained callback numbers accept padding. |
| `img` | Color and natural glyph or asset geometry. Size its containing box. A passive decoration can set width and height to zero. |

## Motion and disclosure

Use the shared [motion sheet](../src/frontend/iced/site/components/motion.scss)
as [RunAction](../src/frontend/iced/site/components/RunAction.studio.html)
does, with `class:busy={busy}`. This is the underlying syntax.

```scss
@keyframes perimeter {
  from { phase: 0; }
  to   { phase: 1; }
}
.busy {
  effect: progress-border 2px;
  animation: perimeter 2400ms linear infinite;
}
```

- A top-level `@keyframes name` contains 2–64 strictly increasing stops
  starting at `from` or `0%` and ending at `to` or `100%`. Each sets exactly
  one property, the same at every stop. Use literal fractions for `phase`
  or `opacity`. For `color` and `background` use hexadecimal paint or a token
  resolving to concrete paint in each theme. Inherited stops are invalid.
- `animation` takes a known name, duration, `linear`, `ease` or `ease-in-out`,
  then `1` or `infinite`, in that order. Easing applies between adjacent stops.
  A single cycle holds its last frame. Only one animation applies per node.
  Remove the matching class to deactivate it. Changing the animation resets
  its clock. Rebuilding with the same active value preserves elapsed time.
- `effect` accepts `none`, `progress-border` or `progress-border` with a
  positive length. A phase track drives only the progress border. The
  clipped shader follows box geometry without adding layout or a hit target.
  Visible clocks request redraws while active. Live page decorations sample
  incoming draws. The Status attention pulse has its own reduced-motion
  behavior, holding at half strength. The general
  [animation clock](../src/frontend/iced/src/studio/motion.rs) and disclosures
  do not automatically stop for that preference.
- To animate height, use `<div id="detail" reveal={open}>…</div>`.
  [Disclosure](../src/frontend/iced/src/view/shared/transition.rs) measures
  intrinsic height and clips from the top. It uses a 200 ms ease-in-out,
  reverses from the displayed extent and remeasures immediately on a width
  change. Studio animates content resizes by default. Add
  `animate-resize={false}` to animate only visibility. Closing cancels input
  immediately. A folded subtree cannot receive focus or leave an active
  menu behind. Place a branch inside it only when the child should unmount.

## Common build errors

| Rejected | Use instead |
| --- | --- |
| `min-height: 5em`, `float: left` | A pixel minimum and a block, flex or grid container. Both failures are exercised in the [negative fixtures](../src/frontend/iced/tests/studio/negative/cases.tsv). |
| `.card .title`, `button:hover` | An explicit class, e.g. `.card__title` or `.action:hover`. |
| `.action:hover { padding: 2px; }` | Base padding and a hover paint rule. |
| `flex: 2 -1 44px`, `grid-template-columns: 2fr 1fr` | Nonnegative shrink, e.g. `2 1 44px`. For unequal widths use flex with distinct growth factors. |
| `width: 50%` inside an intrinsically sized grid cell | Use a definite intermediate parent or let the grid assign the track. |
| `@container (min-width: 300px) { .x { gap: 4px; } }` | Put the gap in the base rule. Use the threshold to change only the equal column list. |
