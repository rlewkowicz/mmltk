# RF-DETR training and native compilation

[Choose the run and inputs](rfdetr-workflows.md#training-initialization)
first. Use this page to reason about batch size, determinism, throughput
and checkpoint continuity. The [session](../src/backend/models/rfdetr/training/train.cpp)
owns the draw schedule and distributed order. Each logical model owns its
optimizer and trajectory.

```text
scheduled draw → rank slices → augmentation → forward and loss
       ↓                                             ↓
global counts ───────────────────────────────→ gradient sum
                                                     ↓
                                        agreed update or skip
                                                     ↓
                                  validation → checkpoint → selection
```

## Execution precision

Native model weights stay FP32. Float32 uses full precision. Float16 uses
automatic mixed precision and gradient scaling. BFloat16 uses mixed precision
without scaling. Check [device capability](../src/backend/models/rfdetr/contract/precision.h)
before launch. Compare the same model and draws when changing precision.

### Deploying the selected model

On desktop, open **Export** with the selected weights. CLI training can
request [deployment](commands.md#rf-detr-deployment-commands) after final
selection, optional testing, native publication and training resource release.
Rank zero reopens the frozen artifact in `selected.json`.

Check `results.json` for status, provenance and published paths. Pending
means a terminal outcome has yet to be recorded. Look for `selected.onnx`
and `selected.engine`. Engine failure preserves the native selection and
any published ONNX.

## Pretrained encoder initialization

Scratch pairs the preset's [verified encoder](../src/backend/models/rfdetr/contract/encoder_pretraining.h)
with new detector weights. Import stages the adapted tensors on CPU in FP32.
For distributed training, rank zero imports and all ranks agree on admission
before broadcasting the complete model. Keep [encoder evidence](validation.md#encoder-pretraining-evidence)
separate from the [saved session](model-merging.md#encoder-provenance).

## Logical lanes and global batch

Set global microbatch size B with `--batch-size`, accumulation A with
`--grad-accum-steps` and logical lanes L with `--lanes`. The default uses
one lane with shared gradients.

| Goal | Models | Effective batch per model |
| --- | --- | --- |
| Combine lane gradients into one update | One shared model | B × L × A |
| Train separate trajectories | L independent models | B × A |
| Synchronize learned weights at intervals | L models with [periodic averaging](model-merging.md#periodic-averaging) | B × A |

At B = 4, A = 2 and L = 3 a full round uses 24 images. Shared makes
one 24-image attempt. The other modes make three 8-image attempts.
Physical concurrency changes how many contributions run together.

Every model uses all selected GPUs. [Placement](../src/backend/models/rfdetr/contract/execution_plan.cpp)
splits each global draw into contiguous shares. A rank with no images
skips forward and still joins collectives. Check unused tails before
comparing throughput. Training admits complete accumulation windows.

## Attempt execution and target lifetime

[Lane workers](../src/backend/models/rfdetr/training/training_lanes.cpp)
prepare the assigned parameter version, augmentation and targets. Source
pixels can return after the last augmentation read. Pinned metadata can
refill after upload. Device targets survive matching and backward through
the final consumer event. A failed upload leaves reuse unproven.

Trainable BatchNorm uses global statistics by default. Experimental
`--normalization alternate-card-global` requires paired workers with local
exchange. Even zero-based epochs use card-local statistics and odd epochs
use global statistics. Separate banks survive Resume. Gradients stay global.
Recalibrate evaluation buffers after card-local work or periodic averaging.

### Bounded next-batch preparation

The [model scheduler](../src/backend/models/rfdetr/training/training_model.cpp)
can prepare the next wave's first draw while current work runs. Shared
gradients can also prepare across attempts in the same epoch. Shape,
annotations, prospective donors and target upload can proceed early.
Admission rechecks the actual batch and draw keys before consuming pixels,
advancing a cursor or changing donor history.

## Accumulation, optimizer and EMA

All workers use the global supervision count for each microbatch. Sum
gradients, unscale and clip globally. Dividing again by the rank count
would change the update when placement changes. A nonfinite loss fails the
run. Recoverable Float16 gradient overflow skips the optimizer on all ranks
and backs off the scaler. Draw and schedule progress still advance.

### Recipes and schedules

Choose AdamW, Muon or SGD in [Train](gui-interaction.md#lane-and-recipe-controls)
or supply the [full request](commands.md#training-request-selection).
Compare [recipe defaults](../src/backend/models/rfdetr/contract/train_hyperparameters.h)
before changing learning rates, warmup or decay. Keep the admitted recipe
for Resume. [Optimizer state](../src/backend/models/rfdetr/training/optimization/native_optimizer.cpp)
is attached to named parameter groups.

Use `--freeze-encoder` to start frozen. `--unfreeze-encoder-last-epochs` and
`--disable-augmentation-last-epochs` independently activate final-epoch
policies. Zero leaves a policy inactive. Extending a run preserves applied
policies and moves pending ones with the new horizon.

### EMA

Desktop presets enable exponential moving averages. Plain CLI requests
default to off. Set `--use-ema` or `--no-ema` explicitly for comparisons.
The [first update](../src/backend/models/rfdetr/training/optimization/model_ema.cpp)
copies parameters. A skipped Float16 optimizer update advances EMA over
unchanged parameters. Evaluate EMA temporarily, then restore working
weights. Check the selected source in [history](rfdetr-workflows.md#saved-history-and-plots).

## Sparse data planning and stochastic identity

The [data plan](../src/backend/models/rfdetr/training/input/training_data_plan.cpp)
retains physical image IDs across holes. Empty and crowd-only images remain
members. Crowd contributes no foreground support. Shared training uses
the whole dataset. Independent and periodic modes partition by model
before splitting across ranks.

Use deterministic shards for an even baseline. Stratification favors scarce
classes within shard capacity. Rare repeats add bounded seeded draws for
underrepresented support. Compare support, exposure and dropped tails
separately. Repetition cannot supply a missing class.

### Augmentation preparation and transfer

Desktop Train enables GPU augmentation by default. For CLI use `--gpu-augment`.
[Controls](gui-interaction.md#augmentation-controls) change probabilities
and strengths. The [planner](../src/backend/models/rfdetr/training/input/gpu_augment.cpp)
selects donors from logical history. Only selected missing pixels need
upload. A cache hit must preserve the chosen instance and its mask.

For a new group, extend the [reflected options](reflection.md#nested-training-options),
sampling plan and GPU transform together. Compare image, box, mask, joint
and flip correspondence with fixed draws and different worker counts.

## Supervision choices

Use Hungarian assignment for the stock objective. Match-Free and denoising
are independent options for detection and segmentation with decoder layers.
Keypoint models and zero-decoder Atto require Hungarian without denoising.
Check [supported combinations](../src/backend/models/rfdetr/contract/training_supervision.h)
before enabling capture. Keep training-only state in the session and out
of deployment. For a numerical change, use the [independent comparison](validation.md#independent-upstream-diagnostic).

## Native selective compilation

Start with ordinary execution to establish numerical behavior. Selective
capture, the training default, reuses bounded model and criterion regions
while the host still owns target preparation, assignment and updates.
Measure the same draws after warmup. Optimizer fusion is independent.

### FullTrace and export

FullTrace captures the whole model forward. Shape, requested outputs and
mask presence affect specialization. Use ordinary or selective execution
for target-dependent denoising and Match-Free training. ONNX export uses
an independent inference clone so tracing leaves the working model's mode
and execution state intact. Check [deployment precision](rfdetr-workflows.md#deployment-precision)
and compare the resulting artifact with held-out data.
