# Multi Model Loader Toolkit

A real time interface for training, prediction, annotation, augmentation, and composition of popular open source models.

## Gallery

All four views ran at once on a single RTX 3090 Ti. RF-DETR Nano kept training on COCO in the background during dataset browsing, neural upscaling and live screen segmentation. Click any screenshot for the full-size view.

<table>
  <tr>
    <td width="50%" valign="top">
      <a href="docs/screenshots/train.png"><img src="docs/screenshots/train.png" width="100%" alt="RF-DETR Nano training on COCO with live loss and learning rate plots"></a><br>
      <strong>Train</strong><br>
      RF-DETR Nano reached <strong>115.2 images/s</strong> at 384 × 384 with a batch size of 32. The dashboard tracks loss, learning rates and class errors as training progresses.
    </td>
    <td width="50%" valign="top">
      <a href="docs/screenshots/live.png"><img src="docs/screenshots/live.png" width="100%" alt="A Firefox window showing a group photo in front of the Live preview with people and bags highlighted"></a><br>
      <strong>Live</strong><br>
      Live captures the desktop, including the Firefox window in the foreground. The enlarged preview behind it shows RF-DETR Seg Nano highlighting people and bags in the browser photo.
    </td>
  </tr>
  <tr>
    <td width="50%" valign="top">
      <a href="docs/screenshots/explore.png"><img src="docs/screenshots/explore.png" width="100%" alt="Explore gallery showing COCO validation images with colored labels, boxes, and masks"></a><br>
      <strong>Explore</strong><br>
      Browse all 5,000 COCO validation images, filter by class, and toggle labels, boxes, and COCONut masks to see exactly what’s in the compiled dataset.
    </td>
    <td width="50%" valign="top">
      <a href="docs/screenshots/explore-viewer.png"><img src="docs/screenshots/explore-viewer.png" width="100%" alt="Explore viewer with neural upscaling selected and individual masks over a crowded scene"></a><br>
      <strong>Explore viewer</strong><br>
      Open a sample, turn on neural upscaling, and zoom in to see where one person’s mask ends and the next begins.
    </td>
  </tr>
</table>

## 🚀 RF-DETR Nano on COCO at 384 × 384

### Compute-normalized comparison

| GPU | Framework | Epoch | Stock TFLOPS | Peak × time (PFLOP) | Epochs/h per 100 TFLOPS ↓ | mmltk ÷ row |
|---|---|---:|---:|---:|---:|---:|
| **RTX 3090 Ti** | **mmltk** | **17m 06s** | **80.0** | **82.1** | **4.39** | **1.00×** |
| RTX PRO 6000 Blackwell | RF-DETR compiled | ≈7m 12s | 503.8 | 217.6 | 1.65 | 2.65× |
| NVIDIA L4 | RF-DETR compiled | ≈35m 00s | 121.0 | 254.1 | 1.42 | 3.10× |
| RTX PRO 6000 Blackwell | RF-DETR 1.11.0 | 9m 11s | 503.8 | 277.6 | 1.30 | 3.38× |
| NVIDIA L4 | RF-DETR 1.11.0 | 46m 13s | 121.0 | 335.5 | 1.07 | 4.09× |
| NVIDIA L4 | RF-DETR 1.9.0 | 96m 41s | 121.0 | 701.9 | 0.51 | 8.55× |

The table ranks runs by **epochs per hour per 100 stock TFLOPS**, highest first. Each GPU uses NVIDIA’s dense FP16/BF16 rating with FP32 accumulation. **Peak × time** estimates the theoretical capacity over one epoch. The last column divides mmltk’s normalized rate by each row’s rate.

The first mmltk epoch processed **118,176 training images** and **5,000 validation images** from COCO 2017 with COCONut annotations. All times include validation. The 3090 Ti and L4 used batches of 32. Blackwell used 128.

