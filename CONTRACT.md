# Application Architecture

This is the authoritative architecture for the Linux, CUDA, and Wayland
application. It defines system boundaries, resource ownership, and stable
product outcomes. Implementation and action plans converge toward it.

## Ownership

The application shell constructs independent ordinary C++ product systems and
supplies narrow dependencies and the application event sink. Each system owns
its mutable domain state and workload execution, exposing a cohesive public API,
direct typed methods, minimal reflected snapshots, and typed UI events.
Consumers use that owner's
API, snapshots, or borrowed reads. Generated bindings project native facts;
mutation remains with the owner.

| Concept | Sole mutable owner |
| --- | --- |
| Application construction, connections, and shutdown request | Application shell |
| Local HTTP/WebSocket listener, active peer, transport queues, and backpressure | Browser server |
| Application settings and their persistence | Settings system |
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
| DMA setup progress and read-only system facts | Native settings system |
| Host authorization, package and boot integrity, and protected storage access | Scoped host helper |
| Firefox process lifetime and Linux process registrations | Firefox process owner |
| Persistent source storage per physical GPU, disjoint grants, clean cache and physical retirement across local workers | Native application or standalone CLI parent |
| Final Vulkan display images, independent backing allocations, views, external timelines, browser sample storage, graphics queues, swapchain, compositor cadence, and Wayland presentation | Firefox graphics integration |

Shared input and rendering facilities serve every workspace source. Product
systems retain domain interaction and content ownership; the common renderer
draws retained content independently of input and computation. Presentation
coordinates foreground routing and graphics admission.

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

Canonical C++ declarations own domain facts and operations. C++26 reflection
derives validation, exhaustive dispatch, schema identity, and typed bindings
from those declarations. Ordinary classes own behavior and private state;
Rust/Iced owns presentation and interaction. The Studio site supplies routes,
component composition, visible copy, style and local behavior at build time.
It compiles into the same Iced application as the handwritten widgets.
A selectable layout arranges the same control groups and supplies their
appearance and sizing. Packaged and locally supplied layouts use one
validated language. A local launch can also replace approved display
literals before Iced starts. The compiled component graph fixes behavior,
data access, asset identity, routing and actions.
Firefox hosts the canvas. The application owns layout and interaction.

Components receive explicit inputs, child content and action capabilities.
Rust controllers supply state and decide which actions are available.
Rebuilding a view observes that state without submitting actions. Stable
keys preserve local interaction across reordering. Unmount releases
transient state. Explicitly retained choices can survive within their
owner's lifetime. Native work and retained products have independent
lifetimes.

The local application connection carries validated input, operations, and
logical state through bounded transport. Schema agreement precedes snapshot
installation; loss of essential continuity reconnects to current snapshots.
The separate FD graphics connection carries completed images, paired metadata,
and GPU ownership. Application state and display readiness progress independently.

Typed results update the Rust presentation model; UI actions reach the owning
C++ system. Components retain local interaction state, and destination pages
select their foreground sources. The [source guide](docs/architecture.md) locates
these boundaries.

## Product interface

Detection, segmentation, and keypoint models use Train, Validate, Predict, Live,
and Export with task-aware admission and outputs.

Train, Validate, Predict, and Export share model preparation, artifact selection,
and output presentation while retaining independent admission and execution.
Explicit start actions capture validated settings, inputs, destinations, and
compute-device choices; active operations expose cancellation. Completed artifacts
and previews survive interruption or failure, and success settles required output
writes.

Export prepares floating-point or calibrated mixed-precision deployment graphs.
The same prepared graph can be published as ONNX and compiled for TensorRT.
Validate, Predict and Live can run a supplied artifact or request preparation.
Training can deploy its frozen selection after the native run settles. The
training result, published artifacts and deployment outcome remain independently
available. Model and class meaning survive conversion, and verified precision
and calibration provenance travel with the artifact.

