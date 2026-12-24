# RF-DETR workflows and artifacts

[Wiki index](README.md) · [Commands](commands.md) · [Datasets](datasets.md) · [Training](rfdetr-training.md) · [GUI](gui-interaction.md#training-validation-and-prediction)

Train, Validate, Predict and Export share model selection/preparation. An explicit
[primary action](gui-interaction.md#training-validation-and-prediction) settles
settings, prepares model inputs, inspects inputs and starts its owner. Preparation
errors end that request in session Status. Model-card preparation and workflow
execution progress remain separate. Each captures its [compute device](gpu-execution.md#workflow-device-selection);
Train retains ordered multi-GPU and remote-provider execution.

## Backend ownership

[Core model/state admission](architecture.md#native-domain-work) exposes ordinary
C++ APIs. `src/backend/models/rfdetr/training/` separates runtime owners:

| Header | Responsibility |
| --- | --- |
| [training_lanes](../src/backend/models/rfdetr/training/detail/training_lanes.h) | Physical workers, logical contributions, gradient handoff and events |
| [training_metrics](../src/backend/models/rfdetr/training/detail/training_metrics.h) | GPU scalar accumulation and completed metric decision |
| [training_snapshot](../src/backend/models/rfdetr/training/detail/training_snapshot.h) | Ordinary/EMA snapshots and continuation save/load |
| [native_optimizer_private](../src/backend/models/rfdetr/training/detail/native_optimizer_private.h) | Typed AdamW/Muon/SGD groups/state/update/archive |
| [target_builder_private](../src/backend/models/rfdetr/training/detail/target_builder_private.h) | Target staging, scratch and consumer leases |
| [evaluation_runtime](../src/backend/models/rfdetr/training/detail/evaluation_runtime.h) | Evaluation lanes, buffers, validation and sample writer |
| [checkpoint](../src/backend/models/rfdetr/training/checkpoint.h) | Weight normalization/loading and continuation inspection |

Definitions stay with their ordinary source files. Reflected
[metric contracts](../src/backend/models/rfdetr/contract/training_metrics.h)
independently own persisted/browser structure. [Build ownership](build.md#target-declarations-and-precompiled-headers)
defines membership and header isolation. The [ONNX lowerer](../src/backend/models/rfdetr/export/onnx_lowering.cpp)
emits the earliest dependency-ready original ordinal, including nested blocks,
using O(log V) heap operations; dependencies are deduplicated and cycles rejected.

## Class identity and model admission

The immutable [ClassCatalog](../src/backend/data/catalog/class_catalog.h) owns
exact foreground names and joint schemas. These identities are distinct:

| Identity | Meaning |
| --- | --- |
| Source category ID | Dataset adapter identity |
| Foreground reference | Dense zero-based catalog index |
| Output slot | Physical classifier axis, including unused/background slots |
| External output ID | Identity required by an external format |

Compiled data preserves source IDs separately and rejects name truncation.
Training splits need the same ordered catalog/joint schema; standalone evaluation
can admit an explicitly verified permutation of identical names/meaning.
[ModelClassLayout](../src/backend/models/rfdetr/contract/class_layout.h) records
catalog, slot roles, score/no-object encoding and provenance. Fresh native
training uses sigmoid logits, one trailing unused slot and all-negative
no-object supervision. Physical ranking precedes removal of unused/background
slots. Softmax metadata does not enable unsupported softmax execution.

Native [version-5 checkpoints](model-merging.md#artifact-layout-and-formats)
embed complete canonical configuration and class layout; supported historical
version 4 is also readable. External assets need supported embedded metadata,
verified official metadata, or a digest-bound `--class-layout` descriptor.
The `<artifact>.classes.json` companion binds the layout and any declared
output roles and task contract to the artifact's SHA-256. Version 1 carries model
meaning. Version 2 also carries the deployment record. ONNX can embed both
kinds of information. A serialized engine gets them from its adjacent
companion or an explicitly selected digest-bound descriptor.
Admission checks descriptor digests, output roles, physical dimensions and
agreement among supplied records. An artifact with known class meaning can
still have unknown deployment precision. [Class admission](../src/backend/models/rfdetr/core/class_artifact.cpp) · [Descriptor format](../src/backend/models/rfdetr/core/class_layout.cpp)

Unresolved external output can remain visibly raw but cannot enter semantic
evaluation. Products carry their reference domain/catalog. Mask buffers are
consumed only when the result declares them available. Transfer maps class/joint
dependent tensors by exact class and joint names, including classifier, encoder,
DN/Match-Free and GroupPose axes; shared joints must agree in OKS sigmas,
named flip partners and connections. Unmatched destinations keep initialization.
Resume requires exact class/joint layout and continuation, without remapping.

The [checkpoint bridge](../src/backend/models/rfdetr/training/rfdetr_checkpoint_bridge.py)
normalizes model/bare tensor dictionaries, module `state_dict()` and Lightning
envelopes once. Lightning selects `model.` entries, strips that prefix and an
immediate `_orig_mod.`, and rejects empty inventories/collisions. Supplied topology
is evidence checked against canonical configuration; unsupported or conflicting
backbones, attention/projector/head shapes and schema masks fail admission.
Supported GroupPose state is active; non-keypoint bookkeeping is admitted only
in its exact empty form. Verified official legacy normalization is asset-bound,
including query-prefix and unused Preview projection handling.

[State admission](../src/backend/models/rfdetr/core/model_state_load.h) separates
exact, required-core and explicit partial transfer. Prediction/export/ordinary
initialization require a complete compatible core before publication; damaged
archives cannot silently become mostly random models. Reports retain loaded,
missing, unexpected, incompatible and deliberately initialized names. Fresh
transfer owns compatible query adaptation; Resume keeps stricter inventories.

## Model input and detection selection

The [preset catalog](../src/backend/models/rfdetr/contract/preset_catalog.h) owns
all 16 presets, topology, resolution, assets, task coefficients and licenses:

| Task / family | Presets | Default candidates |
| --- | --- | ---: |
| Detection, DINOv2-Small | Nano, Small, Medium, Large | 300 |
| Detection, PE-Core-T | Atto | 300 |
| Detection, PE-Core-T | Femto, Pico | 200 |
| Detection, DINOv2-Base | XLarge, 2XLarge | 300 |
| Segmentation, DINOv2-Small | Nano, Small | 100 |
| Segmentation, DINOv2-Small | Medium, Large | 200 |
| Segmentation, DINOv2-Small | XLarge, 2XLarge | 300 |
| Keypoints, DINOv2-Small, GroupPose | Keypoint Preview | 100 |

Canonical names use `rf-detr-*`; 2XLarge is `xxlarge`, with `2xlarge` aliases.
Lookup is case-sensitive and also admits declared upstream class names. Plus
weights retain their catalog-declared license; consult [NOTICE](../NOTICE).
Atto has no decoder. Keypoint Preview has a dual keypoint projector, background-
first official person layout and the named 17-joint COCO person schema. Dataset
admission supplies class/joint meaning; topology is never inferred from size labels.

Compiled planar RGB float32 lies in `[0,1]` with [stored geometry](datasets.md#resize-geometry).
[GpuBatchPreprocessor](../src/backend/models/rfdetr/core/gpu_batch_preprocessor.h)
normalizes once on GPU: mean `[0.485,0.456,0.406]`, std `[0.229,0.224,0.225]`.
Augmentation uses the same constants. Borrowed/preview pixels remain raw;
separate reusable model-input storage waits for consumers before reuse. Native,
ONNX and TensorRT share preparation for compiled, image and video inputs.

The native model has two output selections. Training requests the decoder,
encoder and task outputs needed by its objective. Native inference requests
final predictions. It still runs the encoder proposal selection, decoder
refinement and segmentation spatial blocks needed for those predictions.
Atto uses its encoder prediction directly. For segmentation, mask metrics or
sample demand can request a final mask, including when a box-only pass selects
a sample. [Model](../src/backend/models/rfdetr/core/model.cpp)
· [Native inference lane](../src/backend/models/rfdetr/inference/native_inference_lane.cpp)

Ordinary image files Stretch to model resolution using selected [RGB resize](datasets.md#rgb-resampling-methods),
default Native, before normalization. CLI `predict --resize-method` and GUI image
radios select it; compiled pixels/video preparation are unaffected. File lanes
retain host/resize capacity and pinned uploads through H2D completion.

[Postprocessing](../src/backend/models/rfdetr/core/postprocess.cpp) sigmoids the
complete query×class axis, stably ranks flattened physical scores, then selects
the budget. Equal scores keep flattened order. Class-layout filtering removes
unused/background entries afterward without refill. Boxes, scores, classes,
masks and joints retain selected query identity. Box corners clip to the canvas
and, for compiled Letterbox, the stored content rectangle.

Automatic selection uses **StableSort**. The explicit **Bounded** method
packs an FP32 probability and its inverse flattened ordinal into each
[CUDA ranking key](../src/backend/models/rfdetr/core/postprocess_select_cuda.cu),
then orders only the requested top entries. It requires contiguous CUDA rows
wider than 4,096, a positive budget at most one quarter of the row width
and a total element count representable in 32 bits. Other nonempty selections
use StableSort. Eager keys are reused for matching device, stream and shape.
Captured keys belong to the graph. Both methods preserve the same ties and
class filtering. Reduced allocator demand alone has not established an
end-to-end latency benefit. See [native profiles](validation.md#rf-detr-inference-profiles)
and [paired measurements](validation.md#packaged-performance-comparisons).

Live also requests the original proposal corners. It uses both coordinate
sets to decide spatial rules and retain candidate provenance for training
samples. Its fused Live input path uses the same normalization constants.
[Live decisions](live-samples.md#classes-and-regions) · [Live preprocessing](gpu-execution.md#live-inference-and-retained-results)

| Count | Meaning |
| --- | --- |
| Physical queries | Admitted architecture/checkpoint |
| `num_select` | Model default physical ranking budget |
| Output capacity | Checked bound from requested budget and available query/class pairs |
| Survivors | Valid semantic entries after filtering/confidence; may be fewer than capacity |
| COCO maxDets | Independent per-image/per-category evaluation caps |

CLI `evaluate`/`validate --candidate-count 0` uses model defaults;
`--eval-max-dets 0` uses evaluation defaults. Predict's
`--max-dets-per-image` defaults to 500; zero uses model selection count, without
changing evaluation policy. Custom/resumed configurations retain admitted counts.

Keypoint postprocessing selects each physical class's joint rows and fuses
findability-weighted positional uncertainty into detection confidence after
physical ranking. Zero-width schemas skip fusion; inactive joints stay masked.
Joint confidence is sigmoid findability, not ground-truth visibility. Coordinates
and precision transform together through image geometry. Named JSON records
`keypoint_space: original_image_pixels`, joint name, xy, confidence, precision
Cholesky and covariance. Covariance inversion uses double precision before
float output; invalid uncertainty remains unavailable rather than fabricated.

## Shared weights selection

The model card shows the current selection. Click the model name for the
catalog or choose a custom file through the application picker. Preparation
and cancellation stay with the workflow. [Model controls](gui-interaction.md#training-validation-and-prediction)

| Workflow | Inputs |
| --- | --- |
| Train | `.pt`, `.pth`, `.ckpt`, `.safetensors`; `.json` session manifests for Resume |
| Validate / Predict / Live | Weights, `.onnx`, `.engine`, `.trt` |
| Export | `.pt` weights or a floating source `.onnx` |

The [compatibility catalog](../src/controller/contracts/model_selection.h)
classifies extensions; normal artifact/class admission still applies. These
cards have no separate backend-kind/Class layout controls. A new custom
selection clears an unrelated descriptor; CLI/native descriptor routes remain.
Only Train exposes From scratch and Transfer/Resume. From scratch keeps canonical
preset selection; selecting a custom artifact turns scratch off and uses
[checkpoint continuation](#checkpoints-and-continuation).
Confirming the file in the picker applies it to the initiating workflow.
Selection and preparation use independent workflow widget identities.
Failures enter [session Status](gui-interaction.md#session-status).

Live presents this selection in its **Model** card. Native runs
weights directly. ONNX runs a supplied ONNX file or converts weights.
TensorRT runs a supplied engine or builds one from ONNX, converting weights to
ONNX first when needed. Live prepares the selection in the background using the
same verified bundles as Export. Export publishes the requested files in its
run directory. [Live controls](gui-interaction.md#live-capture-and-analysis) · [Model asset cache](build.md#model-asset-cache)

Validate and Predict run a selected ONNX or engine as supplied by default.
Native weights retain the chosen native execution precision. Requesting a
deployment build prepares the chosen ONNX or TensorRT target from weights or
a floating ONNX source. A validation report records the request and the
admitted deployment facts separately for each backend. [CLI selection](commands.md#rf-detr-deployment-commands) · [Validate](../src/backend/models/rfdetr/inference/validate.cpp)

## Training initialization

Train admits exactly one initialization source:

| Selection | Required input and result |
| --- | --- |
| From scratch | Known catalog preset; verified original pretrained base encoder plus a newly seeded RF-DETR detector |
| Transfer | Detector weights; starts a fresh training session and maps compatible class/joint state |
| Resume | Complete `session.json`; restores the admitted model and training state exactly |

From scratch is off by default. It supports all 16 presets, requires training and
validation data, and rejects detector weights, Resume, or a class-layout override
in the same request. The compiled data supplies class/joint meaning and admitted
resolution; preset topology, stock task losses and ordinary query policy remain
in force. A base encoder alone is not a Validate/Predict/Export model.

Preparation acquires the preset's original encoder through the shared
[model asset cache](build.md#model-asset-cache); Start imports it into the fresh
model. The [training reference](rfdetr-training.md#pretrained-encoder-initialization)
owns source mapping, complete-state admission and adaptation. The
[CLI reference](commands.md#training-request-selection) gives `--from-scratch`
usage; [Iced controls](gui-interaction.md#scratch-and-continuation-controls) own
checkbox behavior and selection changes.

Saved scratch-origin sessions Resume without the original encoder file, cache,
or network. Their emitted detector weights support ordinary Transfer, Validate,
Predict and Export. Optional [encoder provenance](model-merging.md#encoder-provenance)
describes origin without changing continuation or model compatibility.

## Run output directories

**Auto Output** starts enabled. Accepted execution reserves the next `run-NNNN`,
starting at `run-0001` and expanding beyond four digits, without overwriting:

| Workflow | Root | Products |
| --- | --- | --- |
| Train | `./output/train` | Checkpoints, history, epoch samples, training evaluation and [optional selected-model deployment](rfdetr-training.md#deploying-the-selected-model) |
| Validate | `./output/validate` | `report.json`, up to six `samples/sample-<dataset-index>.png` |
| Predict | `./output/predict` | Optional image/compiled `predictions.json`, source-specific media |
| Export | `./output/export` | Requested `model.onnx`/`model.engine` and class companions |
| Explore | `./output/explore` | A `dataset/` child containing the [filtered Directory dataset](datasets.md#directory-datasets-exported-by-explore) |

**Browse Output** selects manual output. Train, Validate, Predict and Export
can use a new or empty manual directory directly. Fresh runs in occupied
directories receive a numbered child. Explore always uses a fresh numbered run
under the selected root and publishes its `dataset/` child atomically.
An exclusive `.mmltk-run-claim` reserves every run, even with saving disabled.
Reservation follows native admission. Filesystem errors reach the owning
workflow as operation failures.
[Run reservation](../src/controller/services/training/run_output.cpp) owns the
algorithm; systems own outcome policy. Train Resume has additional rules below.

Configured, active and completed paths remain distinct. The card shows admitted
directory, committed artifacts/samples and partial-video recovery; changed manual
selection shows **Next output**. Auto clears manual selection without deletion.
Settings store selections, not resolved automatic paths. CLI output arguments
remain explicit and independent of GUI reservation.

## Export formats

Choose ONNX, TensorRT or both. Both formats start enabled. Export checks that
at least one is selected before reserving output. It prepares the graph once
and compiles those exact bytes when an engine is requested. An ONNX-only
export ends after publication. TensorRT-only uses a private intermediate.
If engine compilation fails or is cancelled after
a requested ONNX was published, the ONNX remains available. [Export owner](../src/controller/subsystems/export/export_run.cpp) · [CLI examples](commands.md#rf-detr-deployment-commands)

### Deployment precision

An explicit build accepts weights or an admitted FP32 ONNX source. Weights
are traced from a private inference snapshot to an FP32 baseline. Their normal
execution mode and training state survive the trace. Graph conversion and
calibration run in C++. Historical weight formats can use the existing
checkpoint import bridge before tracing. [Graph preparation](../src/backend/models/rfdetr/export/engine_build.cpp) · [Trace behavior](rfdetr-training.md#fulltrace-and-export)

| Graph choice | Result |
| --- | --- |
| FP32 | A floating-point baseline with the admitted model inputs and outputs. |
| FP16 (default) | Eligible weights, constants and operations use half precision. The converter retains the external floating I/O types, casts around operators requiring FP32 and preserves FP32 accumulation for native half-precision attention. |
| Mixed INT8/FP16 | A calibrated graph with signed INT8 weights and explicit QuantizeLinear/DequantizeLinear operations at selected inputs. Other operators keep the floating path. ONNX and TensorRT use the same TensorRT deployment recipe. |

The mixed planner identifies eligible backbone and decoder weights, their
activation inputs, and compatible attention projections in graph order.
Calibration uses bounded ONNX Runtime CUDA probes on replayable FP32 inputs.
Detection measures channel scales for SmoothQuant, activation ranges and MLP
bias corrections. Segmentation and keypoints use activation ranges. The
emitter applies per-output-channel weight scales and per-tensor activation
scales to a separate graph. The original weights and externally visible
output roles retain their meaning. [Deployment recipe pin](../tools/oracle/rfdetr_sources.json) · [Placement](../src/backend/models/rfdetr/export/quantization_plan.cpp) · [Calibration and emission](../src/backend/models/rfdetr/export/quantization_calibration.cpp)

Builds default to a fixed batch of one. Native weights trace at the requested
fixed batch. A floating ONNX input with a dynamic batch dimension can specify
a TensorRT profile with minimum one, the requested optimum and a positive
maximum at least as large as the optimum. Mixed preparation requires a fixed
batch and FP32 input. To use an existing reduced-precision graph, select it as
supplied. A serialized engine runs as supplied. [Admission](../src/backend/models/rfdetr/export/deployment_input.cpp) · [Builder and runtime precision](gpu-execution.md#model-backend-precision)

The version-1 deployment record contains the graph precision, recipe, source
identity when available, and for mixed graphs the calibration digest,
preprocessing identifier and real row count. Prepared ONNX stores the record
under `mmltk.rfdetr.deployment`. A published engine carries it in its
digest-bound companion. A filename or FP32 binding supplies no evidence of
internal arithmetic. [Deployment contract](../src/backend/models/rfdetr/contract/deployment.h) · [Artifact inspection](gpu-execution.md#model-artifact-inspection)

### Choosing calibration data

Use images representative of the intended workload. Mixed preparation requires
one calibration source. Only Train can select its admitted training split
without an explicit path. Validation and test data enter calibration only by
explicit selection. [Replayable calibration reader](../src/backend/models/rfdetr/export/calibration_reader.cpp)

| Source | Rows and preprocessing |
| --- | --- |
| Image directory | The first 100 matching regular files by sorted path by default, directly under the directory. Accepted extensions are JPG, JPEG, PNG, BMP and WebP, case-insensitive. Resource forks beginning with `._` are skipped. The reader applies orientation, converts channels, stretches with half-pixel bilinear sampling without antialiasing, and normalizes once. |
| Normalized array | Every row of a finite floating-point NCHW `.npy` with matching channel count and spatial dimensions. Rows convert to FP32 and already include model normalization. |
| Compiled dataset or selected training split | The first 100 eligible slots in stored order by default. Planar RGB geometry must match the model. Calibration uses the stored pixels and applies ImageNet normalization once. |

The directory and compiled limits are adjustable. A short final batch repeats
its last real row to satisfy fixed bindings. Statistics that average rows count
only real samples. [Image preprocessing](../src/backend/models/rfdetr/export/calibration_image.cpp)

## Training inputs and output destination

Train requires compiled train/validation. **Infer train/validation splits** uses
`train.bin`/`val.bin` under compiled output. Source/output retain Browse; disabling
inference reveals train/validation/optional test text fields without per-split
browsers. Test is never inferred, survives toggles, and must be cleared manually
to disable. A selected test must be readable and share the ordered catalog/joint
schema; absent test does not block training. [Materialization](../src/controller/subsystems/system/compute_intent_materializer.cpp)
and native Dataset inspection own admission.

Train's Browse Output additionally loads supported saved charts and selects
[saved-session continuation](#checkpoints-and-continuation) without starting work.
Empty/unrelated folders clear charts;
either `run.json` or `metrics.jsonl` claims history and requires both current
artifacts. Auto clears manual selection; Start selects live charts.
Transfer uses absent/empty manual output directly, populated output gets a child.
Resume reuses manual output only when the admitted session is there and session,
attempt, evaluated weights and class layout match history; otherwise it reserves
a fresh child, even under empty manual output. Auto always reserves a fresh child.
[TrainRunStore](../src/controller/services/training/train_run_store.cpp) owns GUI
admission; CLI uses explicit `--output-dir`.

Validate's **Open Dataset** sets an independent override; empty override follows
Train's effective validation split, including inference. Native settings resolve
it. Changing inherited input cancels pending Start just like explicit input.

## Local training failures

Failed local training publishes bounded child cause/exit status to Status;
signals retain their number. Explicit **CUDA out of memory** includes allocator
detail and suggests reducing batch or lanes. Generic exit/signal alone is not
OOM. Configured workload is preserved; no automatic retry/tuning occurs.
[Failure reporting](logging.md#local-training-failures) owns extraction and
quiet fatal stderr; [training](rfdetr-training.md) owns numerical policy.

## Training and query limits

Continuous boxes remain targets through geometry; vanished raster masks do not
delete valid boxes. Crowd stays in evaluation but not foreground supervision or
copy-paste. Segmentation requires masks for non-crowd targets, distinguishing
missing from present-empty. Hungarian focal costs use configured alpha in dense
and CUDA paths. Keypoint training preserves named schema/visibility and requires
Hungarian without DN; zero-decoder Atto shares that supervision restriction.

More targets than queries is valid: all targets reach supervision; rectangular
assignment matches at most the smaller dimension per group. Automatic queries
respect the model cap, explicit overrides are validated and Resume retains
saved query/selection counts. `run.json` records resolved policy/data limits.

[MatcherWorkspace](../src/backend/models/rfdetr/core/detail/matcher_workspace.h)
packs FP32 per-layer/image matrices with active count
`sum_l sum_i(Q_l × T_i)`. Checked prefixes retain separate input-target and
output offsets; device/NUMA-pinned buffers reuse high-water capacity, with one
settled D2H for assignment. Padded-shape overflow admission and full-domain
nonfinite sanitization still apply. Deformable forward uses overwrite-only
output; backward accumulation requires zeros.

The GUI **Exponential moving average** control and CLI `--use-ema` / `--no-ema`
set whether the run maintains shadow weights. Evaluation selects
EMA temporarily then restores working weights/mode. [Training](rfdetr-training.md#ema)
defines updates, including AMP skips; [merging](model-merging.md) defines source
trajectories and frozen final selection/test. These are not accuracy guarantees.

## Checkpoints and continuation

[Whole-session Resume](model-merging.md#whole-session-resume) requires
`session.json` and the complete immutable generation, even for one model.
Individual archives/candidates/soups are Transfer/deployment inputs.
Train's Transfer/Resume radios never start work. Catalog and standalone weights
use Transfer. Browse Output loads history and, when the directory has a saved
session, selects it for Resume after native inspection. Custom Weights accepts
`session.json` directly. A native checkpoint selected from a run directory (or
its `generations/<generation>` directory) offers Transfer from the exact selected
weights or Resume from that run's latest complete session. The UI shows the
resolved Resume path. Selecting a saved artifact turns From scratch off.
An absent, incompatible or damaged companion session leaves valid weights
available for Transfer and reports why Resume is unavailable.
Selecting saved training history with a missing or damaged session reports an
inspection failure; choose valid weights for Transfer or another output directory.
Saved custom paths use the same inspection/Prepare Resume path; CLI accepts `--resume`.

Inspection is worker-owned/cancellable and checks archive, continuation,
optimizer/EMA inventory, immutable evidence and physical generation lease.
Selecting the same path again refreshes it; errors do not auto-retry. Resume Start
restores saved settings, settles them and passes retained admission directly to
Training, bypassing ordinary weight preparation. Only the still-current explicit
Start can proceed; a path/history manifest alone cannot authorize Resume.

## Live training progress

Startup reports compiled opening and sampling preparation separately. Loaders
share mappings and readers, while sampling reads class support to establish
the schedule and continuation state. [Compiled loading](datasets.md#loading-a-compiled-file)

During training, `completed_images` and `total_images` count global logical
images for the reported model's current epoch. Complete accumulation windows
define the total. The distribution record reports unused tails separately.

Each training-session evaluation starts with zero completed images and batches.
Its totals come from the admitted split and loader, including a partial last
batch. The session reports completed images and batches after CPU matches merge
in order. Intermediate updates are limited to one per second. The final update
includes metric reduction, required sample output and settlement of the borrowed
weights. Elapsed time and rates start afresh for each pass. The native record
identifies what is running. [Session](../src/backend/models/rfdetr/training/train.cpp)

| `evaluation_purpose` | Source of the evaluated weights |
| --- | --- |
| `ScheduledValidation` | The admitted model and `Ordinary` or `Ema` weights, or the periodic session's synchronized `Ordinary` weights |
| `SelectionValidation` | A session-level `Soup` candidate being scored on validation data |
| `FinalTest` | The frozen selected output, with its model ID and weight kind, on the optional test split |

Completed epoch and successful terminal records keep training-pass quantities
for history. The GUI
uses the live record's counts and rate to display progress and estimate time
remaining. [Dashboard behavior](gui-interaction.md#training-and-validation-progress)

## Saved history and plots

History format **3** is independent of [continuation/artifact formats](model-merging.md#artifact-layout-and-formats).
Unsupported history versions are rejected. Canonical [metric declarations](../src/backend/models/rfdetr/contract/training_metrics.h)
include source/session/model identity, execution/query/data facts, round/merge,
distribution and selected-output metadata.

Bounded readers accept older saved configurations containing a boolean
`validation_loss` and discard that setting on load. A stored `val_loss`
observation remains readable. Current passes record evaluation metrics only.
Older records can omit `evaluation_purpose`. [Request migration](../src/backend/models/rfdetr/contract/workflow_requests.cpp)
· [Checkpoint reader](../src/backend/models/rfdetr/training/training_continuation.cpp)

| File | Contents |
| --- | --- |
| `run.json` | Run/attempt, configuration, execution/query facts, catalog/layout, evaluated weights, Resume and optional encoder provenance |
| `metrics.jsonl` | Append-only typed records, sequence/attempt/role, gaps and progress |
| `progress.json` | Latest record, retained sources and optional final result for process client |
| `log.txt` | Epoch summary projections |
| `results.json` | Final projection |

[Telemetry](../src/backend/models/rfdetr/training/telemetry_writer.cpp) serializes
once, appends history before progress publication and retains epoch/final write
order. Training submits bounded records without waiting for UI/disk; intermediate
records coalesce, epoch/terminal records have reserved custody. Contention,
capacity or persistence failure marks incomplete history and posts Status while
training continues; checkpoint failures remain operation failures. Live cadence
is at most once/second plus immediate phase/epoch/terminal updates. Optional
uncomputed values stay absent; LR comes from optimizer/schedule.

The telemetry worker caches primary-device NVML utilization, used/total bytes
and temperature for one second across models, selecting by PCI identity. Rank
zero is sampled under DDP; counters include other applications. Collection adds
no CUDA synchronization, subprocess or worker. Missing NVML/sensors/queries leave
optional gaps without failing training; older format-3 records remain readable.
GUI displays memory in GiB; throughput is epoch-average images/second. CLI/GUI
produce the same telemetry.

Hungarian main components are raw; Match-Free main components are weighted.
Auxiliary/DN are separate weighted groups; correspondence overlaps. Only total
is the complete optimized objective: displayed components must not be summed.

Saved history pages contain at most 32 records. Generation/byte cursors reject
replacement/truncation and wait at incomplete trailing appends. A saved run
requires both a valid manifest and a metrics stream. A directory containing
neither opens with an empty history. A metric source combines scope, model ID
and evaluated weights. The chart catalog offers
scheduled model trajectories and, for periodic averaging, the synchronized
Ordinary trajectory. Shared gradients uses model ID zero. The default source
prefers the configured weight kind, then the lowest ID. A transient selection
trial or final-test record describes its own source on the live card.
Current and saved histories retain independent source selections and
share the dashboard's checked chart types.

Scheduled evaluation contributes one observation/source/epoch, without duplicate
latest values from live/terminal records. Missing measurements remain gaps.
Selected output separately shows method/artifact/ingredients/checksums/validation;
first-cause model failures retain identity. Optional final test is native output,
not a GUI trajectory. [Dashboard](gui-interaction.md#training-dashboard) defines
bounded storage, axes and interaction.

## Evaluation metrics and retained samples

GUI Validate and CLI `evaluate` select one backend. CLI `validate` retains ordered
multi-backend comparisons/reports. Validation opens the compiled split once
and shares its immutable catalog, mapping and index with sample selection,
ground truth and each selected backend. Compatible backends reuse the ground
truth and reset their prediction matches. Each backend reads the ordered pixel
prefix through its prepared loader. Training-session and standalone evaluation
both compare final predictions to ground truth. Training-session evaluation
retains compact summaries, and standalone Validate also retains metric detail.
[Evaluation readback and matching](gpu-execution.md#evaluation-readback-and-matching)
· [CLI settings](commands.md#native-cli)

[Evaluator](../src/backend/models/rfdetr/core/evaluator.cpp)
and [metric declarations](../src/backend/models/rfdetr/contract/evaluation_metrics.h)
define:

- Box/mask AP at IoU 0.50–0.95 by 0.05, AP50/AP75, area/per-class details and
  101-point interpolated precision-recall. AR caps are `1,min(10,cap),cap`, default
  `[1,10,500]`, independently of candidates; `--eval-max-dets` changes the cap.
- Keypoint AP/AR uses schema OKS sigmas, 0.50–0.95 thresholds, fixed cap 20 and
  all/medium/large areas; small is unavailable. Annotated joints (visible or
  occluded) contribute; all-unannotated targets follow expanded-box OKS ignore
  semantics. Unequal joint-count groups retain upstream category-count weighting.
- Confidence P/R/F1 uses IoU/OKS 0.50 at the first threshold maximizing macro F1
  among classes with ground truth on the 0.00–1.00 grid by 0.01; it is not an
  average across the AP threshold axis.

Stored source area controls box/mask ranges; [fallback](datasets.md#instance-records)
and optional [mask recovery](benchmark-datasets.md#optional-dropped-mask-recovery)
provide it when needed. Inclusive boundaries are `32²`/`96²`. Unmatched detection
area is mapped back to source units before range exclusion. Crowd determines
initial ignore; raw `ignore` is preserved but not OR-ed in. Ordinary nonignored
GT wins matching priority; crowd uses intersection/detection area and permits
repeat matches without TP/FP or positive denominator contribution. Area-ignored
GT is also excluded. Source order/duplicate annotations are retained; equal IoU
chooses the last within an ignore group, and score ties keep prediction order.
Prefix partial sorting and early settled-threshold exits preserve those rules.

No eligible GT means unavailable metrics. Valid keypoint output with zero
detections contributes zero AP when eligible GT exists; it needs no joint-data
pointer. Task, stride and capacity checks still apply, and nonempty predictions
must supply their class's active joints. Box+mask requires every GT to declare
a mask; empty is valid. Compiled masks do not recover discarded source resolution,
and exact AP retains detection-proportional matching records.

One evaluation pass captures up to six distinct random samples, with pixels,
predictions and GT; smaller populations leave empty atlas cells. [ValidationSamples](../src/controller/subsystems/validate/detail/validation_samples.cpp)
separates progressive capture from immutable displayed detail membership.
Opening detail freezes its view; closing after success returns to completed
population without another inference. An incumbent detail retains its return
atlas during replacement; failed/cancelled replacement restores it. Selection
uses identities paired with displayed pixels. Render refusal retains image/
metadata, permits one automatic retry/request and explicit close retry after
exhaustion. Capture bookkeeping retires only after the requested atlas completes;
logical settlement/browser consumption and [physical retirement](gpu-execution.md#workflow-runtime-retirement)
remain distinct.

[Display confidence](gui-interaction.md#display-confidence) filters retained
preview detections only; it changes no evaluation/results/raw samples/import.
The fixed twelve GUI rows show AP50:95/AP50/AP75, AP by area, AR at recorded caps
and AR by area, with Boxes and available Masks/OKS columns; unavailable is `—`.
Native detail pages hold at most four rows; GUI has no metric/IoU/recall/page
selectors.

Start captures labels/layers/boxes/masks/joints/uncertainty/confidence for required
sample output through [ValidationRunPreview](../src/controller/contracts/validation_display.h).
[Sample output](../src/controller/subsystems/validate/detail/validation_sample_output.cpp)
saves each selected ID once as `samples/sample-<dataset-index>.png`, at native
geometry with class names and Validation composition. Preparation preserves
that payload; later edits/pan/zoom/browser availability cannot change saving.
Required PNG writes settle before success. Save failure retains metrics/report/
completed PNGs and reports image-output cause; interactive adoption is optional.

Scheduled training validation writes `eval_samples/epoch_N.png` (one-based N),
under run root for Shared or `model-<ID>/ordinary|ema/` otherwise. It renders
the sampled predictions with numeric category labels. Its retained writer
permits one outstanding PNG, reuses pinned image storage and finishes the
write before the pass completes. Selection trials and final test compute metrics
without creating an epoch PNG. [Sample writer](../src/backend/models/rfdetr/core/draw.cpp)

## Incremental prediction

GUI Predict accepts compiled data, one image or a local video with batch **1**;
CLI supports `--batch-size`, compiled data and repeatable `--image`, not GUI video
selection. [PredictionSession](../src/backend/models/rfdetr/inference/predict.cpp)
retains backend/workspace and delivers incrementally, requesting source pixels
only for consumers. Latest preview replaces earlier images. Borrowed reads last
through copies; contained preview failure need not fail semantic prediction.

Requested masks materialize only for confidence survivors in bounded chunks.
[Readback](../src/backend/models/rfdetr/inference/prediction_capacity.h) packs
when device bytes plus page-rounded pinned bytes beat dense host storage and the
complete allocation inventory fits the chunk budget; otherwise dense booleans
are used. Preview-only demand performs no encoded-mask host readback. Packing
is row-major low-bit-first, `ceil(width×height/8)` bytes, on current CUDA stream
including legacy default; host RLE waits for settlement. Encoding carries runs
across 64-bit words, ignores tail bits and retains scalar runs/area/limits and
partial state on capacity failure. Storage grows with emitted runs. [Preview
storage](gpu-execution.md#prediction-preview-storage) owns separate GPU pixels/masks.

Video source owns decode/timestamps/EOF; Predict paces and supports interruptible
Pause/Resume/Stop. Unknown totals show completed work/activity. Pending controls
handle events before replies. EOF completes, Stop cancels; latest preview survives.
Image/compiled JSON is default-on independently of media saving. A temporary
sibling becomes `predictions.json` only on success; failure/cancellation removes
it and preserves existing output. It records source/model/backend, class domain/
layout and per-image records, with `row_major_start_length` masks and admitted
names/joint schema. Video never writes prediction JSON.

## Prediction samples and Full video

| Source | Initial choice | Media |
| --- | --- | --- |
| Single image | Save sample on | `sample.png` |
| Compiled dataset | Saving on, Percent %=10 | `samples/sample-<dataset-index>.png` |
| Video | Saving on, Full; Samples count=6 | `prediction.mkv` or `samples/frame-<decoded-index>.png` |

Compiled Percent accepts integers 1–100 and saves `ceil(count×percent/100)`;
Total accepts 1 through inspected count, initially min(6,count). It stays disabled
until count is known, clamps on source change and revalidates at Start. Uniform
subsets are without replacement, retaining the smaller selected/excluded set;
full selection needs no random-index storage. Inference order/limits do not
change. An inference limit smaller than requested samples is refused.

Video Samples reservoirs use actual decoded frames and O(requested count)
storage; declared totals are advisory. Replacement PNG completes before deleting
the old slot. Too few frames retain available samples and report requested/
observed/saved shortfall; decode/write failures keep their own cause and products.

Start captures composition settings. Saving uses native geometry and the same
inference delivery, independently of browser/another pass. Semantic captions use
class names; unresolved IDs show **Raw slot**. PNG publication is atomic with
owned staging and reusable pinned transfers through settlement.

Full uses H.264/Matroska, original timestamps/durations and admitted audio.
Hardware encoding is tried first; software H.264 may be selected before opening,
never mid-file. No codec/container/bitrate controls exist. Pauses affect wall time,
not output timing. Bounded encoder/audio/GPU custody uses worker backpressure.
During work output is `prediction.partial.mkv`; drain/trailer/file settlement and
rename publish `prediction.mkv`. Failure/cancellation keeps partial media/PNGs.
Flushed MKV clusters can remain playable without trailer/rename, but buffered tail
may be lost and no usable cluster means no playback guarantee. Output identifies
partial paths separately from committed artifacts.
