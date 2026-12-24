# Workspace layout atlas

[Train](#train) · [Validate](#validate) · [Predict](#predict) · [Export](#export) · [Live](#live) ·
[Annotate](#annotate) · [Explore](#explore) · [Overlays](#overlays) · [Capture index](#capture-index)

Use the packaged Iced workspace captures to find a control, follow a gesture into the application
or compare a rendered screen with its source. The [interaction reference](docs/gui-interaction.md) covers
behavior in depth. The [inspection guide](docs/gui-inspection.md) explains the instruments.

## Reading the evidence

The main examples are **Dock, dark, 1500 × 950 CSS pixels**, with UI scale
100% and device pixel ratio 1. Measured rectangles use logical pixels from
the top-left of the viewport. The examples describe one font configuration,
device list and set of drafts. Use the [capture index](#capture-index) to
find other sizes, themes and populated views. Conditional notes describe
behavior that depends on data, operation state or user input.

A [packaged comparison](docs/validation.md#studio-parity) pairs each
`frame.png` with `frame.layout.json`, `frame.html` and a normalized tree.
The inspector walks Iced operations. A button can have several observations,
and a single canvas can draw many shapes. Covered or disabled controls can
still have geometry. Use the PNG to confirm painting, the [inspector](docs/gui-inspection.md#layout-and-input)
to check focus and clipping, and the owning component to trace behavior.

Expand a page's tree to see its named observations, excluding shared
navigation. Indentation follows the nearest included named parent. The
brackets list indices in `nodes`. The first observation supplies
**x y width height**, rounded to a tenth. An asterisk marks no visible
intersection. Partly clipped controls retain full bounds. Numeric field IDs
are strings, annotated where available from the [generated settings bindings](docs/build.md#generated-bindings-and-dependency-maintenance).
Alternate trees show additional controls. Recheck dynamic IDs and CSS
coordinates before sending input.

| Main capture | Operations | With ID | Distinct IDs | Visible observations | Surface measured below |
| --- | ---: | ---: | ---: | ---: | --- |
| `train-dock-1500` | 883 | 221 | 134 | 533 | `train.metrics.plot` |
| `validate-dock-1500` | 496 | 98 | 63 | 489 | `validate.samples.atlas` |
| `predict-dock-1500` | 436 | 107 | 72 | 425 | `workflow.visual.workspace` |
| `export-dock-1500` | 348 | 71 | 49 | 341 | `workflow.visual.workspace` |
| `live-dock-1500` | 555 | 138 | 93 | 506 | `workflow.visual.workspace` |
| `annotate-dock-1500` | 333 | 76 | 50 | 324 | `annotation.workspace.surface` |
| `explore-dock-1500` | 414 | 81 | 55 | 402 | `explore.gallery.workspace` |

The three middle columns use 1500 × 950. The outer Dock examples use
1020 × 800 and 1920 × 1080. Sheet is light. Stage has its drawer closed.
The sizes describe the full surface before viewport clipping. The Validate
measurement covers the atlas beside the metrics table. Explore has
**View options** collapsed at 1020 and open in the wider examples.

| Surface | Dock 1020 | Dock 1500 | Sheet 1500 | Stage 1500 | Dock 1920 |
| --- | ---: | ---: | ---: | ---: | ---: |
| train | 515 × 289.7 | 857 × 482.1 | 788.6 × 443.6 | 1088 × 612 | 1143.6 × 643.3 |
| validate | 257.5 × 289.7 | 428.5 × 482.1 | 394.3 × 443.6 | 544 × 612 | 571.8 × 643.3 |
| predict | 515 × 289.7 | 857 × 482.1 | 788.6 × 443.6 | 1088 × 612 | 1143.6 × 643.3 |
| export | 515 × 289.7 | 857 × 482.1 | 788.6 × 443.6 | 1088 × 612 | 1143.6 × 643.3 |
| live | 535 × 300.9 | 877 × 493.3 | 820.6 × 461.6 | 1124 × 612.1 | 1163.6 × 654.5 |
| annotate | 535 × 617.8 | 877 × 767.8 | 820.6 × 779.8 | 1124 × 737.8 | 1163.6 × 897.8 |
| explore | 535 × 616 | 877 × 744 | 820.6 × 744 | 1124 × 700 | 1163.6 × 874 |

## Shell and navigation

[Shell](src/frontend/iced/site/Shell.studio.html) · [Destinations](src/frontend/iced/site/App.studio.html) ·
[Navigation](src/frontend/iced/site/components/Navigation.studio.html) ·
[Layout catalog](src/frontend/iced/site/layouts/index.studio.html) ·
[Panes](src/frontend/iced/site/components/Panes.studio.html) ·
[Sizing rules](docs/studio-css.md#layout-exports)

```text
Dock    routes and utilities
        setup     | work                           | inspector
        action    |                                |

Sheet   rail | workspace and current item                        action
             | setup        | work                 | inspector

Stage   routes and utilities
        Setup   workspace and current item                       action
        [drawer] over work                         | inspector
```

**Measured on Train at 1500 × 950.** Each separator occupies one pixel.
The work column includes its toolbar and scrollbar. The action size is the
outer frame. The inner button has a one-pixel inset.

| Layout | Navigation | Setup | Work | Inspector | Start Training |
| --- | --- | --- | --- | --- | --- |
| Dock | Top 52 | x 0, width 291 | x 292, width 877 | x 1170, width 330 | (18, 899), 255 × 38 |
| Sheet | Left 78, command row 58 | x 78, width 280.1 | x 359.1, width 820.6 | x 1180.8, width 319.2 | (1336, 9.5), 146 × 38 |
| Stage | Top 48, command row 52 | Closed | x 0, width 1124 | x 1125, width 375 | (1330, 56), 152 × 35 |

- `navigation.scroll` carries the seven destinations. Dock and Stage
  scroll horizontally. Sheet scrolls vertically. Status, connection,
  System Info and Settings stay outside the route scroller. Status is
  116 × 32 on the wide top bars and 70 × 32 on the rail and narrow bar.
  The two utility buttons are 32 × 32.
- In `train-dark-1019` the body viewport is 1019 wide. Its content keeps
  the same 225, 535 and 258 pane widths as `train-dark-1020`. Use
  `application.horizontal.scroll` for the body. Its scrollbar takes three
  pixels from the available height here.
- In `setup-train` at 1020 × 800, `workspace.setup.toggle` opens a 300 ×
  700 drawer at (0, 100). Setup scrolls from y 144 under the Close row.
  The covered work and inspector retain their bounds with input suspended.
  `workspace.setup.close` dismisses it in `dismiss-train`. Escape within
  the group also closes it after any focused child handles Escape.
- In the Sheet Live examples at 1500 × 950, UI scale 90% leaves logical
  space of 1666.7 × 1055.6. At 110% it leaves 1363.6 × 863.6. The
  preview changes from 917 × 515.8 to 741.7 × 417.2. Use `css` or
  `visible` when targeting a scaled control.

| Destination | Setup scroll | Center | Inspector scroll |
| --- | --- | --- | --- |
| Train, Validate, Predict, Export | `application.page.scroll` | `workflow.center.scroll` below a fixed title | `workflow.inspector.scroll` |
| Live, Annotate | `workflow.setup.scroll` | Fit-height viewer and local controls | `workflow.inspector.scroll` |
| Explore | `explore.pane.dataset_filters.scroll` | `explore.gallery.workspace` | `explore.pane.dataset_details.scroll` |

<details>
<summary>Measured tree · Navigation and Stage drawer</summary>

```text
Dock · train-dock-1500
- navigation.scroll  [9]  14 0 853.8 51
  - navigation.train  [16,17]  164.1 0 84.7 49
  - navigation.validate  [24,25]  254.8 0 102.9 49
  - navigation.predict  [32,33]  363.7 0 97.4 49
  - navigation.export  [40,41]  467.1 0 94 49
  - navigation.live  [48,49]  567.1 0 79.1 49
  - navigation.annotate  [56,57]  652.2 0 109.5 49
  - navigation.explore  [64,65]  767.7 0 100.1 49
- navigation.status  [74,75]  1225.7 9.5 116 32
- navigation.connection  [82]  1347.7 16.7 62.3 17.6
- navigation.system_info  [89,90]  1416 9.5 32 32
- navigation.settings  [97,98]  1454 9.5 32 32

Sheet · train-sheet-1500
- navigation.scroll  [9]  0 0 78 798.4
  - navigation.train  [16,17]  7 67 64 57
  - navigation.validate  [23,24]  7 129 64 57
  - navigation.predict  [30,31]  7 191 64 57
  - navigation.export  [37,38]  7 253 64 57
  - navigation.live  [44,45]  7 315 64 57
  - navigation.annotate  [51,52]  7 377 64 57
  - navigation.explore  [58,59]  7 439 64 57
- navigation.status  [66,67]  4 805.4 70 32
- navigation.connection  [71]  7.9 844.4 62.3 17.6
- navigation.system_info  [78,79]  23 869 32 32
- navigation.settings  [86,87]  23 908 32 32

Stage · train-stage-1500
- navigation.scroll  [9]  18 9 682.9 29
  - navigation.train  [16,17]  173.1 9 60.9 29
  - navigation.validate  [22,23]  239 9 78.8 29
  - navigation.predict  [28,29]  322.8 9 73 29
  - navigation.export  [34,35]  400.8 9 69.6 29
  - navigation.live  [40,41]  475.3 9 54.1 29
  - navigation.annotate  [46,47]  534.4 9 85.6 29
  - navigation.explore  [52,53]  625 9 75.8 29
- navigation.status  [60,61]  1221.7 7.5 116 32
- navigation.connection  [68]  1343.7 14.7 62.3 17.6
- navigation.system_info  [75,76]  1412 7.5 32 32
- navigation.settings  [83,84]  1450 7.5 32 32

Stage setup · setup-train
- workspace.setup.toggle  [104,105]  18 57.5 75.8 32
- workspace.setup.drawer  [727]  0 100 300 700
  - workspace.setup.close  [732,733]  227.1 105 54.9 34
  - workflow.setup  [738]  0 144 300 656
    - application.page.scroll  [740]  0 144 300 656
```

</details>

## How a control reaches the screen

The [router](src/frontend/iced/src/view/router.rs) supplies each route's content. The
[workflow frame](src/frontend/iced/site/components/EditorWorkspace.studio.html)
and [Explore frame](src/frontend/iced/site/pages/Explore/ExploreFrame.studio.html)
fill the shared [layout slots](docs/studio.md#layout-document-grammar). Follow a template's imports to the shared control, then find its typed action in
the owning Rust component. The [authoring guide](docs/studio.md) traces a field and selector.

[Application messages](src/frontend/iced/src/message.rs) ·
[Workflow owner](src/frontend/iced/src/app/workflows.rs) · [Wire contract](docs/application-wire.md) ·
[Presentation](docs/gui-interaction.md#reduction-publication-and-source-changes)

```text
pointer / key / wheel
    |
    +-> foremost eligible overlay -> dialog, status, picker or settings owner
    |
    +-> foreground page
          +-> local disclosure, hover, focus, scroll -------> next Iced view
          +-> edited setting -> draft -> validated patch -+
          +-> command -> current owner and admission -----+--> control WebSocket
          +-> workspace sample -> mapped source input ----+           |
                                                                      v
model <----- owner reduction <----- typed event / reply <----- native system
  |                                                               |
  +--> text, fields, progress, controls                            +-> image product
  |                                                               |   separate GPU handoff
  +--> selected source + matching metadata + retained surface <----+
                               |
                       Iced / WebGPU draw -> Firefox -> Wayland
```

A local change can repaint before any native work. Draft text can be temporarily incomplete. An explicit run
captures its inputs, waits for outstanding settings and required preparation, then asks for admission once.
A changed input or departure can cancel an unstarted request. Events and replies can cross. Pending work,
terminal results, retained image readiness and actual display are separate observations. Switching tabs does
not make another page's frame applicable.

**Shared components.** The Model header folds the whole section. The
preset name or shortened filename opens a floating catalog. Click its
selectable first line to copy the full name. Escape returns focus to the
name button. Task, license and a conditional artifact line precede Load
weights (Load artifact on Live).
Preparation state, progress and action depend on the workflow. Output combines Auto output and Browse
output. Automatic mode retains the manual choice. Browsing requires settled local edits and a valid native
dialog target. A blank automatic path by itself does not disable Browse. GPU lists reflect available
devices. The captured one-device case does not define a device limit. Floating precision options and
deployment graph precision serve different operations.

The [launch control](src/frontend/iced/site/components/RunAction.studio.html)
retains its frame as the verb changes. Watch the active button, busy outline
and any status message separately. Explore has its own export control.

## Train

[Page](src/frontend/iced/site/pages/Train.studio.html) · [Train controls](src/frontend/iced/site/pages/Train/) ·
[Train view](src/frontend/iced/src/view/train.rs) · [Dashboard](src/frontend/iced/src/view/metrics.rs) ·
[Advanced fields](src/frontend/iced/src/view/train/advanced.rs) · [Native training](docs/rfdetr-training.md)

**Setup.** The model name opens a floating menu grouped by task.
Rows show preset names and input resolutions. Load
weights opens the picker. Preparation and the Scratch, Transfer and
Resume controls precede Dataset. Compile dataset has its own progress
area. In `coco-options`, Compilation settings includes the built-in
dataset switch, source and destination, split inference, overwrite, dimensions,
resize and storage. Manual split selection permits an optional test
split. **COCO 2017** exposes [mask and extra image choices](docs/gui-interaction.md#dataset-compilation-controls).
[Training settings](src/frontend/iced/site/pages/Train/TrainingBasics.studio.html)
contains epochs, global batch, accumulation, execution lanes per worker
and desktop reserve per GPU. Start Training stays outside the scroller.

**Center.** Source, Charts and Plot settings sit above `train.metrics.plot`.
See `train-charts` and `train-plot-options` for metric families, axis, scale,
outliers and step frequency. With saved data, `chart-history` shows Latest
readings below the plot. The [dashboard](docs/gui-interaction.md#training-dashboard)
can display a different run while the live card follows training,
validation, selection evaluation or testing.

The aspect selector follows the dashboard. Scroll `workflow.center.scroll`
into Advanced training settings for batch calculations, logical lanes,
validation capacity, model recipe and optimizer, precision and encoder,
sampling, [augmentation](docs/gui-interaction.md#augmentation-controls),
loss weights, final model selection and deployment. Counts and caps apply
together. Changing recipe scope changes the target of subsequent edits.

**Measured plots.** At 1500 × 950 and 16:9, the first page shows Loss,
Learning rates, AP and Average recall. Page 2 holds Precision / recall / F1.
The one-pixel edge and gaps leave the following logical tile sizes in
`charts-<layout>-grid` and `charts-<layout>-expanded`. The same tile
bounds appear with the [current training run](docs/validation.md#training-chart-captures).

| Layout | Loss | Other first-page tiles | Expanded Loss |
| --- | ---: | ---: | ---: |
| Dark Dock | 427 × 239.5 | 427 × 239.5 in a 2 × 2 grid | 855 × 480.1 |
| Light Sheet | 786.6 × 246.7 | 261.5 × 193.9 below Loss | 786.6 × 441.6 |
| Dark Stage | 1086 × 365.4 | 361.3 × 243.6 below Loss | 1086 × 610 |

At 1122 × 880 and 110% UI scale, `training-charts-compact-110` shows two
stacked tiles measuring 513 × 143.3. Each title expands its tile. Open
**Legend** to toggle individual curves and **?** for input help. The
`plot.area.*` rectangle excludes headings, legend and axis labels. Read
the current tree for the instance suffix before targeting a plot.

**Inspector.** [Run summary and Plots](src/frontend/iced/site/pages/Train/MetricInspector.studio.html)
show the selected series and provide shortcuts to all nine chart toggles.
Output precedes Remote training and Compute. The remote
section starts folded on an idle draft with no offers. Open it to find
offers, start or stop remote training and reconcile requests. Local and
remote actions are independent. Compute lists devices, rank order and
training precision.

<details>
<summary>Measured tree · Train</summary>

```text
Train · train-dock-1500
- application.horizontal.scroll  [105]  0 52 1500 898
  - workspace.setup.drawer  [122]  0 52 291 834
    - workflow.setup  [126]  0 52 291 834
      - application.page.scroll  [128]  0 52 291 834
        - train.card.model  [132]  0 52 291 283.2
          - train.model.selector  [146]  18 98 255 110.6
            - train.model.divider  [150]  18 98 255 1
            - train.model.choose  [152,153]  18 99 255 38
            - train.card.model.artifact *  [163]  18 166.6 255 0
            - train.model.custom_weights  [164,165]  18 176.6 255 32
          - train.model.status  [168]  18 212.6 255 15.6
          - train.card.model.progress  [175]  18 232.2 255 1
          - train.model.action  [178,179]  18 237.2 255 32
          - train.model.from_scratch  [185,186]  21 281.7 71.6 25
          - train.model.continuation  [188]  94.6 280.2 175.4 28
            - train.model.transfer  [190,191]  94.6 280.2 86.7 28
            - train.model.resume  [194]  183.3 280.2 86.7 28
        - train.card.dataset  [198]  0 336.2 291 145.9
          - train.compile_dataset.progress *  [219]  18 426.1 255 0
            - train.dataset.progress.area *  [221]  18 426.1 255 0
          - train.compile_dataset  [222,223]  18 430.1 255 32
        - train.dataset.options  [228,229]  0 483.1 291 46
        - train.dataset.options.fields *  [234]  0 533.1 291 0
        - train.card.settings  [235]  0 534.1 291 287
          - 10189293436272666910 = workflows.train.request.epochs  [252,253]  149.5 580.1 123.5 28.2
          - 9720259070583460192 = workflows.train.request.batch_size  [258,259]  149.5 618.3 123.5 28.2
          - 18100077928142291976 = workflows.train.request.grad_accum_steps  [264,265]  149.5 656.5 123.5 28.2
          - 8320198609138360258 = workflows.train.request.execution_lanes  [270,271]  149.5 694.7 123.5 28.2
          - 1700845187073278336 = workflows.train.request.desktop_reserve_mib  [276,277]  149.5 732.9 123.5 28.2
  - train.primary  [281]  18 899 255 38
    - train.primary.start  [283,284]  19 900 253 36
  - workflow.workspace_and_advanced  [292]  292 52 877 898
    - workflow.center.scroll  [297]  292 100 877 850
      - workflow.workspace  [301]  292 100 874 590.1
        - train.metrics.sources  [311,312]  300.5 110 605.8 34
        - train.metrics.charts  [315,316]  912.3 110 123.4 34
        - train.metrics.display  [319,320]  1041.7 110 115.8 34
        - train.metrics.plot  [323]  300.5 150 857 482.1
        - workflow.workspace.aspect  [329]  302 642.1 854 38
          - workflow.aspect.widescreen  [334]  658.4 647.1 36.3 28
          - workflow.aspect.portrait  [339]  698.6 647.1 35.2 28
          - workflow.aspect.standard  [344]  737.8 647.1 30.6 28
          - workflow.aspect.photo  [349]  772.4 647.1 30.2 28
          - workflow.aspect.square  [354]  806.6 647.1 25.2 28
          - workflow.aspect.sixteen_ten  [359]  835.8 647.1 40.2 28
      - workflow.advanced  [364]  292 691.1 874 1617.4
        - train.card.advanced  [367]  292 691.1 874 1617.4
          - train.mode.SharedGradients  [390,391]  313 765.1 276 28
          - train.mode.Independent  [394,395]  591 765.1 276 28
          - train.mode.PeriodicAveraging  [398,399]  869 765.1 276 28
          - train.batch.automatic  [402,403]  310 802.1 838 17
          - train.batch.counts  [406,407]  310 846.1 838 32.2
          - train.batch.caps  [408,409]  310 884.3 838 32.2
          - train.batch.apply  [410]  310 922.5 838 32
          - train.advanced.training_fields *  [413]  310 958.5 838 52.2
            - train.rank_batch *  [419,420]  310 978.5 205 32.2
            - Train.false.effective_batch *  [424,425]  521 978.5 205 32.2
            - 18248446134964177231 = workflows.train.request.lanes *  [430,431]  732 982.5 205 28.2
            - train.aggregate_batch *  [435,436]  943 978.5 205 32.2
          - 6285946326450395720 = workflows.train.request.val_batch_size *  [450,451]  310 1114.7 838 28.2
          - 14677669326766110931 = workflows.train.request.validation_lanes *  [456,457]  310 1168.9 838 28.2
          - Train.true.effective_batch *  [461,462]  310 1223.1 838 32.2
          - train.recipe.options *  [465,466]  310 1295.3 838 32
          - train.recipe.fields *  [469]  310 1327.3 838 0
          - train.ema *  [476,477]  310 1373.3 275.3 48.2
          - 12652430365688741920 = workflows.train.request.freeze_encoder *  [479,480]  591.3 1373.3 275.3 48.2
          - 15740770665818380975 = workflows.train.request.unfreeze_encoder_last_epochs *  [486,487]  872.7 1393.3 275.3 28.2
          - train.balancing.Off *  [497,498]  310 1488.5 275.3 32
          - train.balancing.Stratified *  [501,502]  591.3 1488.5 275.3 32
          - train.balancing.RareRepeatsStratified *  [505,506]  872.7 1488.5 275.3 32
          - 9260491410329715600 = workflows.train.request.gpu_augmentation.enabled *  [512,513]  310 1547.5 275.3 48.2
          - 531502550318005181 = workflows.train.request.disable_augmentation_last_epochs *  [519,520]  591.3 1567.5 275.3 28.2
          - 1882889045754813749 = workflows.train.request.gpu_augmentation.perceptual_downscale *  [521,522]  872.7 1547.5 275.3 48.2
          - 14159630423228134018 = workflows.train.request.gpu_augmentation.geometry.probability *  [538,539]  310 1664.7 134.7 28.2
          - 4740389233177600491 = workflows.train.request.gpu_augmentation.geometry.min_strength *  [544,545]  450.7 1664.7 134.7 28.2
          - 4849513051514417089 = workflows.train.request.gpu_augmentation.geometry.max_strength *  [550,551]  591.3 1664.7 134.7 28.2
          - 16852430604773537762 = workflows.train.request.gpu_augmentation.resize.probability *  [561,562]  732 1664.7 134.7 28.2
          - 4654222364984551691 = workflows.train.request.gpu_augmentation.resize.min_strength *  [567,568]  872.7 1664.7 134.7 28.2
          - 9365799546134338273 = workflows.train.request.gpu_augmentation.resize.max_strength *  [573,574]  1013.3 1664.7 134.7 28.2
          - 8505368637200369155 = workflows.train.request.gpu_augmentation.color.probability *  [586,587]  310 1740.9 134.7 28.2
          - 4753681124126934392 = workflows.train.request.gpu_augmentation.color.min_strength *  [592,593]  450.7 1740.9 134.7 28.2
          - 15697238428808311034 = workflows.train.request.gpu_augmentation.color.max_strength *  [598,599]  591.3 1740.9 134.7 28.2
          - 7316044607615447990 = workflows.train.request.gpu_augmentation.noise.probability *  [609,610]  732 1740.9 134.7 28.2
          - 14008567742203660943 = workflows.train.request.gpu_augmentation.noise.min_strength *  [615,616]  872.7 1740.9 134.7 28.2
          - 10156539841710866333 = workflows.train.request.gpu_augmentation.noise.max_strength *  [621,622]  1013.3 1740.9 134.7 28.2
          - 14651454931112859439 = workflows.train.request.gpu_augmentation.blur.probability *  [634,635]  310 1817.1 134.7 28.2
          - 14125441209829235316 = workflows.train.request.gpu_augmentation.blur.min_strength *  [640,641]  450.7 1817.1 134.7 28.2
          - 14982933124781722766 = workflows.train.request.gpu_augmentation.blur.max_strength *  [646,647]  591.3 1817.1 134.7 28.2
          - 14968942273051409529 = workflows.train.request.gpu_augmentation.occlusion.probability *  [657,658]  732 1817.1 134.7 28.2
          - 16488846600015136322 = workflows.train.request.gpu_augmentation.occlusion.min_strength *  [663,664]  872.7 1817.1 134.7 28.2
          - 17632074630494945552 = workflows.train.request.gpu_augmentation.occlusion.max_strength *  [669,670]  1013.3 1817.1 134.7 28.2
          - 2807755393540068138 = workflows.train.request.gpu_augmentation.copy_paste_probability *  [681,682]  310 1893.3 416 28.2
          - 7629088031982825613 = workflows.train.request.training_supervision.assignment *  [697]  310 2049.5 838 32
            - train.advanced.assignment.match_free *  [702]  397.5 2049.5 89.4 32
          - 12111371657136431251 = workflows.train.request.training_supervision.denoising.enabled *  [707]  310 2085.5 838 17
          - train.final.default *  [717,718]  310 2148.5 162.8 32
          - train.final.Off *  [721,722]  478.8 2148.5 162.8 32
          - train.final.Uniform *  [725,726]  647.6 2148.5 162.8 32
          - train.final.Explicit *  [729,730]  816.4 2148.5 162.8 32
          - train.final.ValidationGreedy *  [733,734]  985.2 2148.5 162.8 32
          - deployment.enabled *  [749,750]  310 2266.5 838 22
  - workflow.diagnostics  [752]  1170 52 330 898
    - workflow.inspector.scroll  [754]  1170 52 330 898
      - train.card.summary  [762]  1170 52 330 108
      - train.card.plots  [781]  1170 161 330 328
        - train.plots.Loss  [794,795]  1188 207 294 22
        - train.plots.LearningRate  [797,798]  1188 237 294 22
        - train.plots.Errors  [800,801]  1188 267 294 22
        - train.plots.Ap  [803,804]  1188 297 294 22
        - train.plots.AverageRecall  [806,807]  1188 327 294 22
        - train.plots.Confidence  [809,810]  1188 357 294 22
        - train.plots.Area  [812,813]  1188 387 294 22
        - train.plots.Throughput  [815,816]  1188 417 294 22
        - train.plots.Gpu  [818,819]  1188 447 294 22
      - train.card.output  [821]  1170 490 330 130
        - train.output.browse  [839,840]  1188 568 294 32
      - train.card.remote  [845]  1170 621 330 46
      - train.card.gpu  [855]  1170 668 330 177
        - train.gpu.device.0  [868]  1188 714 294 34
        - train.precision.fp32  [873,874]  1188 790 94 16
        - train.precision.fp16  [876,877]  1288 790 94 16
        - train.precision.bf16  [879,880]  1388 790 94 16

Presets · model-dropdown (Dock, light, 1500 × 1100)
- train.model.presets  [895]  18 141 255 597.6
  - train.model.choose.preset.rf-detr-nano  [907,908]  27 193.6 237 30
  - train.model.choose.preset.rf-detr-small  [914,915]  27 223.6 237 30
  - train.model.choose.preset.rf-detr-medium  [921,922]  27 253.6 237 30
  - train.model.choose.preset.rf-detr-large  [928,929]  27 283.6 237 30
  - train.model.choose.preset.rf-detr-atto  [935,936]  27 313.6 237 30
  - train.model.choose.preset.rf-detr-femto  [942,943]  27 343.6 237 30
  - train.model.choose.preset.rf-detr-pico  [949,950]  27 373.6 237 30
  - train.model.choose.preset.rf-detr-xlarge  [956,957]  27 403.6 237 30
  - train.model.choose.preset.rf-detr-xxlarge  [963,964]  27 433.6 237 30
  - train.model.choose.preset.rf-detr-seg-nano  [976,977]  27 491.6 237 30
  - train.model.choose.preset.rf-detr-seg-small  [983,984]  27 521.6 237 30
  - train.model.choose.preset.rf-detr-seg-medium  [990,991]  27 551.6 237 30
  - train.model.choose.preset.rf-detr-seg-large  [997,998]  27 581.6 237 30
  - train.model.choose.preset.rf-detr-seg-xlarge  [1004,1005]  27 611.6 237 30
  - train.model.choose.preset.rf-detr-seg-xxlarge  [1011,1012]  27 641.6 237 30
  - train.model.choose.preset.rf-detr-keypoint-preview  [1024,1025]  27 699.6 237 30

Compilation · coco-options (Dock, light, 1500 × 1100)
- train.dataset.benchmark_override  [247,248]  18 566.3 252 17
- train.dataset.benchmark_choices  [250]  18 583.3 252 230
  - train.dataset.benchmark.coco  [255,256]  18 587.3 252 17
  - train.dataset.benchmark.custom  [258,259]  18 608.3 252 17
  - train.dataset.benchmark.coconut  [261,262]  18 629.3 252 17
  - train.dataset.coco.train_masks  [267,268]  34 670.3 236 17
  - train.dataset.coco.val_masks  [270,271]  34 691.3 236 17
  - train.dataset.coco.unlabeled  [276,277]  34 736.3 236 17
  - train.dataset.coco.objects365  [279,280]  34 757.3 236 17
  - train.dataset.coconut_options  [283]  18 793.3 252 20
    - train.dataset.coconut.recover_dropped_masks  [287,288]  34 797.3 236 16
- train.dataset.benchmark_divider  [290]  18 824.3 252 9
- train.dataset.source  [295]  18 844.3 252 52.2
  - 14868759843682827449 = workflows.train.dataset_source_dir  [300,301]  18 864.3 252 32.2
- train.dataset.browse  [302]  18 900.5 252 32
- train.dataset.compiled_directory  [305]  18 936.5 252 52.2
  - 8077959042701160657 = workflows.train.compiled_dataset_dir  [310,311]  18 956.5 252 32.2
- train.dataset.browse_compiled  [312,313]  18 992.7 252 32
- train.dataset.infer_splits  [316,317]  18 1028.7 252 22
- train.dataset.splits *  [319]  18 1050.7 252 168.6
  - 15246778904930685162 = workflows.train.request.train_compiled_path *  [326,327]  18 1074.7 252 32.2
  - 9574923579621972711 = workflows.train.request.val_compiled_path *  [331,332]  18 1130.9 252 32.2
  - 17727843521861377652 = workflows.train.request.test_compiled_path *  [336,337]  18 1187.1 252 32.2
- train.dataset.overwrite *  [338]  18 1219.3 252 26
  - train.dataset.overwrite.toggle *  [340,341]  18 1223.3 252 22
- train.dataset.dimensions_divider *  [343]  18 1256.3 252 9
- train.dataset.compile_dimensions *  [348]  18 1276.3 252 22
- train.dataset.resize.stretch *  [353,354]  18 1302.3 71.5 17
- train.dataset.resize.letterbox *  [356,357]  93.5 1302.3 87 17
- train.dataset.resampling.native *  [362,363]  18 1342.3 123 50
- train.dataset.resampling.perceptual *  [366,367]  147 1342.3 123 50
- train.dataset.resampling.torch *  [370,371]  18 1398.3 123 50
- train.dataset.resampling.torch_antialias *  [374,375]  147 1398.3 123 50
- train.dataset.compile_size *  [378]  18 1448.3 252 0
- train.dataset.tensor *  [380,381]  18 1459.3 252 17

Charts · train-charts
- train.metrics.selector  [323]  300.5 150 857 72
  - train.metrics.group.Training  [329,330]  306.5 156 206.8 32
  - train.metrics.group.Evaluation  [333,334]  519.3 156 206.8 32
  - train.metrics.group.Performance  [337,338]  732 156 206.8 32
  - train.metrics.reset  [341,342]  944.8 156 206.8 32
  - train.metrics.visible.Loss  [346,347]  306.5 194 206.8 22
  - train.metrics.visible.LearningRate  [349,350]  519.3 194 206.8 22
  - train.metrics.visible.Errors  [352,353]  732 194 206.8 22

Plot settings · train-plot-options
- train.metrics.selector  [323]  300.5 150 857 60.2
  - train.metrics.epoch  [328,329]  306.5 156 206.8 48.2
  - train.metrics.log  [331,332]  519.3 156 206.8 48.2
  - train.metrics.ignore_outliers  [334,335]  732 156 206.8 48.2
  - train.metrics.step_frequency  [343,344]  944.8 176 112 28.2

Saved evaluations · charts-dock-grid
- train.metrics.chart.Loss  [330]  301.5 151 427 239.5
  - train.metrics.expand.Loss  [336,337]  315.5 165 399 22
  - plot.legend.1  [344,345,346]  315.5 190 377 18
  - plot.help.1  [352,353,354]  696.5 190 18 18
  - plot.area.1  [372]  361.5 211 353 140.2
- train.metrics.chart.LearningRate  [389]  729.5 151 427 239.5
- train.metrics.chart.Ap  [446]  301.5 391.5 427 239.5
- train.metrics.chart.AverageRecall  [505]  729.5 391.5 427 239.5
- train.metrics.page.0  [566,567]  739.1 638.1 23.3 32
- train.metrics.page.1  [570,571]  768.4 638.1 25.9 32
- train.metrics.readings  [574]  300.5 676.1 857 602.4

Saved history · chart-history
- train.metrics.readings  [488]  300.5 676.1 857 207.6
```

</details>

## Validate

[Page](src/frontend/iced/site/pages/Validate.studio.html) · [Validate controls](src/frontend/iced/site/pages/Validate/) ·
[Validate view](src/frontend/iced/src/view/validate.rs) ·
[Results](src/frontend/iced/src/view/validate/results.rs) ·
[Atlas](src/frontend/iced/src/view/validate/samples.rs) ·
[Preview rules](docs/gui-interaction.md#validation-workspace-and-shared-viewer)

**Setup.** Model precedes Validation dataset. Choose dataset overrides
the inherited validation split. Deployment and Validation settings follow
inside the same scroller. Batch size, effective batch, Validate lanes and
preview confidence are in Validation settings. Start Validation occupies
the shared action slot.

**Center.** The COCO table and Samples share the first row. The
independently scrollable table highlights mAP 50:95. Its columns and
recall caps depend on the result. The 8:9 sample atlas on the right
shows two columns and three rows. Ground truth and Detections sit below
it. Both layers retain their Labels, Boxes, Masks and Skeletons choices.
Joint uncertainty has its own control. Window height limits the grid size
before the center begins scrolling.

**Inspector.** Output lists the report, samples directory and selected
sample paths when available. Compute follows it.

```text
COCO metrics       Samples
+-------------+    +---------+---------+
| mAP 50:95   |    |    1    |    2    |    click occupied tile
| AP50, AP75  |    +---------+---------+               |
| AP by area  |    |    3    |    4    |               v
| AR by cap   |    +---------+---------+    Previous < Detail > Next
| AR by area  |    |    5    |    6    |               |
+-------------+    +---------+---------+ <----------- Close
                   Ground truth / Detections
```

**Conditional.** Selecting a displayed sample opens Detail over the
preview. Previous and Next move between available samples. Fit, Original,
pan, zoom, upscale, overlays and Open in Annotation
address that sample. Annotation receives ground truth. Closing returns to
the retained atlas, which can keep receiving samples. Display confidence
changes the preview independently of evaluation and metrics.

<details>
<summary>Measured tree · Validate</summary>

```text
Validate · validate-dock-1500
- application.horizontal.scroll  [105]  0 52 1500 898
  - workspace.setup.drawer  [122]  0 52 291 834
    - workflow.setup  [126]  0 52 291 834
      - application.page.scroll  [128]  0 52 291 834
        - validate.card.model  [134]  0 52 291 237.2
          - validate.model.selector  [148]  18 98 255 110.6
            - validate.model.divider  [152]  18 98 255 1
            - validate.model.choose  [154,155]  18 99 255 38
            - validate.card.model.artifact *  [165]  18 166.6 255 0
            - validate.model.custom_weights  [166,167]  18 176.6 255 32
          - validate.model.status  [170]  18 212.6 255 15.6
          - validate.card.model.progress  [177]  18 232.2 255 1
          - validate.model.action  [180,181]  18 237.2 255 32
        - validate.card.inputs  [184]  0 290.2 291 140.6
          - dialog.7609709453883983869  [201,202]  18 374.8 255 32
        - deployment.enabled  [217,218]  18 477.8 255 22
        - workflow.advanced  [220]  0 520.8 291 204.4
          - 1574028370789107890 = workflows.validate.request.batch_size  [239,240]  18 606.8 124.5 28.2
          - Validate.false.effective_batch  [244,245]  148.5 602.8 124.5 32.2
          - 3071526856662022145 = workflows.validate.request.lanes  [250,251]  18 677 124.5 28.2
          - 13565715568148021563 = workflows.validate.display.confidence_threshold  [256,257]  148.5 677 124.5 28.2
  - validate.primary  [260]  18 899 255 38
    - validate.primary.start  [262,263]  19 900 253 36
  - workflow.workspace_and_advanced  [271]  292 52 877 898
    - workflow.center.scroll  [276]  292 100 877 850
      - workflow.workspace  [280]  292 100 877 650.1
        - validate.results.table  [290]  302 158 428.5 482.1
          - validate.results.metrics.scroll  [294]  306 158 417.5 482.1
        - validate.samples.atlas  [366]  730.5 158 428.5 482.1
        - validate.gt.group  [397]  730.5 650.1 253.7 35
          - validate.gt.layer  [400,401]  730.5 650.1 253.7 17
          - validate.gt.labels  [404,405]  730.5 670.1 55.1 15
          - validate.gt.boxes  [407,408]  791.6 670.1 52.4 15
          - validate.gt.masks  [410,411]  850 670.1 54.8 15
          - validate.gt.keypoints  [413,414]  910.8 670.1 73.3 15
        - validate.pred.group  [416]  730.5 705.1 253.7 35
          - validate.pred.layer  [419,420]  730.5 705.1 253.7 17
          - validate.pred.labels  [423,424]  730.5 725.1 55.1 15
          - validate.pred.boxes  [426,427]  791.6 725.1 52.4 15
          - validate.pred.masks  [429,430]  850 725.1 54.8 15
          - validate.pred.keypoints  [432,433]  910.8 725.1 73.3 15
        - validate.uncertainty  [435,436]  1004.2 714.1 135.7 17
  - workflow.diagnostics  [438]  1170 52 330 898
    - workflow.inspector.scroll  [440]  1170 52 330 898
      - validate.card.output  [446]  1170 52 330 130
        - validate.output.browse  [464,465]  1188 130 294 32
      - validate.card.gpu  [470]  1170 183 330 139
        - validate.gpu.device.0  [483]  1188 229 294 34
        - validate.precision.fp32  [487,488]  1188 286 94 16
        - validate.precision.fp16  [490,491]  1288 286 94 16
        - validate.precision.bf16  [493,494]  1388 286 94 16
```

</details>

## Predict

[Page](src/frontend/iced/site/pages/Predict.studio.html) · [Predict controls](src/frontend/iced/site/pages/Predict/) ·
[Predict view](src/frontend/iced/src/view/predict.rs) ·
[Source and output behavior](docs/rfdetr-workflows.md#incremental-prediction)

**Setup.** Model precedes Source. Select the input type and open the
picker. Deployment and Prediction settings follow. The latter contains
Skeletons, Joint uncertainty, read-only Batch size 1, effective batch,
Predict lanes and Preview threshold. Image input adds resize options.
Run Predict is separate from video transport.

**Center.** The waiting surface sits above Basic, Fast, Neural and
Open in Annotation.

**Inspector.** Output and its save choices sit above Compute. Inactive
disclosures can retain zero-height IDs. Switching source preserves each
mode's choices.

| Capture | Source and center | Output |
| --- | --- | --- |
| `predict-dock-1500` | Compiled dataset | Save samples by Percent or Total, inspect count, save JSON |
| `predict-image` | Image file, resize method below settings | Save sample and JSON |
| `predict-video` | Video file, Pause video and Stop prediction | Samples or Full video, sample count where applicable, JSON |

**Conditional.** Inspection belongs to the selected source revision. Pause
becomes Resume for a paused job. Saving uses the captured choices. A partial
MKV can survive interruption. Check final settlement for the finished file.

<details>
<summary>Measured tree · Predict</summary>

```text
Predict · predict-dock-1500
- application.horizontal.scroll  [105]  0 52 1500 898
  - workspace.setup.drawer  [122]  0 52 291 834
    - workflow.setup  [126]  0 52 291 834
      - application.page.scroll  [128]  0 52 291 834
        - predict.card.model  [134]  0 52 291 237.2
          - predict.model.selector  [148]  18 98 255 110.6
            - predict.model.divider  [152]  18 98 255 1
            - predict.model.choose  [154,155]  18 99 255 38
            - predict.card.model.artifact *  [165]  18 166.6 255 0
            - predict.model.custom_weights  [166,167]  18 176.6 255 32
          - predict.model.status  [170]  18 212.6 255 15.6
          - predict.card.model.progress  [177]  18 232.2 255 1
          - predict.model.action  [180,181]  18 237.2 255 32
        - predict.card.inputs  [184]  0 290.2 291 196.2
          - predict.source.compiled  [199,200]  21 339.2 81.7 28
          - predict.source.image  [203,204]  104.7 339.2 81.7 28
          - predict.source.video  [207,208]  188.3 339.2 81.7 28
          - 13983369556148956396 = workflows.predict.source.compiled_path  [215,216]  18 394.2 255 32.2
          - dialog.13983369556148956396  [217,218]  18 430.4 255 32
        - deployment.enabled  [233,234]  18 533.4 255 22
        - workflow.advanced  [236]  0 576.4 291 276.8
          - predict.keypoints  [251,252]  18 622.4 255 22
          - predict.uncertainty  [254,255]  18 650.4 255 22
          - predict.batch_size  [261,262]  149.5 680.4 123.5 32.2
          - Predict.false.effective_batch  [266,267]  149.5 720.6 123.5 32.2
          - 12697063560393625272 = workflows.predict.request.lanes  [272,273]  149.5 760.8 123.5 28.2
          - 17948709300314745100 = workflows.predict.request.threshold  [278,279]  149.5 797 123.5 28.2
          - predict.resampling *  [280]  18 833.2 255 0
  - predict.primary  [283]  18 899 255 38
    - predict.primary.start  [285,286]  19 900 253 36
  - workflow.workspace_and_advanced  [294]  292 52 877 898
    - workflow.center.scroll  [299]  292 100 877 850
      - workflow.workspace  [303]  292 100 877 568.1
        - workflow.visual.workspace  [308]  302 110 857 482.1
        - predict.upscale.basic  [325]  373.2 609.1 42.7 28
        - predict.upscale.fast  [328]  419.9 609.1 35.8 28
        - predict.upscale.neural  [331]  459.7 609.1 49.3 28
        - predict.annotate  [334]  1005.1 607.1 135.9 32
  - workflow.diagnostics  [337]  1170 52 330 898
    - workflow.inspector.scroll  [339]  1170 52 330 898
      - predict.card.output  [345]  1170 52 330 313.2
        - predict.output.browse  [364,365]  1188 130 294 32
        - predict.save.image.section *  [372]  1188 179 294 0
        - predict.save.compiled.section  [373]  1188 183 294 132.2
          - predict.save.compiled  [376,377]  1188 183 294 22
          - predict.save.compiled.options  [379]  1188 209 294 106.2
            - predict.save.percent  [384,385]  1191 212 143 28
            - predict.save.total  [388,389]  1336 212 143 28
            - predict.save.percent.value  [392]  1188 247 294 28.2
              - 8243475744852420561 = workflows.predict.saving.compiled_percent  [398,399]  1339 247 143 28.2
            - predict.save.total.value *  [400]  1188 279.2 294 0
            - predict.save.inspect  [401]  1188 283.2 294 32
        - predict.save.video.section *  [404]  1188 319.2 294 0
        - predict.save.json.options  [405]  1188 323.2 294 22
          - predict.save.json  [407,408]  1188 323.2 294 22
      - predict.card.gpu  [410]  1170 366.2 330 139
        - predict.gpu.device.0  [423]  1188 412.2 294 34
        - predict.precision.fp32  [427,428]  1188 469.2 94 16
        - predict.precision.fp16  [430,431]  1288 469.2 94 16
        - predict.precision.bf16  [433,434]  1388 469.2 94 16

Image · predict-image
- 8479137234372904519 = workflows.predict.source.single_image_path  [215,216]  18 394.2 255 32.2
- dialog.8479137234372904519  [217,218]  18 430.4 255 32
- predict.resampling.native  [285,286]  18 852.2 124.5 32
- predict.resampling.torch  [289,290]  148.5 852.2 124.5 32
- predict.resampling.torch_antialias  [293,294]  18 890.2 124.5 50
- predict.save.image  [390,391]  1188 179 294 22

Video · predict-video
- 8537909668349541807 = workflows.predict.source.video_file_path  [215,216]  18 394.2 255 32.2
- dialog.8537909668349541807  [217,218]  18 430.4 255 32
- predict.pause  [318]  302 592.1 425.5 32
- predict.stop  [321]  733.5 592.1 425.5 32
- predict.save.video  [384,385]  1188 187 294 22
- predict.save.video.options  [387]  1188 213 294 38
  - predict.save.video.samples  [392,393]  1191 216 143 28
  - predict.save.video.full  [396,397]  1336 216 143 28
  - predict.save.video.count *  [400]  1188 251 294 0
```

</details>

## Export

[Page](src/frontend/iced/site/pages/Export.studio.html) · [Export controls](src/frontend/iced/site/pages/Export/) ·
[Export view](src/frontend/iced/src/view/export.rs) ·
[Deployment precision](docs/rfdetr-workflows.md#deployment-precision)

**Setup.** Model precedes Output formats with separate ONNX and
TensorRT switches. Deployment provides graph precision, fixed batch or
profile optimum and maximum dynamic batch. Scroll Setup for ONNX
packaging, including ONNX opset and Simplify ONNX. Run Export stays
in the primary action slot.

**Center.** The waiting surface shares Predict's bounds. The inspector
holds Output and Compute.

**Conditional.** Select at least one output. Changing formats preserves
prepared weights. Mixed precision requires calibration input. Check launch
availability, the destination and native result separately.

<details>
<summary>Measured tree · Export</summary>

```text
Export · export-dock-1500
- application.horizontal.scroll  [105]  0 52 1500 898
  - workspace.setup.drawer  [122]  0 52 291 834
    - workflow.setup  [126]  0 52 291 834
      - application.page.scroll  [128]  0 52 291 834
        - export.card.model  [134]  0 52 291 237.2
          - export.model.selector  [148]  18 98 255 110.6
            - export.model.divider  [152]  18 98 255 1
            - export.model.choose  [154,155]  18 99 255 38
            - export.card.model.artifact *  [165]  18 166.6 255 0
            - export.model.custom_weights  [166,167]  18 176.6 255 32
          - export.model.status  [170]  18 212.6 255 15.6
          - export.card.model.progress  [177]  18 232.2 255 1
          - export.model.action  [180,181]  18 237.2 255 32
        - export.card.formats  [184]  0 290.2 291 92
          - export.format.onnx  [198,199]  18 336.2 124.5 22
          - export.format.tensorrt  [201,202]  148.5 336.2 124.5 22
        - deployment.precision.Float32  [219,220]  21 455.2 81.7 46
        - deployment.precision.Float16  [223]  104.7 455.2 81.7 46
        - deployment.precision.MixedInt8Float16  [226,227]  188.3 455.2 81.7 46
        - 15600841990940464980 = workflows.export_state.deployment.batch_size  [234,235]  149.5 512.2 123.5 28.2
        - 9249976881233281111 = workflows.export_state.deployment.maximum_batch_size  [240,241]  149.5 548.4 123.5 28.2
        - workflow.advanced  [242]  0 597.6 291 124.2
          - export.packaging.options  [245]  0 597.6 291 124.2
            - 6250221462992614121 = workflows.export_state.opset_version  [262,263]  149.5 643.6 123.5 28.2
            - export.simplify  [264,265]  18 679.8 255 22
  - export.primary  [269]  18 899 255 38
    - export.primary.start  [271]  19 900 253 36
  - workflow.workspace_and_advanced  [279]  292 52 877 898
    - workflow.center.scroll  [284]  292 100 877 850
      - workflow.workspace  [288]  292 100 877 502.1
        - workflow.visual.workspace  [292]  302 110 857 482.1
  - workflow.diagnostics  [301]  1170 52 330 898
    - workflow.inspector.scroll  [303]  1170 52 330 898
      - export.card.output  [309]  1170 52 330 130
        - export.output.browse  [327,328]  1188 130 294 32
      - export.card.gpu  [333]  1170 183 330 100
        - export.gpu.device.0  [346]  1188 229 294 34
```

</details>

## Live

[Page](src/frontend/iced/site/pages/Live.studio.html) · [Live controls](src/frontend/iced/site/pages/Live/) ·
[Live composition](src/frontend/iced/src/view/live.rs) ·
[Crop editor](src/frontend/iced/src/view/live/crop_editor.rs) ·
[Classes](src/frontend/iced/src/view/live/classes.rs) · [Policies and collection](docs/live-samples.md) ·
[Timing](docs/gui-interaction.md#reading-live-ttd)

**Setup.** The 291 × 834 scroller leaves 288 pixels for cards. Capture
starts at y 52 and contains profiles, Screen or Video, frame rate and
Enable model. Model at y 391.2 contains the model chooser, Load artifact,
engine, precision and confidence. Scroll to Compute at y 877.4 and
Tracking at y 978.4. The Start Live frame stays at y 899. The idle
example has the model off.

**Center.** Live preview and Fit occupy the 48-pixel toolbar. The waiting
image extends from (292, 100) to (1169, 593.3). The Crop row underneath is
48 high. Its 122 × 32.2 selector and two 32 × 32 buttons have four-pixel
gaps. Labels, Boxes, Masks, Opacity (%), Skeletons, Neon masks, Upscale
and Annotate follow. The 66-pixel `live.secondary.scroll` at y 718.5
contains Hold frame, Hold next, Resume, Keep and Refine.

**Active video measurements.** The separate inspector captures in
`build/validation/live-repair/idle8/` use a 16:9 source and a 3:1 processed
image. Source, Full and Half share a row. Source and negotiated rate both
read 120 fps. The geometry below measures the picture itself.

| Capture | Window | Picture (x, y), width × height | Crop toolbar y |
| --- | --- | --- | ---: |
| `preview` | 1500 × 1100 | (292, 100), 877 × 493.3 | 593.3 |
| `running` | 1500 × 1100 | (292, 100), 877 × 292.3 | 392.3 |
| `short` | 2560 × 760 | (797.3, 100), 833.4 × 468.8 | 568.8 |
| `shortProcessing` | 2560 × 760 | (510.8, 100), 1406.4 × 468.8 | 568.8 |

In `shortProcessing`, `live.annotate` reads **Hold and annotate** at
(1950.4, 656), 130.6 × 32. The hold strip spans y 694–760. **Hold frame**
selects the drawn analysis. **Hold and annotate** waits for a new one.
[Import behavior](docs/gui-interaction.md#hold-and-annotate)

**Conditional crop flow.** Editing fits the full source. Scroll the strip
horizontally to reach geometry. Reset and Apply stay on the right during
editing, with Undo and Edit crops there during processing. Width and height
are source pixels. X and Y are signed center offsets. If Apply fails, the
draft remains editable. Reset restores the admitted layout. Undo can
restore one prior change while the geometry matches.

```text
Start → monitor choice or camera → source geometry → edit rectangles
                                         ↑                ↓
                                    Edit crops ← Apply and save
                                                   ↓
                                 regions or full source → raw display
                                                   ↓
                                 per-crop analysis → stitch → track → policies
```

[Crop and capture rules](docs/gui-interaction.md#live-capture-and-analysis)
cover fit, gesture, admission and display behavior.

**Inspector.** Frame timing occupies y 52–320. Its `live.ttd.average`
and `live.ttd.compact` controls share the heading area and can wrap below
the title. Dashes reserve unavailable quantities. Screen estimates carry
an approximation mark. The four tool choices follow at y 321.

| Capture | Controls and interaction |
| --- | --- |
| `live-class-open` | Search, ordering and In frame. Class 0's editor is at (1188, 446.2), 291 × 324.4, above the name grid at y 778.6. Choose a class to inspect threshold, maximum, stacking and assist. |
| `live-class-last` | Scrolling the inspector by 974.6 brings class 79 to y 1052 in the 1100-high example. |
| `live-regions` | Draw class rectangle, Draw background, Save FPs and saved count. A different source or crop invalidates a drag. |
| `live-assist` | Choose overlay, edit ordered layers and opacity, then save or discard. Preview is independent of committed policy. |
| `live-samples` | Choose saved size, resize geometry, bin and destination. Apply a crop to collect background samples. Continuous collection has separate start and stop controls. |

<details>
<summary>Measured tree · Live</summary>

```text
Live · live-dock-1500
- application.horizontal.scroll  [105]  0 52 1500 898
  - workspace.setup.drawer  [122]  0 52 291 834
    - workflow.setup  [126]  0 52 291 834
      - workflow.setup.scroll  [128]  0 52 291 834
        - live.card.capture  [132]  0 52 288 338.2
          - live.card.profiles  [144]  18 98 252 91.4
            - live.profile.label  [146]  18 98 252 15
            - live.profile.select  [149,150]  18 119 180 32.2
            - live.profile.load  [151]  204 119.1 66 32
            - live.profile.name  [155,156]  18 157.2 180 32.2
            - live.profile.save  [157]  204 157.3 66 32
          - live.source.screen  [164,165]  21 203.4 122 28
          - live.source.video_device  [169,170]  145 203.4 122 28
          - live.rate.source  [178,179]  89.9 245.4 177.1 28
          - live.rate.custom  [183,184]  18 284.4 216 32.2
          - live.rate.apply  [186,187]  238 284.5 32 32
          - live.analysis.enabled  [192]  18 348.2 252 22
        - live.card.model  [196]  0 391.2 288 485.2
          - live.model.selector  [210]  18 437.2 252 110.6
            - live.model.divider  [214]  18 437.2 252 1
            - live.model.choose  [216,217]  18 438.2 252 38
            - live.card.model.artifact *  [227]  18 505.8 252 0
            - live.model.custom_weights  [228,229]  18 515.8 252 32
          - live.engine.native  [236,237]  21 581.8 80.7 28
          - live.engine.onnx  [240,241]  103.7 581.8 80.7 28
          - live.engine.tensorrt  [244,245]  186.3 581.8 80.7 28
          - deployment.precision.Float32  [252,253]  21 646.8 80.7 46
          - deployment.precision.Float16  [256]  103.7 646.8 80.7 46
          - deployment.precision.MixedInt8Float16  [259,260]  186.3 646.8 80.7 46
          - 6749343261999035881 = workflows.live.request.deployment.batch_size  [267,268]  148 703.8 122 28.2
          - 1764379260302551350 = workflows.live.request.deployment.maximum_batch_size  [273,274]  148 740 122 28.2
          - 9715632660172039499 = workflows.live.display.confidence  [279,280]  148 776.2 122 28.2
          - live.model.progress *  [282]  18 812.4 252 0
        - live.card.gpu  [283]  0 877.4 288 100
          - live.gpu.device.0 *  [296]  18 923.4 252 34
        - live.card.tracking *  [298]  0 978.4 288 174.2
          - live.tracking.enabled *  [311]  18 1024.4 252 22
          - live.tracking.smooth *  [315]  18 1054.4 252 22
          - 11520005669448321603 = workflows.live.display.tracking.history_frames *  [324,325]  18 1104.4 123 28.2
          - 12773530715495317101 = workflows.live.display.tracking.lost_frames *  [330,331]  147 1104.4 123 28.2
  - live.primary  [334]  18 899 255 38
    - live.primary.start  [336,337]  19 900 253 36
  - workflow.workspace_and_advanced  [345]  292 52 877 898
    - workflow.workspace  [347]  292 52 877 898
      - live.preview.toolbar  [351]  292 52 877 48
        - live.fit  [355,356]  1123 60 32 32
      - workflow.visual.workspace  [360]  292 100 877 493.3
      - live.crop.toolbar  [369]  292 593.3 877 48
        - live.crop.strip  [371]  306 599.3 849 42
          - live.crop.select  [378]  306 599.3 122 32.2
          - live.crop.add  [380,381]  432 599.4 32 32
          - live.crop.remove  [384,385]  468 599.4 32 32
      - live.labels  [394,395]  306 653.9 55.1 15
      - live.boxes  [397,398]  367.1 653.9 52.4 15
      - live.masks  [400,401]  425.5 653.9 54.8 15
      - live.mask-opacity.value  [409,410]  613.8 647.3 84 28.2
      - live.mask-opacity  [411]  703.8 647.3 209.5 28.2
      - live.keypoints  [415,416]  306 689 73.3 15
      - live.neon-masks  [418,419]  385.3 689 88.2 15
      - live.upscale.basic  [425]  534.8 682.5 42.7 28
      - live.upscale.fast  [428]  581.4 682.5 35.8 28
      - live.upscale.neural  [431]  621.2 682.5 49.3 28
      - live.annotate  [435]  1081.5 680.5 73.5 32
      - live.secondary.scroll  [439]  292 718.5 877 66
        - live.sample.hold  [445]  306 722.5 165 32
        - live.sample.next  [449]  477 722.5 165 32
        - live.sample.resume  [452]  648 722.5 165 32
        - live.sample.keep  [455]  819 722.5 165 32
        - live.sample.refine  [459]  990 722.5 165 32
  - workflow.diagnostics  [465]  1170 52 330 898
    - workflow.inspector.scroll  [467]  1170 52 330 898
      - live.card.ttd  [471]  1170 52 330 268
        - live.ttd.title  [478]  1188 66 294 17
        - live.ttd.average  [484,485]  1334.2 85 74.4 25
        - live.ttd.compact  [487,488]  1412.5 85 69.5 25
      - workflow.advanced  [530]  1170 321 330 84
        - live.card.tools  [533]  1170 321 330 84
          - live.panel.Classes  [537,538]  1188 321 73.5 41
          - live.panel.Regions  [541,542]  1261.5 321 73.5 41
          - live.panel.Assist  [545,546]  1335 321 73.5 41
          - live.panel.Samples  [549,550]  1408.5 321 73.5 41

Class editor and first entry · live-class-open
- live.classes.search  [556,557]  1188 370 253 32.2
- live.classes.sort  [559,560,561]  1447 370.1 32 32
- live.classes.frame  [565]  1418.1 410.2 60.9 28
- live.class.5.0.editor  [569]  1188 446.2 291 324.4
  - live.class.5.0.close  [574,575,576]  1447 446.2 32 32
  - live.class.5.0.threshold.value  [595,596]  1377 550.2 84 28.2
  - live.class.5.0.threshold  [597]  1206 584.4 255 16
  - live.class.5.0.maximum  [602,603]  1206 625.4 127 28.2
  - live.class.5.0.front  [611,612]  1206 680.6 124.5 32
  - live.class.5.0.back  [615]  1336.5 680.6 124.5 32
  - live.class.5.0.override  [618,619]  1206 718.6 124.5 32
  - live.class.5.0.assist  [622,623]  1336.5 718.6 124.5 32
- live.class.5.0  [628,629]  1188 778.6 143.5 30

Regions · live-regions
- live.region.new.allowed  [556,557]  1188 370 294 32
- live.region.new.background  [560,561]  1188 408 294 32
- live.samples.save_fps  [566]  1188 454 144 22
- live.samples.saved  [569]  1338 454 144 22

Assist · live-assist
- live.assist.view.EdgesBlackWhite  [559]  1188 392 294 22
- live.assist.view.Off  [563]  1188 456 294 32
- live.assist.view.Combined  [566]  1188 494 294 32
- live.assist.view.Layer  [569]  1188 532 294 32
- live.assist.view.Selection  [572]  1188 570 294 32
- live.assist.view.Edges  [575]  1188 608 294 32
- live.assist.view.Suppression  [578]  1188 646 294 32
- live.assist.add  [584,585]  1188 743 294 32
- live.assist.layers *  [589]  1188 817 294 0
- live.assist.opacity.value  [596,597]  1398 823 84 28.2
- live.assist.opacity  [598]  1188 857.2 294 16
- live.assist.apply  [602]  1188 894.2 294 32
- live.assist.cancel  [605]  1188 932.2 294 32

Samples · live-samples
- live.samples  [553]  1188 370 294 603
  - live.samples.size.MatchDataset  [559,560]  1188 393 294 32
  - live.samples.size.Capture  [563,564]  1188 431 294 32
  - live.samples.size.Custom  [567,568]  1188 469 294 32
  - live.samples.resize.MatchDataset  [574,575]  1188 530 294 32
  - live.samples.resize.Letterbox  [578,579]  1188 568 294 32
  - live.samples.resize.Stretch  [582,583]  1188 606 294 32
  - dialog.8994366503431267858  [593,594]  1188 668.2 144 50
  - live.samples.bin.reset  [597]  1338 668.2 144 50
  - dialog.18254420638929097672  [604,605]  1188 746.4 294 32
  - live.samples.start  [613]  1188 850.6 294 32
  - live.samples.stop  [616]  1188 888.6 294 32
  - live.samples.pending  [619]  1188 928.6 294 18.2
```

</details>

## Annotate

[Annotate controls](src/frontend/iced/site/pages/Annotate/) ·
[Editor](src/frontend/iced/src/view/annotation.rs) ·
[Properties](src/frontend/iced/src/view/annotation/properties.rs) ·
[Document input](docs/gui-interaction.md#ordered-annotation-input-and-retained-storage)

**Setup.** Annotation source includes transfer state, output directory or
`.cbor` file, picker, Open and Reload annotations. Drawing tools uses
32-pixel square buttons. At y 423.2 the first row has Select (V), Box
(B), Paint (P), Erase (E), Fill mask and Spline (S). Point (G), Joints
(K) and Pick color follow at y 461.2. The Objects list is zero high in
the empty view. Save Annotations stays below the scroller in Dock.

**Center.** Undo, Redo, Hold, Fit and Cancel gesture sit above the
canvas. Brush size has reserved space. `annotation.workspace.surface`
and `workflow.visual.workspace` share (292, 112.2), 877 × 767.8.
Shortcuts sit below. The waiting timeline begins at y 909.

| Input with editor focus | Result |
| --- | --- |
| Ctrl+Z, Ctrl+Shift+Z | Undo, redo |
| Ctrl-wheel, right drag, F | Zoom at pointer, pan, fit |
| Escape, Delete | Cancel gesture, delete eligible selection |
| Ctrl+S | Request document save |

**Inspector.** Object at (1170, 52) contains document and selection
state, class choices, Add, Clear scene objects and Stop. Compare
`annotation-populated` and `annotation-drawn`. The latter has two
objects and six class rows. Both lists can scroll within 196 pixels.

**Conditional.** Selection determines class, visibility, spline, joint
or mask properties. Navigable sources add timeline controls. Review can
add confidence, decisions and sample publication. A source change cancels
stale gestures. Document save, reviewed publication and image availability
settle independently.

<details>
<summary>Measured tree · Annotate</summary>

```text
Annotate · annotate-dock-1500
- application.horizontal.scroll  [105]  0 52 1500 898
  - workspace.setup.drawer  [122]  0 52 291 834
    - workflow.setup  [126]  0 52 291 834
      - workflow.setup.scroll  [128]  0 52 291 834
        - 12525010414502932440 = workflows.annotate.output_dir  [148,149]  18 206 255 32.2
        - dialog.12525010414502932440  [151,152]  18 246.2 255 32
        - annotation.open  [155]  18 286.2 255 32
        - annotation.load  [158]  18 326.2 255 32
        - annotation.tool.select  [174,175]  18 423.2 32 32
        - annotation.tool.box  [178,179]  61.5 423.2 32 32
        - annotation.tool.maskpaint  [182,183]  105 423.2 32 32
        - annotation.tool.maskerase  [186,187]  148.5 423.2 32 32
        - annotation.tool.maskfill  [190,191]  192 423.2 32 32
        - annotation.tool.spline  [194,195]  235.5 423.2 32 32
        - annotation.tool.point  [198,199]  18 461.2 32 32
        - annotation.tool.skeleton  [202,203]  61.5 461.2 32 32
        - annotation.tool.colorsample  [206,207]  105 461.2 32 32
        - annotation.objects.list *  [222]  18 630.2 255 0
  - annotation.save  [226]  18 899 255 38
    - annotation.save.save  [228]  19 900 253 36
  - workflow.workspace_and_advanced  [236]  292 52 877 898
    - workflow.workspace  [238]  292 52 877 857
      - annotation.undo  [246,247]  306 66.1 32 32
      - annotation.redo  [250,251]  342 66.1 32 32
      - annotation.hold  [253]  378 66.1 46.6 32
      - annotation.fit  [257,258,259]  432.6 66.1 32 32
      - annotation.cancel  [261,262]  472.6 66.1 110.9 32
      - annotation.workspace.surface  [266]  292 112.2 877 767.8
        - workflow.visual.workspace  [268]  292 112.2 877 767.8
    - workflow.advanced  [280]  292 909 877 41
      - annotation.timeline  [283]  292 909 877 41
  - workflow.diagnostics  [286]  1170 52 330 898
    - workflow.inspector.scroll  [288]  1170 52 330 898
      - annotation.sidebar  [294]  1170 52 330 276.4
        - annotation.operation  [311]  1188 145.2 294 15
        - annotation.classes.list  [315]  1188 187.2 294 1
        - annotation.scene.clear  [327]  1188 238.4 294 32
        - annotation.stop  [330]  1188 276.4 294 32

Object and class selection · annotation-drawn
- annotation.object.0  [232,233]  18 615.2 255 34
- annotation.object.1  [240,241]  18 652.2 255 34
- annotation.class.active.swatch  [331]  1188 98 16 16
- annotation.class.0  [346,347]  1188 186.2 144 34
- annotation.class.1  [354,355]  1338 186.2 144 34
- annotation.class.2  [362,363]  1188 226.2 144 34
- annotation.class.3  [370,371]  1338 226.2 144 34
- annotation.class.4  [378,379]  1188 266.2 144 34
- annotation.class.5  [386,387]  1338 266.2 144 34
- annotation.properties.apply  [403,404]  1188 371.4 294 32
- annotation.command.Delete  [408,409]  1188 409.4 144 50
- annotation.command.Duplicate  [412,413]  1338 409.4 144 50
```

</details>

## Explore

[Explore controls](src/frontend/iced/site/pages/Explore/) ·
[Explore layout](src/frontend/iced/src/view/explore.rs) ·
[Gallery](src/frontend/iced/src/view/explore/gallery.rs) ·
[Detail](src/frontend/iced/src/view/explore/detail.rs) ·
[Gallery behavior](docs/gui-interaction.md#explore-gallery-and-displayed-geometry)

**Dataset.** Setup begins with Training, Validation, Test and Custom
path. Open dataset and Stop are separate from export. Below are included
classes, geometry and instance filters, order, shuffle seed and compiled
range. Loading options reveals transport, NUMA and CUDA choices.
`explore.pane.dataset_filters.scroll` covers y 100–888.

**Gallery.** The toolbar shows the population and order, Earlier, Later,
Columns and View options. Columns offers 1–10. A saved request can span
1–99. View options holds overlays and augmentation. The gallery at
(292, 161) is 877 × 744, above the 44-high status area. In the taller
`gallery-populated` example the readiness count and 48 × 5 progress bar
sit below the gallery. At larger tile pitches the grid includes compiled
IDs and loading or label counts. The caption band and gutters are outside
the click area.

**Selection.** The right scroller covers y 100–950 and includes image
and dataset facts, visible classes, output and Render details. Filtering
chooses images. Visibility chooses annotations. **Export visible classes**
occupies (18, 901), 255 × 36 in Dock. It moves to the command row in
Sheet and Stage. [Export behavior](docs/gui-interaction.md#export-visible-classes)

**Stage filmstrip.** In `strip-scrolled` at 1500 × 1100, the gallery is
1124 × 850 at (0, 205). The scroll offset is 337.2 and the first row is
3. The bottom status reads **10/10 ready**. The first tile and its
featured copy both show compiled image 30. Their measured centers are
(56.2, 998.8) and (562, 573.8) in CSS pixels. Compare `strip-grid`,
`strip-restore` and `strip-detail`. Use the [product probe](docs/gui-inspection.md#layout-and-input)
for the actual sample and points after scrolling, hovering or resizing.

**Conditional.** The [displayed atlas](docs/gpu-execution.md#explore-atlas-sampling)
determines preview geometry, label placement and hit identity. A known
placeholder can open Detail while loading. Click a gallery image or the
featured image to bring up its viewer. Hover previews a filmstrip
sample. The last inspected sample retains its outline when visible in the
same dataset. Detail offers Previous, Next, Fit, Original, overlays,
zoom, pan, upscale and Open in Annotation. Close returns to the retained
gallery. Stop closes the dataset.

<details>
<summary>Measured tree · Explore</summary>

```text
Explore · explore-dock-1500
- application.horizontal.scroll  [105]  0 52 1500 898
  - workspace.setup.drawer  [124]  0 52 291 836
    - explore.pane.dataset_filters  [128]  0 52 291 836
      - explore.pane.dataset_filters.scroll  [135]  0 100 291 788
        - explore.dataset.source.Train  [143,144]  21 103 123.5 28
        - explore.dataset.source.Validation  [147,148]  146.5 103 123.5 28
        - explore.dataset.source.Test  [151,152]  21 133 123.5 28
        - explore.dataset.source.Custom  [155,156]  146.5 133 123.5 28
        - explore.open  [164,165]  18 195.6 202.8 32
        - explore.stop  [168]  226.8 195.6 46.2 32
        - explore.dataset.classes  [195]  18 358.2 255 15
        - explore.dataset.filters.clear  [197]  18 384.2 255 32
        - 3601250105114104413 = workflows.explore.min_instances  [208,209]  18 480.2 124.5 28.2
        - 4936531727394575563 = workflows.explore.max_instances  [214,215]  148.5 480.2 124.5 28.2
        - explore.dataset.order  [226]  18 575.4 255 34
          - explore.dataset.order.sequential  [230]  21 578.4 123.5 28
          - explore.dataset.order.shuffled  [233]  146.5 578.4 123.5 28
        - 12704584659565981453 = workflows.explore.shuffle_seed  [240,241]  149.5 620.4 123.5 28.2
        - explore.dataset.compiled_range  [242]  18 659.6 255 88.2
          - 6763103438449103811 = workflows.explore.min_compiled_index  [249,250]  18 679.6 124.5 28.2
          - 12889876911884634513 = workflows.explore.max_compiled_index  [255,256]  148.5 679.6 124.5 28.2
          - explore.dataset.range.start_one  [261]  148.5 715.8 124.5 32
        - explore.dataset.loading.toggle  [266,267]  18 782.8 255 34
        - explore.dataset.loading *  [270]  18 824.8 255 0
  - explore.export.start  [273]  18 901 255 36
  - explore.gallery.earlier  [296]  795.6 59 59 34
  - explore.gallery.later  [299]  858.6 59 51.3 34
  - explore.gallery.columns  [304,305]  973.7 60.9 54 30.2
  - explore.gallery.options.toggle  [306,307]  1035.7 60 119.3 32
  - explore.gallery.options  [310]  292 100 877 60
    - explore.gallery.augmentation  [318,319]  433.7 118.5 172.4 17
    - explore.gallery.augmentation.reroll  [321]  612.2 102 140.3 50
    - explore.gallery.augmentation.seed  [324]  758.5 119.2 40 15.6
  - explore.gallery.workspace  [334]  292 161 877 744
    - explore.gallery.empty  [341]  292 161 877 744
  - explore.card.status  [346]  292 906 877 44
  - explore.pane.dataset_details  [354]  1170 52 330 898
    - explore.pane.dataset_details.scroll  [361]  1170 100 330 850
      - explore.details.overlay.none  [378]  1429.1 148 52.9 34
      - explore.details.overlay_classes  [381]  1188 190 294 15
      - explore.output.browse  [401,402]  1188 369 294 32
      - explore.details.render.toggle  [409,410]  1188 436 294 34
      - explore.details.render *  [413]  1188 478 294 0

Loading options · explore-disclosure
- 10639440518471605063 = workflows.explore.source_transfer  [277]  18 850.8 255 70
  - 10639440518471605063.Auto  [280,281]  18 850.8 124.5 32
  - 10639440518471605063.DmaRequired  [284,285]  148.5 850.8 124.5 32
  - 10639440518471605063.H2d  [288,289]  18 888.8 124.5 32
  - 10639440518471605063.GdrCopy  [292,293]  148.5 888.8 124.5 32
- 16502517197017379098 = workflows.explore.numa_node  [300,301]  18 944.8 255 28.2
- 15522696334975477704 = workflows.explore.device_id  [306,307]  18 999 255 28.2

Populated example · gallery-populated
- explore.dataset.custom_source  [160,161]  18 172 255 32.2
- explore.dataset.custom_browse  [162,163]  18 208.2 255 32
- explore.dataset.classes.search  [206,207]  18 460.4 255 32.2
- explore.dataset.classes.5770799240367718051.0  [214,215]  35 507.6 238 16
- explore.gallery.labels  [379,380]  306 119.5 55.1 15
- explore.gallery.boxes  [382,383]  367.1 119.5 52.4 15
- explore.gallery.masks  [385,386]  425.5 119.5 54.8 15
- explore.gallery.keypoints  [388,389]  486.3 119.5 73.3 15
- explore.gallery.ready  [429]  1052.2 1070.2 49.8 15.6
- explore.gallery.progress  [435]  1107 1075.5 48 5
- explore.details.overlay_classes.search  [477,478]  1188 265 294 32.2
- explore.details.overlay_classes.5770799240367718051.0  [485,486]  1205 312.2 277 16

Filmstrip · strip-scrolled
- workspace.setup.toggle  [109,110]  18 57.5 75.8 32
- explore.gallery.mode  [149,150]  658.7 105 69.8 34

Detail · detail-selected
- explore.detail.previous  [556,557]  1271.3 98 71.1 32
- explore.detail.next  [560,561]  1348.4 98 46.7 32
- explore.detail.close  [564,565]  1401.1 98 52.9 32
- explore.detail.fit  [570,571]  46 140 80.7 32
- explore.detail.source.original  [574,575]  132.7 147.5 192.9 17
- explore.detail.labels  [581,582]  1200.3 148.5 55.1 15
- explore.detail.boxes  [584,585]  1261.4 148.5 52.4 15
- explore.detail.masks  [587,588]  1319.8 148.5 54.8 15
- explore.detail.keypoints  [590,591]  1380.7 148.5 73.3 15
- explore.detail.workspace  [593]  46 182 1408 786
- explore.detail.upscale.basic  [599,600]  108.9 981 43.5 28
- explore.detail.upscale.fast  [603,604]  156.4 981 35.8 28
- explore.detail.upscale.neural  [607,608]  196.2 981 49.3 28
- explore.detail.open_annotation  [612,613]  46 1022 135.9 32
```

</details>

## Overlays

[Overlay stack](src/frontend/iced/site/overlays/OverlayStack.studio.html) ·
[Modal layer](src/frontend/iced/site/overlays/ModalLayer.studio.html) ·
[Dialog contents](src/frontend/iced/site/overlays/) ·
[Status](src/frontend/iced/src/view/status.rs) · [System Info](src/frontend/iced/src/view/system_info.rs) ·
[Settings](src/frontend/iced/src/view/settings.rs) ·
[File picker](src/frontend/iced/src/view/file_dialog.rs)

**Settings.** Open `navigation.settings`. The 454 × 528 dialog is at
(523, 237) in `selected-dock`, (562, 211) in `selected-sheet` and
(523, 235) in `selected-stage`. It repositions when the navigation
changes. Workspace layout sits above Dark mode, Show workspace FPS,
Tooltips and delay, UI scale and typography. The footer retains Reset
GUI settings…, save state and Done. System Info also uses `settings.close`.

At 1020 × 510, `settings-short-dark` fills the space below the header.
The 418 × 327 scroller moves 33.2 pixels in `settings-scrolled-dark`
while the footer stays at y 460. In `reset-dark` the confirmation sits
over the still-mounted preferences. `reset-dismiss-dark` returns without
applying defaults. See [preferences and keyboard focus](docs/gui-interaction.md#workflow-layout-and-navigation).

**Status.** With no notices there is no panel to open. In `status-error`
the list occupies (768, 49.5), 720 × 148.2. Its anchor follows the
trigger, including on the Sheet rail. Hover opens the notice list.
Keyboard or touch activation keeps it open on pointer exit. Use Copy
details or Dismiss on the notice, or close the panel. Escape suppresses
immediate hover reopening. [Notice behavior](docs/gui-interaction.md#session-status)

**System Info.** In `system-info-dark` at 1500 × 510, the modal measures
670 × 458 at (415, 52). Its scroller at (439, 120) is 622 × 366.
Inspect the GPU, compiled reader, capture and placement facts separately
from Check, Install, Verify and Restore operations. Listing a route
does not establish that it ran. [System Info](docs/gui-interaction.md#system-info)

**Picker.** In `model-picker` the 680 × 598 file dialog starts at (410,
277). The entry list is 632 × 349.6. At 1500 × 510 in `output-picker`
the dialog height is 458 and the list height is 209.6. Back, Up, Location,
Go and Refresh precede the list. Paging, Show hidden, New folder, the
name or path field and the selection actions follow. A blank folder name
selects the current directory. File targets can expose filtering, Open,
Save and replacement confirmation. [Picker behavior](docs/gui-interaction.md#file-and-folder-selection)

<details>
<summary>Measured tree · Foreground controls</summary>

```text
Settings · selected-dock
- settings.modal  [890]  523 237 454 528
  - settings.preferences.scroll  [897]  541 297 418 397
    - settings.group.appearance  [900]  545 297 410 165.4
      - settings.layouts  [905]  545 317 410 32
        - settings.layout.dock  [907,908]  545 317 132.7 32
        - settings.layout.sheet  [911,912]  683.7 317 132.7 32
        - settings.layout.stage  [915,916]  822.3 317 132.7 32
      - settings.dark_mode  [920,921]  545 357 202 22
      - settings.show_fps  [923,924]  753 357 202 22
      - settings.show_tooltips  [926,927]  545 385 202 47.2
      - 13690028293500538503 = ui.tooltip_delay_ms  [934,935]  753 404 202 28.2
      - settings.ui_scale  [936]  545 440.2 410 22.2
        - settings.ui_scale.label  [938]  545 442.8 124 17
        - settings.ui_scale.track  [941]  677 443.3 194 16
        - settings.ui_scale.value  [942]  879 440.2 76 22.2
          - settings.ui_scale.input  [945,946]  879 440.2 59.3 22.2
    - settings.group.typography  [950]  545 483.4 410 136.8
      - settings.font_size  [953]  545 507.4 410 22.2
        - settings.font_size.label  [955]  545 510 124 17
        - settings.font_size.value  [958]  879 507.4 76 22.2
          - settings.font_size.input  [961,962]  879 507.4 57.1 22.2
      - settings.secondary_font_size  [964]  545 537.6 410 22.2
        - settings.secondary_font_size.label  [966]  545 540.2 124 17
        - settings.secondary_font_size.value  [969]  879 537.6 76 22.2
          - settings.secondary_font_size.input  [972,973]  879 537.6 57.1 22.2
      - settings.mono_font_size  [975]  545 567.8 410 22.2
        - settings.mono_font_size.label  [977]  545 570.4 124 17
        - settings.mono_font_size.value  [980]  879 567.8 76 22.2
          - settings.mono_font_size.input  [983,984]  879 567.8 57.1 22.2
      - settings.text_input_font_size  [986]  545 598 410 22.2
        - settings.text_input_font_size.label  [988]  545 600.6 124 17
        - settings.text_input_font_size.value  [991]  879 598 76 22.2
          - settings.text_input_font_size.input  [994,995]  879 598 57.1 22.2
    - settings.group.environment  [999]  545 641.2 410 16
  - settings.footer  [1005]  541 715 418 32
    - settings.reset  [1007]  541 715 142.5 32
    - settings.save_state  [1010]  691.5 723.5 187.5 15
    - settings.close  [1013,1014]  887 715 72 32

Reset confirmation · reset-dark
- settings.reset.cancel  [549,550]  274 310 60.7 32
- settings.reset.confirm  [554,555]  628 310 118 32

Notice · status-error
- status.panel  [419]  768 49.5 720 148.2
  - status.close  [424,425]  1410 63.5 64 32
  - status.scroll  [429]  782 105.5 692 78.2
    - status.1.notice  [431]  782 105.5 692 78.2
      - status.1.copy  [441,442]  1035.2 115.5 106 32
      - status.1.dismiss  [446,447]  1147.2 115.5 78 32
      - status.1.detail  [452]  792 155.5 672 18.2

System Info · system-info-dark
- system_info.modal  [424]  415 52 670 458
  - settings.close  [431,432]  1008.1 76 52.9 32
  - system_info.scroll  [435]  439 120 622 366
    - system_info.Check  [441,442]  445 177 148 32
    - system_info.Install  [445,446]  599 177 148 32
    - system_info.Verify  [449,450]  753 177 148 32
    - system_info.Restore  [453,454]  907 177 148 32
    - system_info.capture  [458,459]  445 263 610 32
    - system_info.result  [462]  445 305 610 17
    - system_info.confirmations  [465]  445 332 610 17
    - system_info.slots  [469]  445 389 610 17

File picker · model-picker
- dialog.file.active  [865]  410 277 680 598
  - dialog.file.close  [871,872]  1013.1 301 52.9 32
  - dialog.file.back  [876]  434 341 48.4 32.2
  - dialog.file.parent  [879]  486.4 341 35.6 32.2
  - dialog.file.location  [882,883]  526 341 431.1 32.2
  - dialog.file.go  [884,885]  961.1 341 35.5 32.2
  - dialog.file.refresh  [888,889]  1000.6 341 65.4 32.2
  - dialog.file.page.1.2  [892]  434 381.2 632 349.6
    - dialog.file.entries  [894]  434 381.2 632 349.6
      - dialog.file.entry.1.<path>  [896,897]  434 381.2 632 32
      - dialog.file.entry.1.<path>  [904,905]  434 414.2 632 32
  - dialog.file.previous  [913]  434 738.8 71.1 32
  - dialog.file.next  [916]  509.1 738.8 46.7 32
  - dialog.file.hidden  [920,921]  878.8 738.8 97.9 32
  - dialog.file.new  [924,925]  980.7 738.8 85.3 32
  - dialog.file.filename  [929,930]  434 778.8 444.5 32.2
  - dialog.file.filter  [931,932]  882.5 778.8 183.5 32.2
  - dialog.file.stop  [937,938]  948.2 819 60.7 32
  - dialog.file.select  [941]  1014.8 819 51.2 32

New folder · output-new-folder
- dialog.file.new_name  [921,922]  434 738.6 569.1 32.2
- dialog.file.create  [923]  1007.1 738.6 58.9 32.2
```

</details>

## Capture index

Use [Studio parity](docs/validation.md#studio-parity) for the complete
packaged matrix. `manifest.json` names each case and records viewport,
scale, roots, operation counts and product observations. These examples
use the 306-case full matrix. In `cases/<id>/` pair `frame.png` and
`frame.layout.json` with `frame.html`, `tree.json` and `inputs.json`.
Keep raw captures and comparison reports under ignored `build/validation/`.
The [Wayland screen fixture](docs/validation.md#live-screen-capture) also captures
`model-dropdown` and `coco-options` under `studio-redesign/` during `live-screen-masks`.

| Compare | Case names |
| --- | --- |
| Settings selection and persistence in the dialog | `selected-dock`, `applied-sheet`, `reopened-stage`. Each layout has all three states. |
| Main panes | `<page>-<layout>-1500` for each of the seven lowercase route names and `dock`, `sheet` or `stage` |
| Scale, holding the window fixed | `<page>-<layout>-zoom-90-1500` and `<page>-<layout>-zoom-110-1500` |
| Minimum width and overflow | `train-dark-1020` and `train-dark-1019`. Also compare light, 1500, 1920, 2560, display and `train-hidpi-1020`. |
| Stage drawers | `setup-<page>`, `dismiss-<page>` |
| Settings extremes | `settings-scale-minimum`, `settings-primary-maximum` and corresponding secondary, mono and input cases |
| Saved training data | `charts-<layout>-grid`, `charts-<layout>-expanded`, `charts-hidpi-grid`, `charts-all`, `charts-breakdowns`, `charts-gpu`, `charts-none`, `charts-reset` |
| History without evaluations | `chart-history`, `chart-waiting`, `chart-waiting-back`, `chart-expanded`, `chart-hover`, `chart-drag` |
| Populated and active controls | `live-class-narrow`, `annotation-drawn`, `gallery-populated`, `strip-scrolled` |
| Errors, keyboard and motion | `dataset-error`, `status-error`, `train-chooser-keyboard`, `frequency-focus`, `busy-600`, `motion-100-reverse` |