Validation and exploration share viewers while retaining their own results and
display policies. Explore exports the committed filtered order as a Directory
dataset of clean compiled-resolution images. Each retained object belongs to a
visible class and has every requested annotation type. Export preserves geometry
and annotation meaning while browsing continues independently. Stopping
exploration closes its dataset and previews, releasing their resources after
active work and readers settle. Prediction owns incremental
image/video processing and output policy; native media facilities preserve source
timing, audio, and interrupted output. Display filtering preserves inference,
evaluation, and annotation meaning.
Annotation owns atomic import, ordered editing, undo/redo, and explicit saving.
Upscale consumes the selected native source.

Live requests permission to capture one monitor by default. It admits the saved GPU
and, for video input, the camera at Start. Capture and inference share that GPU
for the run. Live selects its model independently of Predict and Export. Capture
continues through model preparation, inference, sample writing and presentation
backpressure. Continuous monitor capture at a known cadence targets a usable GPU
input within one source period. Raw preview gives way to an immutable analyzed
image paired with its exact source, original confidence and decisions.

Camera and monitor capture select transport independently. Automatic selection
checks the current hardware, presentation session and negotiated mode.
It can choose the ordinary route before direct capture begins.
An explicit direct USB request checks the presentation session at Start
and keeps receiving through browser replacement. Automatic direct capture
remains bound to the admitting presentation session.
Strict capture reports the failing step and releases the device for retry.
A direct run ends on loss of its admitted route. USB publishes only complete, validated,
device-visible frames. When readers occupy the available outputs, USB continues
receiving and counts valid arrivals dropped under pressure without overwriting
any reader. Monitor capture retains the producer's allocation until
the last GPU read and returns it through the original stream. Same-device
conversion writes the required destination once. Cross-device direct capture
requires verified write-only publication and return.

The native parent chooses source storage from live capabilities at startup.
Automatic readers prefer direct transfer and can fall back before submission.
Explicit transfer choices remain binding. Dedicated raw storage always
requires separate authorization. The producer owns evidence of the actual
transfer and physical completion through the last consumer. Status inspection
observes existing ownership.

Screen and camera use the full admitted source until the user configures
crops. Explicit regions fit the source and receiver and have disjoint interiors.
Editing previews the full source and pauses inference. Invalid saved layouts
remain editable with their original offsets and sizes. Applying an empty layout
restores full-source processing. Applying or cancelling a valid edit resumes
processing on the same session and retains compatible engines.

Live uses prewarmed, independent crop executions sharing immutable model weights.
One complete source generation supplies every crop; the next execution selects
the newest ready input. Waiting input is replaceable and capture advances
independently of inference, decisions and presentation. Source order and elapsed
freshness are independent of display cadence. Persistent execution prepares each
final model input directly and joins results in source coordinates with duplicate
suppression. GPU-triggered detection requires verified source visibility,
complete inference and independent capture progress.
The completed image and detections travel together through decisions and
publication within ten newer source frames. Completed sample work remains
independent of presentation.
While capture continues, Live can hold the drawn result or the next completed
analysis. Ordinary Annotation import takes the visible detections and authored
masks from the selected image. Training review retains the held selection and
its proposal decisions. Stopping preserves the last processed image for editing
and upscaling. Readers retain their images across capture GPU changes.

Settings persists ordered class, region and assist preferences. Live owns
effective decisions and previews. Class rules retain catalog meaning and
spatial rules apply to their admitted capture mapping. Live and Annotation
share color, edge and connected-selection semantics.
Ordered assist layers refine current masks and fitted boxes independently of
assist-overlay visibility, while retaining original model geometry and confidence
for review. Class regions can build masks from current image selections where
the model supplies no qualifying object. Each frame re-evaluates the region's
recipe; model confidence remains an inference fact. Saved samples and Annotation
receive the edited masks, including masks authored without a model detection.
Class stacking removes front-mask coverage from lower classes consistently in
the workspace and training samples, retaining transparent holes and equal-level
overlap. All classes begin at the back until the user changes their order.
Live collects qualifying background examples or a user-kept sample. Whole inference crops can be designated
as background and independently included in automatic collection; each qualifying
crop publishes its own clean resized image with empty labels. Annotation owns reviewed edits,
history and explicit publication of a reviewed revision. Both publish clean
whole-crop pixels and corresponding training labels using the same Directory
format. Dataset supplies validated compiled geometry when requested. Capture,
model input and saved image dimensions remain independent.