**The 3090 Ti ran with extended Tensor Core throughput enabled.** Its normalized rate is **4.39** using the stock 80 TFLOPS rating and **2.23** using the training profile’s estimated 157.4 TFLOPS ceiling. The ratios reflect both hardware and training settings. See the [stock specifications, system measurements and calculations](docs/benchmark-performance.md#rf-detr-nano-on-the-rtx-3090-ti).

### What keeps the 3090 Ti busy

- **[Compile COCO once](docs/datasets.md#why-compiled-loading-is-fast).** The compiled tensors occupy about 219 GB. Training reads them directly, skipping JPEG decoding, image resizing and annotation parsing on each pass.
- **[Move data with DMA](docs/gpu-dma.md#storage-and-tensor-layout).** On supported systems, direct memory access lets NVMe storage feed tensors straight into GPU memory. Auto can also stage batches in reusable pinned RAM and copy them asynchronously. This run recorded Auto without logging which path it took.
- **[Prepare the next batch early](docs/rfdetr-training.md#bounded-next-batch-preparation).** While the GPU works on one batch, mmltk prefetches images, plans augmentations and uploads targets for the next. CUDA handles the image transforms on the GPU.
- **[Get more floating-point throughput](docs/rfdetr-training.md#execution-precision).** Mixed precision lets eligible operations use FP16 Tensor Cores while keeping model weights and matching costs in FP32. Gradient scaling protects small gradients from underflow.
- **[Cut per-step overhead](docs/rfdetr-training.md#native-selective-compilation).** The C++ training loop reuses compiled portions of the model and loss calculations. Fused AdamW updates groups of parameters together, reducing GPU kernel launches.
- **[Overlap validation work](docs/rfdetr-workflows.md#evaluation-metrics-and-retained-samples).** The CPU matches predictions to labels while the GPU processes later batches. All 5,000 validation images took **6.63 seconds** in that first epoch.

## Current State

### Questionable License

Pytorch and Cuda take many many hours to build. Nvidia publishes a container with the latest pytorch and cuda, but it is licensed, so I cannot redistribute it. I do not want to build pytorch and cuda in this repo. So I pull their container, and I take just the selected binaries this repo needs. Our development and runtime images are built independently on Ubuntu 24.04; Nvidia's image is the binary donor. I'm not sure what that means. You can't claim the binaries are licensed if they are not licensed in the pytorch container. Things would get weird really fast.

I'm going to implement yolo26. Glenn is very protective and broadly interprets that GPLv3. This project is open source so it does not affect me in a sense because my modifications are public. [SAM3](https://github.com/facebookresearch/sam3/blob/main/LICENSE) for example, licenses their algorithms. It's explicit. IANAL (UANAL?) so who knows. I'm more of a birdlaw guy. But ultralytics license covers the code. This is C++. So I'm pretty sure they can kick rocks (I love ultralytics, and think they gave a TON to the community, I just mean that colloquially).

I do my best to respect and post licenses. I just post my code as apache license. So if I claim a thing, and then they claim a thing, can they claim a thing against you if you use my thing?   

### OS Compatibility

This is designed to be cuda and linux only. The massive performance gains come from targeted optimizations built around cuda and linux specific systems. You can try mac or windows, but I have not tested it. Windows does have WSL, but you're losing 30% performance and graphics memory to WDM anyway. Mac has Rosetta, but that's always had tenuous functionality. It's my opinion if you're going to be in this space, use linux and until everyone catches up, we're on cuda.

### CLI/RF-DETR

Should be 100% mathematically equivalent to the official python repo. Things like hungarian matching actually use scipys underlying C. Some of the functionality is not. Such as seeded experiments etc. All of the SOTA object detection plays games with that anyway, and I don't feel that raw MAP is an indicator of functional training. I don't think anyone is training on COCO alone and publishing that map. There's libraries that will autotune hyps, they have custom datasets etc. Chasing a peak benchmark is not indicative of general real world performance of training and execution.

### GUI

The GUI is a highly custom Firefox app shell with a Rust UI built on iced. Most ancillary features such as crash reporting, telemetry, WebRTC, and various third-party assets have been pruned entirely. Part of compilation publishes the audited native reflected browser contract, and logical controls communicate typed intents to the native backend over a session-bound WebSocket.

The graphics responsibility is deliberately split. iced/WebGPU owns latency-sensitive presentation work that does not modify the native product: scrolling, responsive layout, hit testing, atlas UV offsets, and detail pan/zoom. The native CUDA systems own compiled-tensor access, pinned gathers, augmentation, resampling, image and annotation products, and neural restoration. Iced draws text labels from the native annotation facts. Each producer keeps its working images private. `PresentationSystem` borrows a typed read view, performs one receiver-owned GPU copy and final composition, waits for that work to complete, and publishes only its own persistent exported backbuffer. Firefox imports that backbuffer for WebGPU/Vulkan composition and Wayland presentation. Browser image delivery stays on the GPU; typed CBOR/WebSocket messages carry application control and state. Iced view transforms reuse the completed browser image.

The independent C++ systems architecture and its failure, shutdown, and GPU resource rules are documented in [CONTRACT.md](CONTRACT.md).

## Third Party and AI Development Workflows

Third party contains aggressively modified upstreams. This project would not exist without AI, but at the same time you can't just say "One high quality C++ plz 🙏". There's a number of workflows this repo leans on to ensure proper class structure, reduced LOC, broadly DRY code, and best practices C++. All code goes through both cross file and within file deduplication, as well as the configured static analysis suites.

## Build

Use Linux on an [x86-64-v3 CPU](docs/build.md#release-builds) with Docker/Buildx,
NVIDIA container GPU access, and Wayland for the GUI.
On a [fresh Ubuntu host](docs/build.md#fresh-ubuntu-host), set up the container
runtime first. From the repository root, bootstrap the wrapper, build and launch.

```bash
./tools/bootstrap/bootstrap_mmltk.sh --launch "$PWD" --build-tools
./mmltk --build
./mmltk --gui
```

Rebuild changed tool sources with `./mmltk --build-tools`. The product build
packages the CLI, browser host, Firefox runtime, and Iced WebAssembly interface.
See [build and cache details](docs/build.md) for prerequisites, tool ownership,
generated bindings, and reusable state.

Open **System Info** beside **Settings** to check the GPU, storage and
active capture routes. [DMA setup and recovery](docs/gpu-dma.md) is separate
from building the application.
For a tour of the seven tabs and their controls, see the
[workspace layout atlas](layout.md).

Open **Settings → Workspace layout** to switch between **Dock** (tabs and
a pinned action), **Sheet** (side navigation) and **Stage** (a **Setup**
drawer and more room for the work). The layout and **Dark mode** save
independently.

To try your own layout, [edit the Studio HTML and SCSS](docs/studio.md#add-a-workspace-layout).
Launch against the edited site with the installed GUI.

```bash
MMLTK_STUDIO_SITE="$PWD/src/frontend/iced/site" ./mmltk --gui
```

Reopen after each edit. Launch without the variable to use the packaged
site. Run `./mmltk --build` to package your edits or change typed controls.

## Live capture

Open **Live** and choose the GPU for capture and inference. For your screen,
click **Start Live** and choose a monitor in the desktop prompt. Use the full
source if it fits, or add a crop below the preview and drag or resize it.
Click **Apply and save**.
For a camera, choose **Video** and select the camera by name and device path.
Click **Start Live**. [Auto](docs/gpu-dma.md#camera-and-desktop-admission)
checks the current hardware and can select V4L2 before streaming when direct
USB capture is unavailable. To use V4L2 explicitly, choose **V4l2** under
**System Info → Live capture → Camera**.
Stop Live to change devices. For a USB camera, `./mmltk --diagnose-usb --video`
shows the link and current mode without starting a stream.

Fresh settings start with the model off and RF-DETR Seg Nano with TensorRT
selected. To run detection, choose a model and engine and turn on
**Enable model**. You can keep watching the raw capture while the model gets
ready. If inference runs more slowly than capture, the detections stay paired
with the image the model saw. [Live capture and analysis](docs/gui-interaction.md#live-capture-and-analysis)

To turn a detection into training data, open **Samples** and choose a compiled
dataset to match, or select **Capture size**. Choose **Hold frame**, then
**Keep** to save it or **Refine** to correct its training labels in Annotation.
For ordinary editing, **Hold and annotate** waits for the next analysis and
opens its visible detections and authored masks.
For recurring false positives, draw a background rectangle and start collection.
Live saves the whole crop with the other qualifying objects. You can compile
the published folder as a Directory dataset. [Collect and review Live samples](docs/live-samples.md)

## Training, validation, and prediction

The RF-DETR catalog includes detection, segmentation, and keypoint models.
Train, Validate, Predict, and Export share model preparation, output selection,
and per-workflow GPU choices. Auto Output creates a new run at Start; a manual
Train destination can also load saved charts. Use **Presets** to browse
the model catalog or open the file picker for custom weights. Status shows
which workflow or service reported a warning or error. Use **Copy details**
to copy it or **Dismiss** to remove it. [Workspace controls](docs/gui-interaction.md#workflow-layout-and-navigation)

Train requires training and validation data; final-test data is optional.
**From scratch** uses a pretrained base encoder with new RF-DETR detector weights
for any catalog preset. Transfer and Resume prepare detector weights or a complete
session before Start. Training supports shared gradients, independent models,
periodic averaging, per-model recipes, and final model selection. GUI presets
enable EMA. Independent/periodic modes and model soups are experimental.

Use **Plots** to pick from nine [training charts](docs/gui-interaction.md#training-dashboard).
Click a title to expand a chart or **Legend** to show and hide curves.
**Latest readings** gives the last recorded value and step for each series
on the page. The live card keeps counting images in the current training,
validation or final-test pass even when the charts show a saved run.

Validate computes metrics from final predictions and presents retained
samples in the shared viewer. Predict accepts compiled data, an image, or
local video. Video supports Pause/Resume/Stop, sample saving, full annotated
H.264/MKV output, and partial media after interruption.
Export writes ONNX, TensorRT, or both. Choose FP32, FP16 (the default), or
mixed INT8/FP16 with representative calibration data. Train can deploy the
selected model when it finishes. Validate, Predict and Live can use a saved
artifact directly. [Deployment choices and calibration](docs/rfdetr-workflows.md#deployment-precision)

Local failures report their cause and exit status. Restarting is explicit.
See the [workflow guide](docs/rfdetr-workflows.md),
[training reference](docs/rfdetr-training.md), and
[merging and Resume reference](docs/model-merging.md) for controls, recipes,
class/joint meaning, artifact admission, and continuation.

The loader reads format 12 and [Tensor13](docs/datasets.md#compiled-binary-format).
Keep the originals when migrating a dataset. Native checkpoints
use format 5 and retain supported format-4 reading. Dataset compilation defaults
to Stretch; Letterbox and explicit
[RGB resampling methods](docs/datasets.md#rgb-resampling-methods) are available.
Explore thumbnails preserve source proportions. In Detail, **Show original
dimensions** restores the source aspect at compiled resolution. Choose a
column count to scan the grid, or use Stage's filmstrip for a larger preview.
To build a new Directory dataset, pick classes in **Selection**, set the
destination and choose **Export visible classes**. It exports matching images
across the whole gallery with clean pixels and the annotations you select. [Explore export](docs/gui-interaction.md#export-visible-classes)

For your data, start with the [Directory dataset format](docs/datasets.md).
Built-in Coco custom and Coconut recipes share a persistent source cache;
Coconut's optional dropped-mask recovery is off by default. Compilation reports
acquisition, labels/masks, pixels, and bounded-repair omissions separately; both
output splits require usable data. Directory and benchmark compilation share CPU
capacity and reusable pinned storage. Perceptual GPU augmentation is a separate
training option. See [benchmark datasets](docs/benchmark-datasets.md) and
[compilation execution](docs/compile-execution.md).

## Quick reference

```bash
./mmltk --help
./mmltk --test list
./mmltk --logs --family latest-wayland-test --triage
```

The [command reference](docs/commands.md) covers CLI and GUI operations.
[Capture performance](docs/validation.md#packaged-performance-comparisons)
explains how to compare packaged runs and read estimated display times.
[Validation](docs/validation.md) covers focused checks, numerical gates, and
hardware acceptance; [logging](docs/logging.md) covers diagnostics and transcripts.
Matched-state numerical checks and measured independent trajectories do not
establish AP, convergence, or throughput equivalence.

Before running `./mmltk --test all` on CUDA, prepare the
[ShiftLUT reference images](docs/validation.md#shiftlut-reference-images).
The suite runs ordinary native, browser JavaScript/Rust,
cleanup/declaration, log-query, and compositor fixtures. Packaged Wayland
acceptance runs separately. See [focused checks](docs/validation.md#native-test-execution)
for receipts and [physical input selection](docs/validation.md#live-camera-capture)
before running on a capture machine. The [unattended screen capture check](docs/validation.md#live-screen-capture)
uses a private monitor and requires no desktop selection. External RF-DETR
tensors and historical sessions require explicit preparation or an existing
evidence path. Ordinary tests skip generation. [Encoder initialization checks](docs/validation.md#encoder-pretraining-evidence)
have their own `--with-upstream=encoder-pretraining` selection.
[Timing benchmarks](docs/validation.md#timing-benchmarks) and
[dataset profiles](docs/validation.md#data-compilation-and-resampling-profiles),
including full Coconut measurements, are also opt-in.

## Codebase

Independent C++ systems own application work; Rust/Iced owns presentation and
interaction. Native rendering publishes completed images with their geometry
and labels through a GPU graphics connection. Firefox owns reusable Vulkan
display storage and Wayland presentation cadence; the interface can redraw the
last completed image while native work continues.

| Start here | Purpose |
| --- | --- |
| [Native driver](tools/mmltk.cpp) and [tools graph](tools/CMakeLists.txt) | Container orchestration and standalone tools |
| [Product graph](CMakeLists.txt) | Native application, browser, and packaged runtime |
| [CLI entrypoint](src/entrypoints/cli/cli.cpp) | Dataset commands and RF-DETR dispatch |
| [Desktop entrypoint](src/entrypoints/desktop/browser_runtime_entry.cpp) | Browser-host startup |
| [Application shell](src/controller/shell/application_shell.h) | System construction and lifetime |
| [Studio site](src/frontend/iced/site/App.studio.html) | Workspace routes, components, and theme imports |
| [Iced app](src/frontend/iced/src/app.rs) | Presentation state, input, and native operations |

The [technical wiki](docs/README.md) indexes the reference guides.
[CONTRACT.md](CONTRACT.md) owns architecture; [AGENTS.md](AGENTS.md) owns
engineering policy.

## License

Copyright 2026 Ryan Michael Lewkowicz. Repository code is licensed under
[Apache 2.0](LICENSE); see [NOTICE](NOTICE) for attribution. Vendored code,
models, and bundled assets retain their upstream licenses and notices.
