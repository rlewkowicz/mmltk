# Author the Studio interface

Edit the [Studio site](../src/frontend/iced/site). Firefox hosts one
canvas. Studio compiles templates and styles into Iced widgets. Use the
compiler's vocabulary for the installed version.

```sh
./mmltk --exec --no-gpu /opt/mmltk/bin/mmltk-studio-compiler --reference
```

| Goal | Edit | Apply |
| --- | --- | --- |
| Move an existing group or change the shell | [Layout documents](#add-a-workspace-layout) | Relaunch with the local site |
| Try a caption, color or length | [Display literals](#preview-local-values) | Relaunch with the local site |
| Change a control, action, route, import or data binding | [Typed components](#file-grammar) | Rebuild |
| Change a setting's default or valid range | [Native declaration](reflection.md#add-a-bounded-setting) | Regenerate and rebuild |

## Add a workspace layout

To put the primary action above setup, start from Dock. Work in
[layouts/](../src/frontend/iced/site/layouts/).

1. Append a choice to [index.studio.html](../src/frontend/iced/site/layouts/index.studio.html).

   ```html
   <layout key="top-action" label="Top action"
           templates="common.studio.html top.studio.html"
           styles="common.scss" />
   ```

2. Create `top.studio.html`. Reuse the common shell and replace the entire
   workspace region. Each slot still receives its original controls.

   ```html
   <template name="workspace">
     <div class="layout-row layout-fill layout-panels">
       <div class="layout-column layout-controls">
         <slot name="context" />
         <slot name="primary" />
         <slot name="setup" />
       </div>
       <slot name="content" />
     </div>
   </template>
   ```

3. From the checkout root, launch the matching Release package.
   This replaces the current GUI session and uses the real backend.

   ```sh
   MMLTK_STUDIO_SITE="$PWD/src/frontend/iced/site" ./mmltk --gui
   ```

4. In **Settings → Workspace layout**, select **Top action**. Check
   Start Training and Explore's export action. Verify tab order, scroll,
   narrow widths, dialogs and both themes. To change just this layout's
   appearance, append its own [stylesheet](studio-css.md#layout-stylesheets)
   after `common.scss` in the new entry.

### Layout document grammar

Keep the key unique and stable across label changes. Missing preferences
fall back to the first entry. Paths are relative to `layouts/` and listed
in order. Include each file once per list. Remove unused files.

Each choice needs a complete `shell` and `workspace`. Later templates
replace a whole region. Use one root `div` per template and each required
slot exactly once. Refer to [Shell](../src/frontend/iced/site/Shell.studio.html)
for navigation and utilities and [Panes](../src/frontend/iced/site/components/Panes.studio.html)
for context, setup, primary action and content. Keep a slot inside a
normal-flow group, even inside an overlay.

Use literal classes defined by the selected sheets. Keep expressions,
handlers, controllers and new widgets in compiled components. See the
[layout reader](../src/frontend/iced/studio-compiler/src/layout.rs) for
admission and [Stage](../src/frontend/iced/site/layouts/stage.studio.html)
for a drawer.

## Edit a real field

Open [Epochs](../src/frontend/iced/site/pages/Train/Epochs.studio.html).
The component derives a field from a training draft. The input uses that
same field for its identity and edit target.

```html
<input type="number" id={fieldId(epochs)} bind={epochs}
       disabled={!settings.editable} cadence="debounced" class="control" />
```

Try changing the caption on the enclosing label. For a new field preserve
the owner, stable identity, edit permission and cadence. Inspect focus,
keyboard input and saving independently.

### Where a change belongs

Use the nearest page for workflow-specific copy. Move shared visual
structure into a component. The Rust view supplies capabilities and
translates actions. The system that admits the operation owns its
validation. Follow the [application protocol](application-wire.md) for
missing generated values.

## File grammar

Outside `layouts/`, a `.studio.html` file describes one component with
a paired `<template>`. Add bindings, a controller or local styles as needed.
Import components and sheets relative to the file. Import assets from
the [asset root](../src/frontend/iced/assets). Keep files reachable from a
route or registered mount.

Use case-sensitive names, matching end tags or self-closing tags, and
double quotes for literals. Expressions use braces, including Boolean
attributes such as `disabled={true}`. Put display text in text elements.
The [parser](../src/frontend/iced/studio-compiler/src/parser.rs) checks
markup before [resolution](../src/frontend/iced/studio-compiler/src/resolve.rs)
checks types and targets.

### Extract a component

1. Move the shared template and local styles to a sibling file.
2. Declare values as props. Use a slot for caller-supplied content and
   a typed event to return a choice.
3. Import the component with an uppercase alias and pass only the values
   and capabilities it needs. Compare [Training data](../src/frontend/iced/site/pages/Train/TrainingData.studio.html)
   with [its toggle](../src/frontend/iced/site/pages/Train/TrainingToggle.studio.html).

## Bindings and expressions

Use a prop for a value, an input for a borrowed capability and a page
or global binding for an owner-scoped projection. Declare dependencies
before deriving another value. A field alias preserves the original
edit target. Reading a value during a redraw must leave application state
unchanged.

### Branches, lists and identity

Use an `if` branch for conditional content and a keyed `for` for dynamic
rows. Key a row by stable domain identity so focus and drafts follow
the item across reordering. [Navigation](../src/frontend/iced/site/components/Navigation.studio.html)
keys routes by feature. Local state ends at unmount. Retain a choice
explicitly only if its owner should remember it across mounts.

## Elements

Start with a group for layout and a text element for copy. Associate
a label with a control by using the same ID in the same template and
row. Use a button for activation. Keep menu, focus and dismissal behavior
with the foreground component. See [styles and layout](studio-css.md).

### Inputs

Bind reflected settings directly where possible. Use a typed callback
when a change requires a transaction. In a range editor, compare each
end with the other while retaining the native bounds.
[Augmentation controls](../src/frontend/iced/site/pages/Train/AugmentationGroup.studio.html)

## Actions and delivery

A view builds an action. Input invokes it. Wire a button to an available
action or to a local controller for disclosure. Pass a change value as
the last argument, as in [Train continuation](../src/frontend/iced/site/pages/Train/Continuation.studio.html).
Keep the control disabled when the owner cannot act.

### Pass a typed event

A child declares the event and emits a value. The caller supplies a
local action with a matching argument type and receives `$event`. Check
[compiler examples](../src/frontend/iced/studio-compiler/tests/compile.rs)
for optional handlers and signature mismatches.

### Follow a preset click

Trace the selected row through the [weights controller](../src/frontend/iced/src/studio/weights.rs)
and [model selection](../src/frontend/iced/src/view_model/model_selection.rs).
A local menu can close before the native owner accepts the selection.
Inspect the resulting state before starting work.

## Entry, native slots and assets

[App](../src/frontend/iced/site/App.studio.html) declares routes, assets
and the active outlet. A [native view](../src/frontend/iced/src/view)
supplies specialized content such as an image or plot. Keep slot identity
stable when moving surrounding controls. Rebuild after changing imported
files or assets.

## Preview local values

Use the [layout launch command](#add-a-workspace-layout) with an absolute
site path free of symlinks or parent traversal. Relaunch after each edit.
Omit `MMLTK_STUDIO_SITE` to return to the installed appearance.

Outside layouts, change only supported nonempty display literals and
[eligible style values](studio-css.md#previewable-values). Preserve the
rest of the source, including whitespace. Keep overrides small by adding
a final layout layer. Preview can save settings or start native work.

## Diagnose an edit

| Failure | Check |
| --- | --- |
| Unknown file, class or slot | Import path, catalog order, reachability and the complete replacement region |
| Type or capability error | Binding owner, argument type, edit target and action signature |
| Local preview rejected | Matching installed site, allowed literals and [preview constraints](../src/frontend/iced/studio-compiler/src/preview.rs) |
| Valid build, wrong interaction | Focus, clipping, foreground ownership, permission and target identity in [GUI inspection](gui-inspection.md) |

```sh
./mmltk --test browser-app -- --rust-package mmltk-studio-compiler
./mmltk --test browser-app -- --rust-package mmltk-browser-app --lib -- studio::
```

### Extending the boundary

Update the compiler, typed Iced owner and language guide together. Build
with `./mmltk --build`. Run `./mmltk --test browser-app` and check the
[packaged result](validation.md#studio-parity) for focus, clipping and
behavior across layouts.