Optional Live tracking retains object identity across frames and crop boundaries.
Smoothing uses recent observations of stitched objects and aligns their displayed
boxes and masks. Original model geometry and confidence remain available for
training and review.

Rust/Iced scales themed workspaces and their surrounding controls together
across desktop widths. Layout and theme are independent user preferences.
All layouts expose the same destinations and workflow actions.
Each workflow retains its drafts and contextual editors
and presents progress alongside the operation. Live and Annotation give the
source image a stable canvas with independently scrolling controls. Native
viewers retain their image geometry and input mapping as controls reflow.
Train shows the active training or evaluation pass independently of the source
and charts selected for its dashboard. The dashboard uses the selected run's
measurements, preserves gaps and retains each chart's view as the layout changes.

File and folder selection uses an Iced dialog over bounded pages of native
filesystem entries. The file-dialog system enforces the launch scope and
settles each selection. The foreground surface owns input and restores focus
when it closes. Navigation exposes System Info, Settings and Status. System Info
separates observed resources and routes from explicitly requested host actions.
Status stays reachable across dialogs and retains a bounded in-memory history
of warnings and errors across reconnects. Each notice identifies its source
and reports the outcome of copying its details through the packaged
application's clipboard. Browser recovery remains available if Iced cannot
render.
[Workflow behavior and artifacts](docs/rfdetr-workflows.md) and
[GUI interaction](docs/gui-interaction.md) have their detailed references.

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

Fresh task models may initialize from a pretrained base encoder with new detector
weights. Models share a verified initialization while retaining independent
trajectories.
The session shares each model's admitted epoch schedule across its consumers.
Workers may prepare the next input while committed work runs. Model execution
follows the admitted draw order, parameter version and distributed dependencies.
Logical batches and training semantics survive changes in physical concurrency.
Each draw has one global sample order. Workers own contiguous shares, including
empty shares, while every contribution uses the same global supervision counts.
Automatic placement measures full training turns with isolated state. All
workers agree on the counts and joint device budgets before the session
persists them and releases the first draw.

Model layers own normalization math and ordinary running buffers. Training
orders statistics and derivatives within each logical draw. Trainable
BatchNorm uses global statistics by default. Experimental alternating scope
retains independent card and global banks across epoch boundaries and Resume.
Representative training draws recalibrate the evaluation and export buffers
after card-local training. Gradients remain global in both scopes.
Periodic averaging weights models by images in successful updates. Validation
and final selection use a common evaluation context independently of merge
cadence. Each validation pass runs inference and computes evaluation metrics from
final predictions and dataset annotations. Individual artifacts survive selection
or export failure.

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

Resume restores the complete session independently of its initialization source;
Transfer maps deployment weights by class meaning. Final test consumes the frozen
selection. Metrics and persistence progress independently of browser rendering.
Selecting an existing training output selects its saved session for Resume.
Weights selected from a saved run offer Transfer from those weights or Resume
from that run's latest complete session, with the continuation source visible.

Inference workflows own bounded parallel lanes with ordered delivery. Immutable
weights may be shared and each lane retains its mutable execution and storage.
Compatible fixed-shape GPU lanes can warm their bindings before the first
Live image and replay model execution on subsequent inputs.
Evaluation overlaps forward execution, prediction transfers and per-image
matching. The evaluator owns indexed ground truth and merges matches in source
order. Each stage retains borrowed storage through its last physical use.
Readers settle before model weights change or lane pools retire.

## Data and model meaning

An immutable data catalog defines class and keypoint meaning independently of
model execution. Named joints, skeleton connections, horizontal-flip correspondence,
and evaluation meaning belong to each class. Source-visible, occluded, and
unannotated joints remain distinct through data preparation, training, evaluation,
prediction, presentation, and annotation editing.
Dataset categories, catalog references, model output slots, and external identities
remain distinct. Admission validates artifact identity and class meaning.
Unresolved external identities remain raw and are excluded from semantic
evaluation. Systems preserve the declared catalog and reference domain with
their products.

