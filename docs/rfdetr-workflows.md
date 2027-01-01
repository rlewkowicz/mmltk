# RF-DETR workflows and artifacts

[Handbook](README.md) · [CLI](commands.md) · [Data](datasets.md) · [Training](rfdetr-training.md)

Choose a model, inputs and [device](gpu-execution.md#workflow-device-selection)
in the [workspace](gui-interaction.md#training-validation-and-prediction).
Start captures the settings, prepares the artifact and checks the inputs.
Preparation has its own progress and cancellation. Check
[Status](gui-interaction.md#session-status) if the run never starts.

## Shared weights selection

Choose a preset or browse for one model file. Each workspace keeps its
selection. Changing custom weights clears unrelated class descriptors and
turns off Scratch.

| Action | Start with |
| --- | --- |
| Train | `.pt`, `.pth`, `.ckpt`, `.safetensors` or a saved `session.json` |
| Validate, Predict, Live | Weights, `.onnx`, `.engine` or `.trt` |
| Export | `.pt` weights or floating-point ONNX |

Validate and Predict use supplied graphs and engines as they are unless
you request [deployment](#deployment-precision). Each of the four
[Live slots](live-samples.md) can prepare its own backend on the capture GPU.

## Training initialization

| Choice | Use when | What carries over |
| --- | --- | --- |
| Scratch | Teaching a new detector with a [verified encoder](rfdetr-training.md#pretrained-encoder-initialization) | Encoder tensors only. The preset sets topology and losses. Compiled splits supply meaning and resolution. |
| Transfer | Reusing detector weights on a new task or dataset | Compatible tensors, with classes and joints matched by name. Unmatched destinations keep their initialization. |
| Resume | Continuing the same run | The [complete session](model-merging.md#whole-session-resume) with the same class order and joint layout |

For Scratch, clear detector weights, Resume and class overrides. Allow
preparation to populate the [encoder cache](build.md#model-asset-cache).
Use the resulting detector for inference or export.

## Run output directories

Auto output reserves a fresh numbered directory under `./output/`, starting
at `run-0001` and advancing past the highest suffix. A training profile
replaces `run` with its key. Watch **Next output** for the next destination.

| Root under `./output/` | Products |
| --- | --- |
| `train/` | Session, progress, measurements, selected weights and evaluation samples |
| `validate/` | `report.json` and annotated PNGs |
| `predict/` | Optional JSON or media |
| `export/` | `model.onnx`, `model.engine` or both with class companions |
| `explore/` | Filtered [Directory dataset](datasets.md#directory-datasets-exported-by-explore) under `dataset/` |

**Browse output** uses a new or empty directory directly and reserves a
numbered child of a populated one. Explore always reserves a child. A run
needs write access for its exclusive claim even with saving disabled.
Switching to Auto clears the manual path and leaves files in place.
CLI runs use explicit destinations.

## Learning profiles

A profile ties a square native crop to a detector and an ordered foreground
catalog. Train, Annotate, Live and `./mmltk project` share the catalog.

### Add a profile

Save `training-profiles/crosswalk.json` alongside the
[supplied profiles](../training-profiles). This example uses a 480-pixel
capture crop with a 384-pixel detector input.

```json
{
  "label": "Crosswalk",
  "preset_name": "rf-detr-nano",
  "crop_size": 480,
  "classes": ["person", "bicycle"]
}
```

1. Use the filename stem as the key. Omit `key` and `legacy_id`. Choose
   a distinct crop size and use exact class spelling and order.
2. Restart and open **Train → Dataset → Training profile**. Check the
   warning there for [invalid entries](../src/backend/models/rfdetr/contract/learning_profile.h).
   The first existing directory wins, in order from `./training-profiles/`
   to `$MMLTK_REPO_ROOT/training-profiles/` to installed
   `share/mmltk/training-profiles/`. Hidden files and symlinks are skipped.
3. Choose **Crosswalk**. For a fresh run, place a
   [Directory dataset](datasets.md#compile-and-inspect) in `./dataset/crosswalk/`
   and click **Compile Dataset**, or supply `train.bin` and `val.bin`
   in `./compiled-xbox/crosswalk/`. Use a Directory dataset to train both
   classes. [Projection](datasets.md#projected-training-splits) with
   `--profile crosswalk` keeps labels for the first class only.

### Select a profile

- **Train** enables Auto output and looks for the newest compatible session
  under `./output/train/<key>-NNNN/` or `./output/train/<key>/run-NNNN/`.
  A match selects Resume and restores the saved request. Otherwise check the
  inferred splits and preset weights. Compilation and training each need a click.
- **Annotate** independently sets the preset and `./annotated-scenes/<key>/`
  for new images. Imports map matching classes and joints into profile order.
  The open document stays unchanged.
- **Live** uses the first exact square size match for a
  [numbered sample](live-samples.md#collect-keep-or-review). Check for
  duplicate sizes if a crop opens with the wrong classes.

## Training inputs and output destination

Infer `train.bin` and `val.bin` under **Compiled output**, or disable
inference and enter individual paths. Both splits need matching ordered
classes and joint schemas. Clear the optional test path explicitly to omit
final testing. Validate follows Train's validation split until you set an
**Open Dataset** override. Clear the override to follow Train again.

Resume appends in a matching manual directory or automatic profile run.
Other Resume destinations get a numbered child. Check the run before
starting if you intend to extend its history.

## Checkpoints and continuation

Open `session.json` or browse to its run, wait for inspection and choose
**Resume**. Increase **Epochs** to the desired total after selection.
Start rechecks the files and restores split paths and loader settings.
For the [CLI](commands.md#training-request-selection), supply matching inputs.

A native weights file inside a run offers two distinct choices. Transfer
reads the exact file. Resume reads the newest complete generation, even
if you selected older weights. Reselect the file to retry inspection.
Keep the manifest and generation together when moving a run.

## Live training progress

Training counts global images in complete accumulation windows. Check the
distribution for unused tails. Each evaluation pass resets its counters
and includes the final partial batch. A full image counter can precede
metric reduction, sample writes and release of borrowed weights.

The [dashboard](gui-interaction.md#training-and-validation-progress)
distinguishes scheduled validation, selection trials on validation data
and final testing of the frozen selection. Compare the same model and
weight kind across epochs.

## Saved history and plots

Open a run with **Browse output**. Charts require `run.json` and append-only
`metrics.jsonl`. A valid session can resume without charts. Read
`progress.json` for the latest update, `log.txt` for epoch summaries and
`results.json` for the final result.

Training curves break across attempts and missing steps. Scheduled
validation can connect consecutive epochs across Resume. Missing epochs,
unavailable measurements and changed recall caps break those curves.
Selection trials and final tests stay separate. Use total loss to compare
objectives because individual components can overlap.

## Local training failures

**Stop** waits for [worker release](gpu-execution.md#local-training-workers)
before another start. The last published checkpoint may precede the last
visible step. A history write failure can leave gaps while training continues.
A checkpoint failure ends the run.

For an explicit CUDA out-of-memory failure, reduce batch size or lanes
and retry manually. Check the [reported worker cause](logging.md#local-training-failures)
for other exits and signals.

## Evaluation metrics and retained samples

Validate or CLI `evaluate` runs one backend. Use CLI `validate` for an
ordered comparison against the same compiled ground truth.

| Measurement | Reading |
| --- | --- |
| Box and mask AP | 101-point interpolated precision over IoU 0.50 through 0.95 in 0.05 steps |
| Box and mask AR | Caps 1, 10 and 500 by default. Set `--eval-max-dets` independently of ranking. |
| Keypoint AP and AR | Schema-based OKS over the same thresholds, capped at 20. Small area is unavailable. |
| Precision, recall and F1 | At IoU or OKS 0.50, first threshold maximizing macro F1 across classes with ground truth |

A dash means unavailable. Crowd matches can absorb detections without
adding positives. Mask evaluation needs a mask for every target, even
an empty one. Check [source area and mask recovery](benchmark-datasets.md#optional-dropped-mask-recovery)
before comparing metrics. [Display confidence](gui-interaction.md#display-confidence)
filters the preview independently.

### Sample output

Validate captures up to six distinct random images and saves
`samples/sample-<dataset-index>.png` using the display choices at Start.
A failed write leaves completed PNGs and the report available. Scheduled
training validation writes `eval_samples/epoch_N.png` with one-based epochs
under the run or model weight directory. Selection and final testing
produce metrics only.

## Incremental prediction

Desktop Predict takes a compiled split, single image or local video at
batch size one. Adjust lanes for concurrency. CLI prediction takes a
compiled split or repeatable `--image` and supports `--batch-size`.

The preview follows the newest result. For images and compiled data,
**Prediction JSON** independently publishes `predictions.json` on success.
A cancelled run preserves existing JSON. Video produces media only.

## Prediction samples and Full video

| Source | Default | Product |
| --- | --- | --- |
| Image | Save sample | `sample.png` |
| Compiled | Uniform 10%, rounded up | `samples/sample-<dataset-index>.png` |
| Video | Full, or choose Samples for six frames by default | `prediction.mkv` or `samples/frame-<decoded-index>.png` |

Keep a compiled sample total within the inference limit. Video Samples
draws uniformly as frames arrive and keeps available frames for short clips.
Full writes H.264 with original timing and admitted audio. After drain and
trailer completion, it renames `prediction.partial.mkv`. Stop or failure
retains partial output. Buffered frames may be lost and a short fragment
may be unplayable.

## Export formats

Select ONNX, TensorRT or both. Export prepares one graph and builds the
engine from those bytes. TensorRT alone uses a private intermediate.
If engine compilation fails, a published ONNX remains available.
[CLI examples](commands.md#rf-detr-deployment-commands)

### Deployment precision

Start with weights or an admitted FP32 ONNX baseline. Weights trace from
a [private snapshot](rfdetr-training.md#fulltrace-and-export). Select FP32
for a baseline or FP16 for the default conversion. Mixed INT8/FP16 uses
calibrated, explicit quantization on eligible paths and requires a fixed
batch and FP32 input.

[Inspect the artifact](gpu-execution.md#model-artifact-inspection) for
the deployment record, graph precision, recipe and calibration evidence.
An FP32 binding alone leaves internal arithmetic unknown. Check
[runtime precision](gpu-execution.md#model-backend-precision) separately.

### Choosing calibration data

Choose one representative source for mixed preparation. Use training data
to keep validation and test evidence independent. Only training CLI can
select the admitted training split without a path.

| Source | Rows |
| --- | --- |
| Image directory | First 100 sorted JPEG, PNG, BMP or WebP files by default, without recursion. Images stretch and normalize once. |
| Normalized `.npy` | All finite floating-point NCHW rows matching the model, already normalized |
| Compiled split | First 100 eligible slots in stored order by default. Planar RGB geometry must match. |

Adjust image and compiled limits as needed. A short last batch repeats
its final row for fixed bindings. Averaged statistics count real rows only.

## Class identity and model admission

Keep dataset category IDs, dense foreground references, physical classifier
slots and external output IDs distinct. A model may reserve unused or
background slots. Raw unresolved slots can display but cannot enter
semantic evaluation.

Keep `<artifact>.classes.json` beside its artifact. Engines depend on that
companion or an explicit `--class-layout` descriptor. The digest binds the
file to the artifact. Embedded and supplied records must agree. Check
[persisted layouts](model-merging.md#artifact-layout-and-formats) when a
matching filename fails admission.

## Model input and detection selection

```text
raw RGB -> resize or stored geometry -> ImageNet normalization
        -> model -> rank physical scores -> filter slots -> confidence
```

Unused and background slots leave holes in the ranking budget. Lowering a
threshold cannot refill them. Use `--candidate-count 0` for model defaults
during evaluation. Predict defaults to `--max-dets-per-image 500`, with
zero choosing the model count. Evaluation caps apply separately.

## Add a model variant

1. For an existing task and backbone, follow Nano in the
   [preset catalog](../src/backend/models/rfdetr/contract/preset_catalog.h).
   Append a unique name, upstream class, verified filename, URL, MD5,
   license, class layout, topology and training defaults. The first row sets
   desktop defaults. The first per task supplies stock loss coefficients.
2. Check resolution divisibility by patch size times window count, classifier
   width against weights and selection against total queries. New topology
   also needs loader, execution and export support.
3. [Regenerate bindings](build.md#generated-bindings-and-dependency-maintenance).
   The registries, controls and oracle consume the catalog. Check admission,
   class mapping, training, Resume, inference and export against independent
   asset facts and the [upstream diagnostic](validation.md#independent-upstream-diagnostic).

## Training and query limits

Every target reaches assignment, but each group can match only as many as
it has queries. Check resolved counts in `run.json`. Resume keeps saved
limits. A vanished raster mask can still leave a valid box. Crowd stays
available for evaluation and out of foreground training. Keypoints and
zero-decoder Atto require Hungarian supervision without denoising.

## Backend ownership

The desktop captures intent and reserves output. The [native backend](architecture.md#native-domain-work)
checks artifact meaning and owns model execution. Follow
[training](rfdetr-training.md) for updates and supervision,
[selection and continuation](model-merging.md) for durable state, and
[GPU execution](gpu-execution.md) for resource lifetime.
