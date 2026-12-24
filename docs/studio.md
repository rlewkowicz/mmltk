# Author the Studio interface

[Wiki](README.md) · [CSS, layout and motion](studio-css.md) · [Build outputs](build.md#studio-site-compiler) · [Rendered checks](validation.md#studio-parity) · [Inspector](gui-inspection.md)

Edit the [site](../src/frontend/iced/site/) under `src/frontend/iced`.
The site has two kinds of HTML and SCSS. Both render as Iced widgets in
the same WebGPU canvas. Firefox hosts the canvas.

| Change | Where to work | When it takes effect |
| --- | --- | --- |
| Add a Settings choice, move setup or the primary action, restyle navigation | [Layout documents](../src/frontend/iced/site/layouts/) | Relaunch against the edited site with the installed Wasm |
| Change an existing caption, length or color in a typed component | [Eligible literals](#preview-local-values) | Relaunch with the same preview command |
| Change a route, binding, action, control, slot contract or imported asset | [Compiled templates](#file-grammar) and their typed owners | Rebuild and launch |

## Add a workspace layout

Start with the complete site that matches the installed Release package.
Work in [site/layouts/](../src/frontend/iced/site/layouts/). The following
example adds **Top action**. It reuses Dock's shell and moves each page's
primary action above the scrolling setup controls.

1. Append this entry to [index.studio.html](../src/frontend/iced/site/layouts/index.studio.html).

   ```html
   <layout key="top-action" label="Top action"
           templates="common.studio.html top.studio.html"
           styles="common.scss top.scss" />
   ```

2. Create `top.studio.html` in that directory. A later template replaces
   the complete region of the same name. The other region stays as defined
   in [common.studio.html](../src/frontend/iced/site/layouts/common.studio.html).

   ```html
   <template name="workspace">
     <div class="layout-row layout-fill layout-panels">
       <div class="layout-column layout-controls">
         <slot name="context" />
         <slot name="primary" />
         <div class="layout-wide top-rule" />
         <slot name="setup" />
       </div>
       <slot name="content" />
     </div>
   </template>
   ```

3. Create `top.scss`. The last assignment to a token in the same theme
   wins across files. Keep the exports in [common.scss](../src/frontend/iced/site/layouts/common.scss).
   For Train, override the [plot dimensions and palette](studio-css.md#layout-exports)
   and inspect the [grid and expanded captures](validation.md#training-chart-captures).

   ```scss
   @theme light { $rule: #8ba0bb; }
   @theme dark  { $rule: #66748e; }
   $sidebar-portion: 21%;
   .top-rule { height: 2px; flex: none; background: $rule; }
   .footer { padding: 8px 14px; }
   ```

4. From the checkout root, launch the packaged GUI.

   ```sh
   MMLTK_STUDIO_SITE="$PWD/src/frontend/iced/site" ./mmltk --gui
   ```

   In **Settings → Workspace layout** choose **Top action**. Check Train's
   Start/Stop and Explore's **Export visible classes** above setup. Change
   **Dark mode** to see the divider change color. Check the other workspaces,
   keyboard traversal, scrolling and dialogs at the narrowest supported width
   and at larger UI scales. See [inspection](gui-inspection.md) for measured
   bounds. Relaunch with the variable after further edits.

To alter a layout in place, edit a file listed by its entry. Changes to
`common.scss` affect all three packaged choices. To isolate a change to
one layout, list a new layer last in that entry. Keep the key stable across
renames so [saved preferences](gui-interaction.md#workflow-layout-and-navigation)
continue to select it. The first entry is the fallback for empty or unknown
keys. To remove a choice, remove any now-unreferenced files as well.

### Layout document grammar

The index contains 1–64 self-closing `layout` entries. Use the four attributes
in the example. Keys are unique, start with an ASCII letter and contain
only ASCII letters, digits, underscores and hyphens, up to 64 bytes.
Labels are nonblank, at most 128 bytes and free of control characters.
Both file lists are nonempty, whitespace-separated, ordered and free of
duplicates. Paths under `layouts/` use at most 128 bytes of ASCII letters,
digits, periods, underscores, hyphens and directory separators. Omit `./`.
Each file must be used. Store only regular UTF-8 `.studio.html` and `.scss`
files here, up to 128 files and 1 MiB including paths.

A template file contains one or more named, paired `template` blocks with
distinct names. Each needs a single `div` root and exactly one empty
`<slot name="…" />` for each control group in the region. Every layout
must supply both regions. Each supplied template must be complete even
when a later layer replaces it.

| Region | Required slots and compiled source |
| --- | --- |
| `shell` | `routes`, `status`, `connection`, `info`, `preferences`, `body` from [Shell](../src/frontend/iced/site/Shell.studio.html) |
| `workspace` | `context`, `setup`, `primary`, `content` from [Panes](../src/frontend/iced/site/components/Panes.studio.html). Content includes the center and inspector. |

Place slots in normal flow. For an overlay put a group in the absolute
layer and the slot **inside** that group, as in
[Stage](../src/frontend/iced/site/layouts/stage.studio.html).
Nest `div` groups, literal text, `span`, `h2` or `h3` captions with plain
text, and empty decorative `img` elements. An image requires `alt=""` and
a literal `src` equal to a compiled raster import's `from` path.
Use double-quoted values, HTML comments and optional space-separated
`class` names (up to 48 per element). Each class on a layout node must
occur in a [layout stylesheet](studio-css.md#layout-stylesheets) for that choice.

These documents can reorder live controls and add decoration. Slots retain
their widget trees across changes in order and nesting. Expressions, IDs,
inputs, event handlers, controllers, imports and arbitrary image paths
belong outside this grammar. A new control or action requires a typed
component. See the [reader](../src/frontend/iced/studio-compiler/src/layout.rs),
[compiled bindings](../src/frontend/iced/studio-compiler/src/bindings.rs) and
[Iced composition](../src/frontend/iced/src/studio/layout.rs).

## Edit a real field

1. Open [Train's Epochs component](../src/frontend/iced/site/pages/Train/Epochs.studio.html).
   It borrows the Train draft, identifies the reflected field once and lets
   [LabeledField](../src/frontend/iced/site/components/LabeledField.studio.html)
   own the surrounding layout. The following is the complete component.

   ```html
   <use component="LabeledField" from="../../components/LabeledField.studio.html" />
   <template>
     <LabeledField inline={true} label="Epochs">
       <input type="number" id={fieldId(epochs)} bind={epochs}
              disabled={!settings.editable} cadence="debounced" class="control" />
     </LabeledField>
   </template>
   <bindings>
     input settings: TrainDraft
     derive epochs = settings.workflows.train.request.epochs
   </bindings>
   ```

2. To change the caption, edit the literal `label`. To add a help line,
   append `<span class="field__hint">Training passes</span>` after the
   input, inside `LabeledField`. Both children fill the caller's default
   slot. Preserve the ID, field reference, permission check and cadence.
   A caption span is passive. For click-to-focus use a real
   [label association](#elements) within the input's template.
3. Build from the checkout root. Run the GUI in one terminal and inspect
   it from another. The GUI command replaces an existing session in this
   checkout.

   ```sh
   ./mmltk --build
   MMLTK_GUI_INSPECT_PORT=2828 ./mmltk --gui
   ```

   ```sh
   ./mmltk --gui-inspect click --id navigation.train
   ./mmltk --gui-inspect layout
   ./mmltk --gui-inspect snapshot --out build/validation/gui/epochs
   ```

4. Find Epochs in the [Training settings](../src/frontend/iced/site/pages/Train/TrainingBasics.studio.html)
   section of the setup pane. In Stage, open Setup first. Scroll
   `application.page.scroll` if necessary.
   Check the text, input bounds, focus, lock state and keyboard editing.
   Inspect saved settings separately from the draft. The inspector omits
   editor values. For a quick compile check `./mmltk --build-gui` builds
   the GUI graph's bundle only. `./mmltk --gui` reads the packaged bundle.
   See [focused checks](#diagnose-an-edit) and
   [packaged comparison](validation.md#studio-parity).

### Where a change belongs

| Task | Follow this example |
| --- | --- |
| Add a collapsible section | [Card](../src/frontend/iced/site/components/Card.studio.html) adds a stable frame to [CardPanel](../src/frontend/iced/site/components/CardPanel.studio.html). Supply a title, an icon and the contents. The optional `collapsed` prop sets the initial state until the first user toggle. |
| Place a caption next to its editor | Pass `inline={true}` to [LabeledField](../src/frontend/iced/site/components/LabeledField.studio.html) or [NumberField](../src/frontend/iced/site/components/NumberField.studio.html). Narrow rows stack automatically. Leave the flag off for fields in a multi-column form. |
| Group exclusive options | Use a `grid segments` parent with a track class and `action quiet segment` buttons. Bind each button’s `selected` and `disabled` states to the existing choices as in [Live capture](../src/frontend/iced/site/pages/Live/LiveCapture.studio.html). |
| Reorder a mounted section or add a slot | [WorkflowSetup](../src/frontend/iced/site/components/WorkflowSetup.studio.html) |
| Bind a field and reuse a common editor | [NumberField](../src/frontend/iced/site/components/NumberField.studio.html) |
| Read an optional value and send page events with native limits | [Live tracking](../src/frontend/iced/site/pages/Live/LiveTracking.studio.html) |
| Handle dynamic rows and a composite key | [Output](../src/frontend/iced/site/components/Output.studio.html) |
| Change a shared action's label, class or animation | [RunAction](../src/frontend/iced/site/components/RunAction.studio.html) |
| Make a chooser with a retained state, guarded action and focus restoration | [ModelSelector](../src/frontend/iced/site/components/ModelSelector.studio.html) |
| Style a panel or change responsive behavior | [Shared classes](../src/frontend/iced/site/theme.scss) and [CSS reference](studio-css.md) |
| Connect a specialized existing widget | [Chart viewport](../src/frontend/iced/site/pages/Train/ChartViewport.studio.html) |

## File grammar

The [compiler reference command](build.md#studio-site-compiler) prints
the vocabulary for the built version. Outside `layouts/`, each UTF-8 `.studio.html` file
describes one anonymous component. Top-level
block placement is independent. Use exactly one paired `<template>` and at
most one each of `<bindings>`, `<controller>`, `<style>`, `<menu>` and
`<routes>`. Blocks have no attributes. Only template children render
directly. Repeat self-closing imports as needed.

| Import | Meaning |
| --- | --- |
| `<use component="Panel" from="./parts/Panel.studio.html" />` | Local uppercase alias for a site component. |
| `<use style="./controls.scss" />` | Shared rules, tokens and animations. |
| `<use asset="Badge" from="badge.png" />` | Typed local asset alias. Supply the file under [assets](../src/frontend/iced/assets/). |

Component and stylesheet paths resolve relative to the importing file.
Asset paths resolve from the asset root. Paths may use `..` inside the
root. Absolute paths, URLs, escaping links, duplicate aliases, cycles,
missing files and orphan `.studio.html` or `.scss` files are errors. Every
site module must be reachable from the entry or a registered mount.
A normal extracted component needs only the import and use.

Tags and names are case-sensitive. Pair tags exactly or close them with
`/>`. Elements and directives are lowercase. Imported component and asset
names start with an uppercase letter. Binding names start with an ASCII
letter and continue with letters, digits or underscores. Attributes also
use hyphens and colons. Give each attribute exactly one value, either a
double-quoted literal or a braced expression. Write `disabled={true}`.
A bare Boolean attribute is invalid. Use `<!-- … -->` in markup, `//` line
comments in controllers and `/* … */` in styles. Declarations and action
statements can be separated by whitespace or terminated with semicolons.

Bare text and `{expressions}` can be mixed. Strings recognize `\n`, `\t`,
`\r`, `\"` and `\\`. Use `{"<"}` or `{"{"}` for syntax characters.
Entities are not decoded. String content cannot create nodes. Studio drops formatting
indentation at list edges. Keep meaningful whitespace between inline
text elements and between substitutions. See [text flow](studio-css.md#text-and-paint-reference)
for the distinction between source text and painted lines.

### Extract a component

The following pair uses the [compiler's composition fixture](../src/frontend/iced/studio-compiler/tests/compile.rs).
Save the first file as `parts/Panel.studio.html` relative to the caller.
The optional footer consumes no box when omitted.

```html
<bindings>
  prop title: Text = "Untitled"
  slot default
  slot foot?
</bindings>
<template>
  <div class="panel" part="body">
    <h2>{title}</h2>
    <slot />
    <slot name="foot" />
  </div>
</template>
<style>
  .panel { padding: 8px; }
  .compact { padding: 2px; }
</style>
```

```html
<use component="Panel" from="./parts/Panel.studio.html" />
<bindings>prop message: Text = "Ready"</bindings>
<template>
  <div>
    <Panel part-class:body="compact">
      <span>{message}</span>
      <fill name="foot"><span>Footer</span></fill>
    </Panel>
    <Panel title="Output"><span>Main</span></Panel>
  </div>
</template>
```

A component invocation expands in place. Multiple roots form a fragment at
a child-list site. A single-child site checks the expanded content. Bind
each required prop and input explicitly. Unnamed children fill `slot default`
at `<slot />`. A direct `<fill name="foot">` supplies the named insertion.
A slot needs an insertion point and can occur only once along a rendered
path. Exclusive branches must agree on its type. Duplicate, unknown or
ambiguous fills fail. Caller content keeps its bindings, action owner,
key context and style scope. A unique `part="body"` admits literal classes
through `part-class:body="compact"` and merges them with the node's own
classes. There is no implicit forwarding of attributes, IDs or capabilities.

## Bindings and expressions

| Declaration inside `<bindings>` | Contract |
| --- | --- |
| `prop title: Text = "Ready"` | A caller value with an optional default. Without a default it is required. |
| `prop choices: [Choice]` | Typed list. A select takes its items through such a prop. |
| `prop value: Field` | Preserve a reflected field descriptor through an imported child. Requires a typed parent. |
| `prop invoke: Action?` | A supplied optional message for a pure layout. An absent value disables the action. |
| `prop copy: Interaction` | Existing native button interaction with its own accessible name and focus behavior. |
| `input weights: Weights` | Borrow a workflow capability and its admissible operations. |
| `page tracking: LiveTracking` | Borrow a page-scoped projection. The generated code checks its feature. |
| `global picker: Picker` | Borrow a cross-page projection with global authority. |
| `derive current = weights.preset ?? ""` | Read a pure computed value or preserve a field alias. Declare dependencies first. |
| `state open: Bool = false` | Instance-local typed state with a literal initial value. |
| `state retained open: Bool = false` | Preserve the value across unmount within its owner's lifetime. |
| `slot default`, `slot footer?` | Required and optional content. |
| `event select(key: U64)`, `event select?(key: U64)` | Required or optional typed handler supplied by the caller. |

There is one lexical name per declaration or action. A child receives a
capability by path from its parent, never by evaluating text or smuggling
an owner through a prop. The available concrete types come from
[the Studio runtime imports](../src/frontend/iced/src/studio.rs), the
[generated application bindings](application-wire.md) and the owning
Rust view. A type name does not automatically expose all its operations.
A generic layout of values and slots can relay messages without owning a
controller. It cannot create a dynamic list requiring an owner.

Scalar names are `Text`, `Id`, `Bool`, `U8`, `U16`, `U32`, `U64`, `Usize`,
`I8`, `I16`, `I32`, `I64`, `F32` and `F64`. Use these for local state,
initialized by a string, Boolean or numeric literal of compatible type.
Native and presentation types use their declared names. A prop can use an
in-scope native Rust spelling such as `f32` in the [entry](../src/frontend/iced/site/App.studio.html).
Optional values come from real projected types. The question mark on
`Action?`, a slot or an event is specific to that declaration.

Expressions have no statements, side effects, arbitrary Rust calls, array
indexing or implicit truthiness. Literal forms are double-quoted strings,
`true`, `false`, `none`, unsigned whole digits through the exact u64 range
and finite decimals with digits on both sides of the point. Concrete types
must also fit their use. Access members with dots, e.g. `weights.displayName`
maps to the projection's `display_name`. A non-identifier stable field segment
can be quoted, as in `settings.group."a-b"`. This syntax is limited to
projected fields. Write enum constants as `FeatureId.Train` and single-value
variants as `Icon.Disclosure(open)`.

From tightest to loosest, use parentheses and paths/calls, unary `!` and
`-`, `* / %`, `+ -`, `< <= > >=`, `== !=`, `&&`, `||`, `??`, then
`condition ? yes : no`. Boolean operations short-circuit. Arithmetic uses
the concrete Rust value types. Keep ranges and divisors valid. A text
operand makes `+` concatenate display values. `??` supplies a lazy fallback
and associates to the right. Conditional arms must agree in type.
Use an exhaustive expression such as
`match weights.license { ModelLicense.Apache20 => "Apache", ModelLicense.PlatformModel10 => "Platform", none => "" }`.
Including `none` matches an optional enum. There is no wildcard arm.

| Function | Result |
| --- | --- |
| `id(page, "model.choose", key)` | A text or workflow head with zero or more dot-separated segments. A feature head uses the stable navigation suffix. Remaining keys keep their spelling. |
| `fieldId(field)`, `fieldConstraint(field)` | Native stable field ID and constraint. A bound field alias also provides `.value` and `.present`. |
| `basename(path)` | Last path component, falling back to the input. |
| `joinNonempty(" · ", name, detail)` | Join one or more nonempty text parts, omitting empty strings. |
| `enumName(task)` | Display spelling for a model task or optional task. |
| `debug(value)`, `fixed(number, 4)` | Debug text or fixed-decimal text with a literal precision from 0 to 16. |
| `len(collection)`, `empty(collection)` | Underlying length or empty check. Text length follows Rust byte length. |
| `checked(U32, value)` | Exact integer conversion returning an optional result. Overflow yields absence. Decimal inputs and floating targets are invalid. |

`key(…)`, `typed(…)`, `restoreFocus(…)` and `$event` have the specific
contexts below. They are not general expression functions.

### Branches, lists and identity

| Form | Behavior |
| --- | --- |
| `<if test={ready}>…<else>…</else></if>` | Boolean condition. The optional else must be the last child. |
| `<if let="item" value={optional}>…<else>…</else></if>` | Borrow the present value under a new name in the first branch. |
| `<match value={ready}><case value={true}>…</case><case value={false}>…</case></match>` | Exhaustive Boolean or enum branches, with `none` for an optional value. Cases use the same patterns as expression matches. |
| `<for each={weights.groups} as="group" key={group.task}>…</for>` | Repeat a borrowed owner collection inside a parent layout. The alias cannot shadow a binding. |
| `key={key(row.path, row.occurrence)}` | Composite row identity with two through eight paths rooted at that row. A single row path can be used directly. |

A list key belongs to its parent and expansion site. Choose stable data
identity, independent of labels and sorting. Reconciliation follows surviving
rows and fixed siblings through insertion, reorder, removal and reflow.
[Keyed layout](../src/frontend/iced/src/studio/keyed.rs) cancels displaced
presses. A duplicate dynamic projection retains the last valid tree and
blocks input until recovery. A `key` on a single div or button replaces
its widget state when that key changes. An inspection ID addresses a
control. A field ID identifies a native setting. Neither substitutes for
a row key.

The [local store](../src/frontend/iced/src/studio/local.rs) scopes automatic
mount state by application, page and call site. Generated child state is
scoped to its expansion and, when repeated, its keyed owner. Normal state
retires on unmount. Retained state is forbidden inside a dynamic list.
A hidden or folded control can stay mounted without accepting input.
Switching a route does not discard an owner-managed draft or cancel an
accepted operation. Replacing an owner ends its state lifetime.

## Elements

Use the following elements inside `<template>`. Imports, slots, branches,
lists, fills and outlets insert no visual wrappers of their own. There are
no generic `box`, `text`, `row`, `column`, `form`, `option` or `script` tags.

| Element | Content and element-specific attributes |
| --- | --- |
| `div` | Any child list, including empty. Supports `key`, `on:escape`, `on:dismiss`, `return-focus`, `inert`, `suspend`, `hidden`, `layout`, `slot`, `opaque`, `remember`, `reveal`, `animate-resize`, `detail-after` and `columns`. |
| `span` | Nonempty text or interpolation only. `hint-for` needs selectable text with no separate title. |
| `h2`, `h3` | Nonempty heading text or interpolation only. |
| `label` | Text with required `for`. Use the same ID expression as exactly one input or select in the same template and lexical row. Either order works. A click on a visible fragment activates the original control once, without adding a tab stop. A drag, lost target, disabled target or inactive surface cancels activation. |
| `button` | Authored children, including text and images. Supports `key`, `selected`, `disabled`, `focusable`, `on:press` or the specialized `interaction` mode. Without a press message an ordinary button is disabled. |
| `hr` | Empty horizontal rule. |
| `img` | Empty, requires typed `src` and `alt`. Supports `disabled` and `selected` for glyph state. Use `alt=""` for decoration. A nonempty alt supplies the accessible name of an icon-only button with one child. |
| `progress` | Empty with required `value`, clamped to [0, 1]. Add status and cancellation separately. |
| `select` | Empty. Supply `items` from a list prop, a literal `as` alias, `selected`, `label` evaluated per item and `on:change`. Optional `option-id` uses the same item scope. Also accepts `placeholder`, `disabled` and `wheel` (default true). |
| `input` | Empty. A literal `type` determines the contract below. |

A compiled `<div layout="workspace">` declares a region. Its 1–64 direct
children must be `div` elements with unique literal `slot` names. All uses
of a region must agree on their ordered signature. This is the source of
the [runtime slot contract](#layout-document-grammar).

Choose at most one of `inert`, `suspend` and `hidden` on a group. All block
input when true. Inert content continues passive updates, suspended content
remains visible but defers redraw measurements, and hidden content retains
its tree and geometry without painting or exposing controls. Use
`return-focus={trigger}` with `on:escape` for a dismissible group. See
[Panes](../src/frontend/iced/site/components/Panes.studio.html).

For a dropdown, use `<div on:dismiss={dismiss()}>` with a trigger button
followed by an `if` containing one panel div. Keep the open state in the
controller. Only the trigger affects parent layout. The panel floats at
trigger width below the button, or above when space is limited. Give a
long panel a height and `overflow-y: auto`. Escape and outside presses
dispatch the dismissal action. See [ModelSelector](../src/frontend/iced/site/components/ModelSelector.studio.html).

Common attributes are `id` or `optional-id` (mutually exclusive), `class`,
`class:name`, `part`, `title`, `title-for`, `busy` and `invalid`.
A passive title can follow hover or focus. `title-for` associates it with
a target and requires a title outside a button. Duplicate literal IDs on
one expanded path fail. Keep dynamic IDs unique. Boolean attributes take
expressions. Focusability and disclosure resize animation default on.
Selection, disabled, busy, invalid and opacity to pointer input (`opaque`)
default off. A focusable flag cannot grant an unavailable action.

Div and ordinary button dimensions can be typed `width`, `height`,
`max-width`, `gap` and `font-size` attributes. Text elements accept the
same set except gap. Rules, inputs and selects accept width and max-width.
Checkboxes and radios also take font-size. Use numeric expressions, e.g.
`height={body_height}`. A typed dimension conflicts with CSS for that
property. `columns` and `detail-after` are numeric grid extensions. See
[paint targets](studio-css.md#scope-and-cascade) and
[layers and scrolling](studio-css.md#layers-and-scrolling).

An `interaction={copy}` button takes one authored child and a supplied
`Interaction` prop. The native interaction owns the accessible name,
identity and input. Only class, conditional class, part, key, width, height
and font-size can accompany the interaction attribute. See
[StatusNotice](../src/frontend/iced/site/overlays/StatusNotice.studio.html).

### Inputs

Every editable form below accepts `disabled`. Bound forms accept
`cadence="immediate"` (the default) or `cadence="debounced"`. A bound
field reads the current draft, uses its stable ID by default and respects
its edit lock. Do not mix `bind` with a callback value. A scheduled edit
still has to settle with its owner.

| Type and mode | Required attributes besides `type` | Optional additions |
| --- | --- | --- |
| `radio` | `id`, `label`, `checked`, `on:press` | Uses the owner's press policy. |
| `checkbox` bound | `label`, `bind` | `focusable` |
| `checkbox` callback | `label`, `checked`, `on:change` | `focusable` |
| `text` bound | `bind` | `placeholder` |
| `text` callback | `value`, `on:change` | `placeholder`, `on:submit`, `on:focus` |
| `text` read only | `value`, `readonly={true}` | No editing attributes, placeholder, disabled or focus callback. |
| `number` bound | `bind` | `typed-only`, `min`, `max` |
| `number` scalar callback | `value`, `min`, `max`, `on:change` | `value-type`, `step`, `typed-only`, `ignore-scroll`, `ignore-buttons`, `on:submit` |
| `number` constrained callback | `value`, `constraint`, `on:change` | `value-type`, `typed-only`, `min`, `max` |
| `range` | `value`, `min`, `max`, `on:change` | `step`, `focusable`, `on:release` |

Number callback types are `I32`, `U32`, `U64`, `F32` (default) and `F64`.
Range uses `F32`. Supply a positive step. Bounds are inclusive. Extra
bounds on constrained editors narrow the reflected range. The editor
owns step and submission there. Typed-only scalar editing suppresses wheel
and step buttons. A checkbox delivers a Boolean, text delivers a string
and select delivers the chosen typed item. Submit, focus, release and
press are distinct actions. See [editor implementations](../src/frontend/iced/src/studio/field.rs).

## Actions and delivery

A binding creates an invocation for the event. Evaluation of a view or
derive never sends it. Use `on:press={toggle()}` for a local action,
`on:press={weights.browse}` for an owner capability or a conditional such
as `on:escape={open ? dismiss() : none}` for a focused group. A missing
optional handler disables the associated action. An unavailable workflow
radio can still acknowledge an ignored press.

Use `on:change={continuation.fromScratch($event)}` or
`on:change={gpu.device(typed(I32, device.ordinal), $event)}`.
The final argument must be the delivered value, optionally wrapped in a
typed one-value enum constructor for an owner operation. A local scalar
change handler takes just that one exact scalar. Direct owner payloads
can also use feature or enum constants, one-value enum constructors or
`typed(Type, value)` to carry an owned value. The latter declares a type
and performs no conversion.

A controller contains named `action name(parameters) { … }` blocks. Use
local state assignment, `if test { … } else { … }`, acyclic local calls,
`dispatch owner.operation`, `dispatch owner.operation(parameter)`,
`emit eventName(value)`, `edit immediate { field = value }` and
`restoreFocus(target, scope)`. Typed action parameters cannot shadow a
binding. Grouped edits require distinct projected fields and a nonempty
set. The compiler checks expanded paths. At most one owner operation may
occur per path. A bare command or emission ends the path. A synchronous
edit may continue locally after admission. Refusal stops it. Dispatch
arguments use typed action parameters. Owner effects and deferred focus
require an owner controller. Simple automatic local controllers can mutate
their own state and relay direct owner messages.

### Pass a typed event

The first file is `Child.studio.html`. The parent handles its optional event.
This pair is exercised by the compiler's
[handler fixture](../src/frontend/iced/studio-compiler/tests/compile.rs).

```html
<bindings>event select?(key: U64)</bindings>
<controller>action choose(value: U64) { emit select(value) }</controller>
<template><button on:press={choose(7)}>Select</button></template>
```

```html
<use component="Child" from="./Child.studio.html" />
<bindings>state retained selected: U64 = 1</bindings>
<controller>action choose(value: U64) { selected = value }</controller>
<template><Child on:select={choose($event)} /></template>
```

The parent's handler must be a local action with matching argument types
and a `$event` placeholder for each parameter. It runs synchronously in
the caller's scope. Omitting this optional handler leaves the button
without a press. Supplying `I32` instead of `U64` fails compilation.

### Follow a preset click

1. [Weights](../src/frontend/iced/src/studio/weights.rs) borrows the
   authoritative selection and grouped catalog. The selector's retained
   `open` flag switches a measured summary to an inert base under an
   overlay. The toggle remains usable during an edit lock.
2. The site binds `on:press={choose(preset)}`. The row is borrowed for
   display. The message carries the original catalog identity. A grouped
   view index, display name or inspection ID cannot choose the preset.
3. [Selection](../src/frontend/iced/src/app/model_selection.rs) checks the
   active workflow, modal and Status state, then verifies the current edit
   permission. `dispatch weights.choose(preset)` requests a grouped draft
   edit. Only a successful local admission reaches `dismiss()`. On refusal
   the chooser remains open. Persistence settles separately.
4. `restoreFocus(trigger, selector)` refers to two IDs in that template.
   The operation yields if focus already moved outside the scope. Escape
   is scoped to the focused, open selector. Artifact browsing, preparation
   and workflow Start have separate outcomes. Live uses its own engine
   preparation. The shared preparation component requires the non-Live
   guard. Explore supplies its own filtered export action.

A new model reduction, local edit or owner observation can rebuild the
borrowed view. Generated delivery guards preserve the originating branch
and row. Stale render instances cannot replay a local action. Native
receipts, unsolicited events and GPU publications progress independently.
A click, a successful send and a visible frame have different meanings.
See [application wire](application-wire.md#connection-compatibility-and-failure-behavior)
for pending operations, failure and reconnect.

## Entry, native slots and assets

[App.studio.html](../src/frontend/iced/site/App.studio.html) declares the
ordered route table. Each `<route feature={FeatureId.Train} label="Train"
id="navigation.train" as="page">` contains a body. Features and IDs are
unique. The entry must cover the generated feature set exactly once and
supply one empty `<outlet active={active} />` in its template. The pure
entry binds the route alias to the selected feature and supplies required
page slots. The compiler also supports a Workspace input with `<outlet />`.
[Navigation](../src/frontend/iced/site/components/Navigation.studio.html)
reads the same ordered metadata. The [router](../src/frontend/iced/src/view/router.rs)
owns persistent components and supplies the selected typed body. Shell
dialogs and Status have their own owners.

A mounted template can have `<menu>` with ordered literal children such as
`<button command="Copy">Copy</button>`. Commands are unique uppercase-led
identifiers other than `Self`. Captions must be nonempty. This declares
typed native menu data. It creates no ordinary buttons. For native widget
slots use the following specializations only at an appropriate mount.

| Form | Boundary |
| --- | --- |
| `<slot name="rows" keyed="U64" />` | Required integer-keyed native children, the only child site in a single column. Keys can be `U32`, `U64`, `Usize`, `I32` or `I64`. |
| `<slot name="groups" many={true} />` | Required unkeyed native vector as the sole child of a pure div. |
| `<slot name="detail" absolute={true} />` | Optional native layer after the measured base of a stack. |
| `<slot name="chart" message="MetricMessage" on:message={fixture.chart($event)} />` | Map an ordinary native slot's message to its mounted owner. Supply both attributes and a named type. |

Do not repeat a mounted slot in a list. Keep specialized charts, cameras,
image gestures, text editing and GPU custody with their native widget or
system. For an imported raster use `<img src={Badge} alt="" />` after
declaring `Badge`. Use a typed icon such as `Icon.Disclosure(open)` for
a built-in glyph. Paths in `src` are invalid. Supported assets are nonempty
OTF/TTF fonts and static PNG, JPEG (`.jpg` or `.jpeg`) and WebP images.
Animated images and SVG are rejected. The compiler checks dimensions,
applies orientation and premultiplies RGBA once. The runtime scales images
down to fit and uses a GPU shader. Font registration does not create new
CSS family names. See [build inputs and publication](build.md#studio-site-compiler).

## Preview local values

Use the same launch command for [layout documents](#add-a-workspace-layout) and
eligible values in compiled components. Use the installed Release build
with the corresponding
[site directory](../src/frontend/iced/site/). For example, replace
`label="Epochs"` with `label="Training passes"` in
[Epochs](../src/frontend/iced/site/pages/Train/Epochs.studio.html), or
change `$field-gap: 4px;` to `$field-gap: 9px;` in
[theme.scss](../src/frontend/iced/site/theme.scss). Save, then run from
the checkout root.

```sh
MMLTK_STUDIO_SITE="$PWD/src/frontend/iced/site" ./mmltk --gui
```

Run the same command after each edit. The wrapper
[replaces the GUI session](commands.md#gui-session-replacement).
There is no file watcher. Launching without the variable restores the
packaged appearance. Preview runs use the real back end, so ordinary user
actions can still change settings or start a job.

* Change a nonempty static text caption or a display-only label, including
  labels forwarded through a component such as LabeledField. Keep dynamic
  expressions and strings used in decisions, IDs and actions intact.
* Use [existing style values](studio-css.md#previewable-values).
* Outside `layouts/`, use `./mmltk --build` for new elements, selectors,
  control moves, assets or action changes. Use the same command to package
  any site change, including new layouts.

Pass an absolute site directory with no symlinks or parent traversal.
The installed resolver checks the whole site. In compiled sources keep
the entry, imports, assets, reachable components and all bytes outside
editable values fixed, including whitespace. Under `layouts/` files may
be added, removed or replaced while preserving the installed slots and
export names and units. Errors identify the source and reason. Fix the
file and relaunch.

The uncached session index carries a versioned update limited to 32 KiB
before hex encoding. This includes framing, edited literal values and the
paths and complete contents of changed layout files, including the index
if edited. A deletion carries the path and no content. Keep large shared
files unchanged by layering small additions. Wasm validates the packet
and resulting catalog before installing it once at startup. This writes
no package files and dispatches no application commands.

## Diagnose an edit

Use [the compiler tests](../src/frontend/iced/studio-compiler/tests/compile.rs)
for isolated positive and negative language examples and
[the real-site edits](../src/frontend/iced/tests/studio/negative/cases.tsv)
for exact one-based errors. These commands select the host compiler tests,
a specific case, and the Iced runtime tests respectively.

```sh
./mmltk --test browser-app -- --rust-package mmltk-studio-compiler
./mmltk --test browser-app -- --rust-package mmltk-studio-compiler --test compile -- component_scope_fills_defaults_and_styles
./mmltk --test browser-app -- --rust-package mmltk-browser-app --lib -- studio::
```

Run `./mmltk --test browser-app` for the integrated negative fixtures,
including host and Wasm type errors. With the compiler package alone,
add `--features compile-fail-tests` or `--all-features` to enable them.
See [browser test selection](validation.md#selection-environment-deadlines-and-debugging).

| Rejected edit | What to check |
| --- | --- |
| `<Header />` in the model selector | Required default slot missing. Place heading text inside an authored heading. |
| `key={123}` in the preset loop | Use a path rooted at the loop alias, e.g. `key={preset.presetname}`. |
| `on:change={continuation.fromScratch(true)}` | Pass `$event` to receive the real checkbox state. |
| `weights.previousPreset` | A nonexistent projected member reaches Rust type checking. Use `weights.preset`. |
| `<input type="text" bind={epochs} />` | Type mismatch. The field requires a number editor. |
| `<ModelPreparation weights={weights} />` on the Live branch | The generated feature-scope check rejects that operation. |
| `src={"badge.png"}` | Import the image and pass the typed alias. |

A Studio error names its source file, line, column and cause. Mapped
Rust diagnostics also identify expansion and import sites. Fix the source
or the contract that supplies the projection. Generated Rust is disposable.
The compiler bounds source files at 1 MiB, assets at 16 MiB each, the
input graph at 1,024 files and 64 MiB, and decoded images at 8,192 px per
side and 64 MiB combined RGBA. Import depth is 32. Per source, the parser
permits up to 16,384 template nodes. Markup, path and expression nesting
have a 64-level bound. Expressions allow up to 256 parts and 65,536 bytes
of expanded code. Component and local action expansion have 32,768-entry
limits. Local calls are bounded at depth 32.

### Extending the boundary

- For layout, copy, styling, slots or an existing admitted action, edit the
  site. For a new mount called directly from Rust, register its unique file
  stem in [frontend CMake](../src/frontend/iced/CMakeLists.txt) and supply
  the typed inputs and slots from the consuming view. Use an `owner:` mount
  for a generated controller whose state and effects the application owns.
- For a new durable fact, field or command, start with its C++ owner and
  [canonical declaration](reflection.md). Project it through the
  [wire generator](application-wire.md), install it once in the Rust
  presentation owner and expose the narrow capability to Studio. Preserve
  admission, error and settlement behavior.
- For a genuinely new drawing or input primitive, update the
  [vocabulary and validation](../src/frontend/iced/studio-compiler/src/resolve.rs),
  [emitter](../src/frontend/iced/studio-compiler/src/emit.rs), affected
  [styles](../src/frontend/iced/studio-compiler/src/style.rs) and
  [runtime](../src/frontend/iced/src/studio/). Check accepted and rejected
  uses, focus, measured layout and packaged input. Update this reference
  and the [style tables](studio-css.md) alongside the compiler.
