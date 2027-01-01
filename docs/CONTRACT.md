# Application Architecture

This contract defines system boundaries, resource ownership and product
guarantees for the Linux, CUDA and Wayland application. Implementation and
plans converge toward it. The [source guide](architecture.md) explains how
the systems fit together and why each boundary exists. The [handbook](README.md)
describes how to operate, change and validate them. Each declaration owns
its API contract. The [generated reference](build.md#documentation-site)
publishes that contract once for all consumers, including generated bindings.

## Ownership

The shell constructs independent ordinary C++ systems with narrow dependencies
and an application event sink. Each system owns mutable domain state, execution
and mutation. Consumers use its direct typed API, minimal reflected snapshots,
typed UI events or borrowed reads. Generated bindings project native facts.

| Concept | Sole mutable owner |
| --- | --- |
| Application construction, connections, and shutdown request | Application shell |
| Local HTTP/WebSocket listener, active peer, transport queues, and backpressure | Browser server |
| Application settings, edit admission, persistence, DMA setup progress and read-only system facts | Settings system |
| Scoped directory browsing, path validation and file selection settlement | File-dialog system |
| Dataset compilation and artifact inspection | Dataset system |
| Model selection, weight acquisition, and admission | Model system |
| Local and remote training runs, saved history, and continuation inspection | Training system |
| Validation runs, metrics, and retained sample products | Validation system |
| Deployment graph preparation and model export | Export system |
| Prediction runs, saved media, and latest image products | Prediction system |
| Dataset exploration, preview products, and filtered dataset export | Exploration system |
| Editable annotation documents, editing history and reviewed training samples | Annotation system |
| Upscale work and derived image products | Upscale system |
| Live capture, inference policy, sample collection, and image products | Live system |
| Foreground source routing, workspace admission, and graphics connection lifetime | Presentation system |
| Navigation, drafts, modal visibility, scroll, selection, and typed event reduction | Rust presentation model and the component owning each UI fact |
| Widgets, view transforms, styling, image metadata interpretation, and retained redraw images | Owning Rust/Iced components |
| Host authorization, package and boot integrity, and protected storage access | Scoped host helper |
| Firefox process lifetime and Linux process registrations | Firefox process owner |
| Persistent source storage per physical GPU, disjoint grants, clean cache and physical retirement across local workers | Native application or standalone CLI parent |
| Final Vulkan display images, independent backing allocations, views, external timelines, browser sample storage, graphics queues, swapchain, compositor cadence, and Wayland presentation | Firefox graphics integration |

All workspace sources share input and rendering. Product systems own domain
interaction and content. Presentation routes the foreground and admits
graphics. The common renderer draws retained content independently of input
and computation.

## Model, presentation model, and views

```text
  C++ systems (model)
    reflected types, snapshots, events, operations,
    defaults, validation, catalogs, domain display facts
                      │
            generated typed Rust module
                      │
          CBOR over bidirectional WebSockets
                      │
                      ▼
  Rust presentation model (controller/view-model)
    navigation, drafts, modal visibility, scroll, selection,
    typed event reduction, typed intent submission
                      │
                      ▼
  Iced views  ◀─────────────────────────  compiled Studio site
    widgets, layout, input and drawing     pages, slots, styles and actions
```

C++26 reflection derives validation, exhaustive dispatch, schema identity
and bindings from canonical domain declarations. Settings edits, CLI options
and persisted projections share native constraints. Each external format
owns its names and migrations. Ordinary systems own behavior, private state
and event delivery decisions. Typed results update the Rust presentation
model. UI actions reach the owning C++ system.

- **Composition.** Studio compiles routes, components, visible copy, styles
  and local behavior into the Iced application. Packaged and local
  layouts use one validated language to arrange, size and style the same
  control groups. A local launch can replace approved display literals before
  Iced starts. The compiled graph fixes behavior, data access, asset identity,
  routing and actions. Firefox hosts the canvas. The application owns layout
  and interaction.
- **Interaction.** Rust controllers supply state and available actions.
  Components receive explicit inputs, children and action capabilities.
  Rebuilding a view observes state without submitting actions. Stable keys
  preserve local interaction across reordering. Unmount releases transient
  state. Explicitly retained choices can live as long as their owner. Native work and
  retained products have independent lifetimes.
- **Connections.** Bounded local transport carries validated input, operations
  and logical state. Schema agreement precedes snapshot installation.
  Essential continuity loss triggers reconnection to current snapshots.
  Destination pages select foreground sources. A separate FD connection
  carries completed images, paired metadata and GPU ownership. Application
  state and display readiness progress independently.

## Product interface

### Workflows and artifacts

Train, Validate, Predict, Live and Export admit detection, segmentation and
keypoint models and produce task-specific outputs. Train, Validate, Predict
and Export share model preparation, artifact selection and output presentation.
Each admits and runs its own operations. Start captures validated settings,
inputs, destinations and compute devices. Active work supports cancellation.
Completed artifacts and previews survive interruption or failure. Required
writes settle before success.

| Workflow | Outcome |
| --- | --- |
| Export | Prepare a floating-point or calibrated mixed-precision graph. Publish the same graph as ONNX and compile it for TensorRT. Preserve model and class meaning, verified precision and calibration provenance. |
| Validate, Predict and Live | Run a supplied artifact or request preparation. |
| Train and Resume | Publish the native selection for explicit desktop Export. CLI training can also request deployment after settlement. Training results, published artifacts and recorded deployment outcomes remain independently available. |
| Validate and Explore | Share viewers while retaining independent results and display policies. |
| Explore | Export committed filtered order as a Directory dataset of clean compiled-resolution images. Retain only objects of visible classes with every requested annotation type. Preserve geometry and annotation meaning while browsing continues. Stop closes the dataset and previews and releases resources after active work and readers settle. |
| Predict | Process images and video incrementally and own output policy. Desktop batch size is one. CLI batches are configurable. Native media preserves source timing, audio and interrupted output. |
| Annotation | Import atomically, order edits, support undo/redo and save explicitly. |
| Upscale | Consume the selected native source. |

Display filtering preserves inference, evaluation and annotation meaning.

### Live capture and transport

Live requests permission for one monitor by default. Start admits the saved
GPU and, for video input, the camera. Capture and inference share that GPU
for the run. Live selects models independently of Predict and Export. Capture
continues through model preparation, inference, sample writes and presentation
backpressure. At known cadence, continuous monitor capture targets usable GPU
input within one source period. Raw preview gives way to an immutable analysis
paired with its exact source, original confidence and decisions.

Camera and monitor choose transport independently. Automatic selection checks
current hardware, presentation session and negotiated mode.

| Route | Admission and retirement |
| --- | --- |
| Automatic monitor | Prefer direct DMA. After recoverable refusal or route loss, safely retire direct access and continue on the authorized monitor. Prefer a GPU copy to a shared-memory upload. Report downgrade, cause and active transfer. Permission loss, device loss or uncertain retirement ends capture. |
| Direct USB | Explicit requests check the presentation session at Start and keep receiving through browser replacement. Automatic direct capture remains bound to the admitting presentation session. Loss of the admitted route ends the run. |
| Strict capture | Report the failing step and release the device for retry. End the run on loss of the admitted route. |

USB publishes complete, validated, device-visible frames only. With all outputs
held by readers, it keeps receiving and counts valid dropped arrivals without
overwriting images in use. Monitor capture retains the producer allocation through
the last GPU read and returns it via the original stream. Same-device conversion
writes the destination once. Cross-device direct capture requires verified
write-only publication and return.

At startup the native parent selects source storage from live capabilities.
Automatic readers prefer direct transfer and may fall back before submission.
Explicit transfer choices remain binding. Dedicated raw storage requires
separate authorization. The producer owns evidence of actual transfer and
physical completion through the last consumer. Status inspection observes existing ownership.

### Live regions and analysis

- **Regions.** Screen and camera default to the full admitted source. Regions
  fit the source and receiver, select a model and may restrict its classes.
  Regions assigned to different models may overlap or nest. Regions sharing
  a model slot have disjoint interiors.
- **Editing.** Preview the full source and pause inference. Invalid saved
  layouts remain editable with original offsets and sizes. Applying an empty
  layout restores full-source processing. Applying or cancelling a valid edit
  resumes on the same session with compatible engines.
- **Models.** Live keeps up to four models ready on one capture GPU. Prewarmed
  crops use independent contexts and share immutable weights for the same
  model. An unavailable model leaves its regions without inference. Healthy
  models continue. Automatic collection requires complete analysis.
- **Execution.** One complete source generation supplies all crops. Each
  execution selects the newest ready input. Capture may replace waiting input
  and advances independently of inference, decisions and presentation.
  Persistent execution prepares each final input directly and joins results
  in source coordinates with duplicate suppression. Compatible named classes
  retain one meaning. GPU-triggered detection requires verified source
  visibility, complete inference and independent capture progress.
- **Freshness.** Source order and elapsed freshness are independent of display
  cadence. Live admits completed analyses within ten newer source frames.
  Publication preserves that limit except for intentional pacing. Pixels,
  decisions and labels travel together. Completed sample work is independent
  of presentation.
- **Tracking.** Optional tracking retains identity across frames and crop
  boundaries. Smoothing aligns boxes and masks using observations of stitched
  objects. Live defaults to the latest completed analysis. Optional pacing
  gradually adds delay while smoothed detections are visible and removes it
  when they disappear. The selected image uses centered observations of the
  same object. Training and review retain original geometry and confidence.

### Review, samples and learning profiles

Live can hold the drawn result or next completed analysis while capture
continues. Ordinary Annotation import takes visible detections and authored
masks from the selected image. Training review keeps the held selection and
proposal decisions. Stop clears preview, labels and image interaction. Live
retains the last processed image for explicit review, annotation and
upscaling. Hiding the image or leaving Live ends review. New capture waits
for its own frames. Readers retain images across capture GPU changes.

Settings persists ordered class, region and assist preferences. Live owns
effective decisions and previews. Class rules retain catalog meaning. Spatial
rules apply to their admitted capture mapping. Live and Annotation share
color, edge and connected-selection semantics.

- Ordered assist layers refine current masks and fitted boxes independently
  of overlay visibility. Review retains original model geometry and confidence.
  Class regions can build masks from image selections without a qualifying
  detection. Each frame reevaluates the recipe. Confidence remains a model fact.
  Annotation and saved samples receive all edited and authored masks.
- Class stacking removes front-mask coverage from lower classes in the
  workspace and training samples, preserving holes and equal-level overlap.
  All classes remain at the back until the user changes their order.
- Live collects qualifying backgrounds or a user-kept sample. Whole inference
  crops can be designated as background and individually enabled for automatic
  collection. Each qualifying crop publishes a clean resized image with empty
  labels. Annotation owns reviewed edits, history and explicit publication
  of a reviewed revision. Both writers publish clean whole-crop pixels with
  corresponding Directory training labels. Dataset provides validated compiled
  geometry on request. Capture, model input and saved dimensions are independent.

A shared native catalog loads learning profiles from JSON. Each profile binds
an ordered annotation catalog, training preset and native capture size.
Selecting a profile in Train restores its latest compatible checkpoint and
history when available. Training starts only on explicit request.
Profiled samples keep the selected crop's clean pixels and local annotation
geometry. Training and inference transform those pixels to model input size.
A compiled class subset owns its labels and identifies immutable source images.
Profiles can share pixels while retaining independent class order and
training identity.

### Desktop interaction

- Rust/Iced scales themed workspaces and surrounding controls together across
  desktop widths. Layout and theme are independent preferences. All layouts
  expose the same destinations and actions. Related editors share bounded
  sizes within groups. Groups reflow within their panes, keeping actions near
  settings. Each workflow retains drafts and contextual editors and shows
  progress alongside the operation.
- Live and Annotation use a stable source canvas with independently scrolling
  controls. Native viewers preserve geometry and input mapping as controls
  reflow. Train shows the active training or evaluation pass independently of
  dashboard source and chart choices. Charts use the selected run's measurements,
  preserve gaps and retain each view across layout changes.
- Iced file and folder dialogs page through bounded native entries. The native
  file-dialog system enforces launch scope and settles selections. The
  foreground surface owns input and restores focus on close.
- Navigation exposes System Info, Settings and Status. System Info separates
  observations of resources and routes from explicit host actions. Status
  remains reachable over dialogs and retains a bounded in-memory warning and
  error history across reconnects. Notices identify their source and report
  the outcome of copying details through the packaged clipboard. Browser
  recovery remains available if Iced cannot render.

See [workflow behavior and artifacts](rfdetr-workflows.md) and
[GUI interaction](gui-interaction.md).

## Training lanes and handoffs

Native training separates logical lanes from physical execution capacity. The
session owns data planning and distributed communication order. Each logical
model owns its optimizer and training state, with an AdamW, Muon, or SGD recipe.

```text
SHARED GRADIENTS                    INDEPENDENT / PERIODIC
┌─────────────────────────────┐    ┌─────────────────────────────────┐
│ Logical lanes               │    │ Lane A → Model A + optimizer A  │
│       ↓ gradients           │    │ Lane B → Model B + optimizer B  │
│ One model + one optimizer   │    │   …                             │
└─────────────────────────────┘    └─────────────────────────────────┘

EVERY MODEL • distributed data parallel (DDP) across all selected GPUs
Global microbatches → GPU slices → gradient SUM → agreed optimizer update

PERIODIC ONLY • after admitted work settles
Model weights → native average → every model on every GPU
                Optimizers and other training state stay per model
```

- **Initialization.** Fresh task models can pair a pretrained base encoder
  with new detector weights. Models share verified initialization and retain
  independent trajectories.
- **Placement.** Automatic placement measures full training turns with isolated
  state. All workers agree on counts and joint device budgets before the
  session persists them and releases the first draw.
- **Execution.** The session shares each model's admitted epoch schedule across
  consumers. Workers may prepare the next input during committed work.
  Execution respects draw order, parameter version and distributed dependencies.
  Each draw has one global sample order. Workers own contiguous, possibly empty
  shares and use the same global supervision counts. Logical batches and
  training semantics survive changes in physical concurrency.
- **Normalization.** Layers own normalization math and running buffers.
  Training orders statistics and derivatives within each draw. Trainable
  BatchNorm defaults to global statistics. Experimental alternating scope
  retains separate card and global banks across epochs and Resume. After
  card-local training, representative draws recalibrate evaluation and export
  buffers. Gradients stay global in both scopes.
- **Selection.** Periodic averaging weights each model by images in successful
  updates. Validation and final selection share an evaluation context
  independently of merge cadence. Each validation pass runs inference and
  computes metrics from final predictions and dataset annotations. Individual
  artifacts survive selection or export failure.

```text
TRAINING PRODUCTS
Complete immutable session ───────────────────────→ exact Resume

Retained model candidates → native selection / weight averaging
                                             │
                                             ▼
                                  frozen native artifact
                                             ├─ final test
                                             ├─ export
                                             └─ Transfer
```

Resume restores a complete session regardless of initialization source.
Transfer maps deployment weights by class meaning. Final test uses the frozen
selection. Metrics and persistence progress independently of browser rendering.
Selecting a training output selects its saved session for Resume. Saved run
weights offer Transfer from those weights or Resume from the latest complete
session, with the continuation source visible.

Inference uses bounded parallel lanes with ordered delivery. Lanes own mutable
execution and storage and may share immutable weights from one admitted
artifact. Compatible fixed-shape GPU lanes can warm bindings before the
first Live image and replay execution on later inputs. Evaluation overlaps
forward execution, prediction transfers and per-image matching. The
evaluator indexes ground truth and merges matches in source order. Each
stage retains borrowed storage through last physical use. Readers settle
before weights change or pools retire.

## Data and model meaning

- **Catalog.** Immutable class and keypoint meaning is independent of model
  execution. Each class defines named joints, skeleton connections, horizontal
  flip correspondence and evaluation meaning. Source-visible, occluded and unannotated
  joints stay distinct through preparation, training, evaluation, prediction,
  presentation and editing.
- **Identity.** Keep dataset categories, catalog references, model output slots
  and external identities distinct. Admission validates artifact identity and
  class meaning. Unresolved external identities stay raw and outside semantic
  evaluation. Products retain the declared catalog and reference domain.
- **Compilation.** Recipes share acquisition, retained source caches and atomic
  publication. Ready sources advance independently. Image and annotation
  production join by source identity. Readers retain consistent generations
  through completion and repair. After bounded repair, retain healthy partial
  labels and valid backgrounds, report omissions and exclude unreadable
  samples. Publish required outputs together only when both have healthy
  samples.
- **Provenance.** Preserve source identity, annotation meaning, explicit
  provenance completeness and source-to-derived geometry through compilation,
  preview, augmentation, upscaling and editing. Keep clean pixels and semantic
  planes separate until final display composition.
- **Reading.** Compiled readers trust compiler metadata. Open from the recorded
  index without rescanning payloads or revalidating per-sample metadata. Read
  images and annotations on demand.
- **Display.** Iced transforms completed pixels and metadata together,
  independently of native dimensions. Annotation imports preserve displayed
  geometry. Derived products retain source correspondence. Visibility changes
  preserve objects. Explore draws and selects against the displayed atlas and
  paired metadata, reusing them across supported GPU presentation routes.

See [dataset formats and compilation](datasets.md).

## GPU buffer flow

```text
Shared native source storage → independent products and display workspaces
                      │ completed image, attached metadata, ready semaphore
                      ▼
FD graphics connection: Vulkan allocations and CUDA/Vulkan handoffs
                      │ latest completed image with GPU read custody
                      ▼
Iced workspace drawing → Firefox swapchain/compositor → Wayland
                      │ final GPU read and reuse semaphore
                      └──────────────────────→ producer back-buffer reuse
```

| Boundary | Storage and release |
| --- | --- |
| Native parent | Retain ten source slots of 11,059,200 bytes each per physical GPU for the application lifetime. Local jobs, nested workers, preloads and caches share capacity across context and browser replacement. Each grant fits one slot. Admitted producers write directly to device memory. Readers hold completed generations through physical completion. Uncertain retirement closes admission and retains backing. |
| Product systems | Retain independent products and reusable display resources. Explore owns preview sizing, progressive cache and independent final display allocation. Capture, inference, held images, samples and editing share checked views of one clean generation. Input and logical work progress independently of browser availability. |
| Native editing | Preserve bounded GPU preimages before exclusive edits. Restore after the last edited read. Documents and journals retain immutable meaning and edit identity. Concurrent clean readers keep their generation. Native rendering combines layers once into the required display allocation. |
| Firefox and CUDA | Firefox allocates and exports final RGBA storage and can directly sample compatible native ranges through read-only buffer bindings. Native CUDA owns imported access and producer completion. Persistent front and back buffers swap after completed writes. GPU semaphores order access. |
| Publication | Two presentation mailboxes refer to completed publications independently of physical source slots. Metadata travels with its exact image. Firefox checks the graphics range and transports opaque metadata. Rust interprets generated native types. |
| Sampling | Firefox samples shared storage directly where supported, otherwise through a bounded reusable GPU copy. The last completed image stays drawable during new work, capacity growth and presentation failure. |

Producers, readers and draws retain borrowed reads, storage, backing, devices
and contexts through physical completion, including browser replacement and
process exit. Wayland GPU presentation is the sole display path. The display
device follows the Wayland session independently of compute devices. Producers
own required transfers. Same-device display stays on the GPU. Firefox controls
presentation cadence independently of capture. See [GPU execution](gpu-execution.md).

## Execution, failure, and shutdown

Each long-running system owns its workers, cancellation, GPU context, and
bounded working storage. Device-local CPU and memory placement and required
execution policies are verified before work is admitted. Event-driven execution
allows independent systems to progress concurrently.

Discrete jobs report busy while occupied. Accepted input and document commands
retain their required order independently of rendering. Failures become typed
outcomes at the owning boundary, preserve useful causes and valid state, and
retire failed resources safely. Recovery stays within the affected system while
independent systems continue.

Browser crash recovery replaces the UI while native jobs, committed documents,
and retained products continue. Replacement preserves physical GPU custody.
Unsafe retirement or repeated crashes stop recovery to prevent a loop.

The shell coordinates shutdown. Each system settles its own work.

```text
Stop browser ingress → request system stops → return from browser loop
    → stop and join Firefox → join system workers → release resources
```

Capture settles before graphics withdrawal. Presentation releases its borrowed
images before Live retires its runtime. The application releases shared GPU
storage after its consumers finish and while the driver is available.

RAII protects partial construction, borrowed data, asynchronous work, and external
consumers. Release follows physical GPU completion and consumer lifetime through
cancellation, dependency loss, and shutdown.

## Performance and observability

Work follows product changes, demand, and completion notifications. Independent
input, computation, publication, and redraw paths reuse completed products and
retained capacity. Incremental rendering updates affected content. Idle,
hidden and unchanged display work stays quiet. Resource growth and outstanding work
stay bounded.

Live reports source arrival through detection, publication and confirmed
display. Capture and processing provide their own measurements. Firefox and
Wayland identify the displayed image. The interface distinguishes measured,
estimated and unavailable timing. It reports intentional playback delay
separately from total display age and the number of newer source frames.

Capture scheduling and graphics ownership progress independently of timing
observations. Inference measurements distinguish submitted work from
confirmed provider calls. Live may replace unread sources while protecting
acquired reads and pairing each analysis with its input. Validation separates
replacement from capture loss and virtual estimates from confirmed physical
presentation.

Opt-in diagnostics provide system and failure context. Disabled routine
diagnostics do no work. Product ordering, validity and resource lifetime
remain independent of diagnostic identities. Crashes and fatal operation
or process failures always report a concise cause on stderr. Healthy
shutdown stays quiet.
[Logging](logging.md) owns operational details.
