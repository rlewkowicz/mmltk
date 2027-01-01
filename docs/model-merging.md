# Training model merging and continuation

Keep the entire run directory for Resume. Pick an individual or selected
weight file for Transfer. Use the frozen selection for final testing and
[deployment](rfdetr-training.md#deploying-the-selected-model).

```text
working models and optimizers → complete session → Resume
             │
             └→ validation candidates → selection → test, Export or Transfer
```

## Whole-session Resume

In Train, [open a run or choose its manifest](rfdetr-workflows.md#checkpoints-and-continuation).
On the CLI, pass `session.json` even for one model. This example assumes
the saved recipe and policy match the command defaults.

```bash
./mmltk rfdetr train --resume ./output/train/run-0001/session.json \
  --train-compiled ./compiled/train.bin --val-compiled ./compiled/val.bin \
  --output-dir ./output/train/resumed
```

Supply the [saved inputs and settings](commands.md#training-request-selection).
The worker checks the class and joint layout, model configuration, data
plan, precision, policies and every model file before installing state.
Use a fresh session after changing dataset contents. The identity check
uses metadata and cannot detect every change to pixels.

The [publisher](../src/backend/models/rfdetr/training/checkpoint/training_session_checkpoint.cpp)
waits for readers, verifies and syncs one immutable generation, then replaces
the top-level manifest. An interruption leaves the last complete generation
usable. Keep leased generations and lock files in place.

## Artifact layout and formats

| Need | Inspect |
| --- | --- |
| Continue training | `session.json` and its referenced `generations/<generation>/` directory with manifest, `plan.cbor` and all per-model state |
| Transfer a specific model | The desired Ordinary or EMA candidate file |
| Deploy the selected result | `selected.json` and the artifact it identifies, individual or averaged |
| Reopen charts | [Run metadata and metrics](rfdetr-workflows.md#saved-history-and-plots) |

Only session model files carry continuation state. A history file or partial
set of weights cannot restore the draw cursor, optimizer, scaler, schedule,
normalization banks and EMA together. See the [artifact declarations](../src/backend/models/rfdetr/contract/training_artifacts.h)
for the persisted identities.

### Encoder provenance

[Scratch](rfdetr-training.md#pretrained-encoder-initialization) records the
pretrained encoder's source and adaptation when available. Transfer and
Resume read saved tensors. An average retains provenance only when all
positive-weight inputs have the same origin. Missing provenance alone
cannot rule out a compatible session.

## Periodic averaging

A complete round attempts an update for each active model in stable order.
Use epoch boundaries or a configured number of rounds. Remaining work
merges at epoch end. A cancelled partial round cannot trigger a merge.

1. Settle loader, model, reducer and evaluation readers.
2. Weight each model by global images in successful updates since the
   previous merge. An interval without successful images leaves weights
   unchanged.
3. [Average compatible named tensors](../src/backend/models/rfdetr/training/checkpoint/model_merging.cpp).
   Validate shapes, types, finite values and agreement of nonfloating
   buffers before installing any result.
4. Broadcast learned weights to every model and rank. Keep optimizer state,
   scaler, schedule, normalization banks and EMA per model.

Validation evaluates synchronized Ordinary weights once and each enabled
EMA separately. Compare the same source across epochs.

## Final deployment selection

Each model contributes its best scheduled validation candidate. Rank by
box AP, mask AP or keypoint OKS AP for the task. Check that every model
has a finite measurement on the same validation data. Reserve test data
for the frozen selection.

| Goal | Selection policy |
| --- | --- |
| Keep the best individual | Off. Break ties by earlier epoch, then lower model ID. |
| Give every candidate equal influence | Uniform |
| Supply relative weights | Explicit. Use finite nonnegative coefficients with a positive total. |
| Accept additions only when validation improves | Validation-greedy. Start with the best and try distinct candidates in ranked order. |

Independent models default to validation-greedy. Shared and periodic modes
default to Off. Deployment averages omit training-only tensors and recalibrate
active BatchNorm buffers. If selection fails, inspect the individual candidates
and previous selection before retrying.