Compilation shares acquisition, retained source caching, and atomic publication
across dataset recipes. Each ready source makes useful progress independently;
image and annotation production join by source identity before publication.
Readers retain consistent source generations through completion and repair.
Compilation retains healthy partial labels and valid background images after
bounded source repair, reports omissions, and excludes unreadable samples.
Required outputs publish together only when both contain healthy samples.
Products retain source identity, annotation meaning, and explicit provenance
completeness, and the relationship between source and derived geometry through
compilation, preview, augmentation, upscaling, and editing. Clean pixels and
semantic planes remain separate until final display composition.

Compiled dataset readers trust compiler-published metadata and consume images
and annotations on demand. Opening uses the recorded index without rescanning
payloads or revalidating per-sample metadata.

Iced applies a common view transform to completed pixels and their metadata,
independently of native product dimensions. Annotation imports preserve the
displayed geometry; derived products retain their source correspondence.
Visibility changes preserve underlying objects. Explore uses the displayed
atlas and its paired metadata for both gallery drawing and selection.
Presentation changes reuse that data across the supported GPU routes.
[Dataset formats and compilation](docs/datasets.md) own the detailed data rules.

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

The native parent retains ten source slots of 11,059,200 bytes per physical
GPU throughout the application lifetime. Local jobs, nested workers, preloads
and cached inputs share that capacity across context and browser replacement.
Each grant fits one slot. Admitted producers place payloads directly in device
memory. Readers acquire a completed generation and retain it through physical
completion. Uncertain retirement closes admission and retains the backing.

Independent producers retain their products and reusable display resources.
Exploration retains its preview sizing, progressive cache and independent final
display allocation.
Capture, inference, held images, samples and editing share checked views of the
same clean generation. Input and logical work progress independently of browser
availability. Product handoffs retain borrowed reads until physical completion.
The native image owner preserves bounded GPU preimages before exclusive edits
and orders restoration after the last edited read. The document and its journal
retain immutable meaning and edit identity. Concurrent clean readers keep
their generation while native rendering combines the drawing layers once
into the required final display allocation.

Firefox allocates and exports final RGBA display storage. It can also sample
a compatible native source range directly through a read-only buffer binding.
The two presentation mailboxes refer to completed publications independently
of the physical source slots. Native CUDA owns imported access and producer
completion. Persistent front/back buffers exchange roles after completed
writes, with GPU semaphores ordering access. Image-dependent metadata travels
with its exact image. Firefox checks the graphics range and transports opaque
application metadata. Rust interprets the generated native types.

Firefox samples shared storage directly where supported and otherwise uses a
bounded reusable GPU copy. The last completed image remains drawable through
new work, capacity growth, and presentation failure. Producers, readers, and
draws retain storage, backing, devices, and contexts until physical use
settles, including across browser replacement and process exit.

Wayland GPU presentation is the sole display path. The display device follows
the Wayland session independently of workflow compute devices; producers own
required transfers between them. Same-device display stays on the GPU, and
Firefox owns presentation cadence independently of capture.
[GPU execution](docs/gpu-execution.md) owns allocation and transfer details.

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
and retained products continue. Replacement preserves physical GPU custody;
unsafe retirement and repeated crashes stop recovery instead of creating a loop.

The shell initiates coordinated shutdown; each system settles its own work.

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
retained capacity. Incremental rendering updates affected content; idle, hidden,
and unchanged display work remains quiet. Resource growth and outstanding work
stay bounded.

Live reports the time from source arrival through detection, product publication
and confirmed display. Capture and processing supply their own measurements.
Firefox and Wayland identify the image that reached the screen. The interface
distinguishes measured, estimated and unavailable timing and reports how many
newer source frames have arrived. Capture scheduling and graphics ownership
progress independently of these observations. Live can replace an unread
source with a newer one while keeping acquired reads safe and each analysis
paired with its source. Validation distinguishes such replacements from
capture loss and reports virtual display estimates separately from confirmed
physical presentation.

Opt-in diagnostics provide system and failure context. Disabled routine diagnostics
do no diagnostic work. Diagnostic identities observe behavior; product ordering,
validity, and resource lifetime remain independent of them. Crashes and fatal
operation or process failures report a concise cause on stderr even when
diagnostics are disabled. Healthy shutdown remains quiet.
[Logging](docs/logging.md) owns operational details.
