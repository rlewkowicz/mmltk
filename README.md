# Multi Model Loader Toolkit

A real time interface for training, prediction, annotation, augmentation, and composition of popular open source models.

## Gallery

All four views ran at once on a single RTX 3090 Ti. RF-DETR Nano kept training on COCO in the background during dataset browsing, neural upscaling and live screen segmentation. Click any screenshot for the full-size view.

<table>
  <tr>
    <td width="50%" valign="top">
      <a href="docs/screenshots/train.webp"><img src="docs/screenshots/train.webp" width="100%" alt="RF-DETR Nano training on COCO with live loss and learning rate plots"></a><br>
      <strong>Train</strong><br>
      RF-DETR Nano reached <strong>115.2 images/s</strong> at 384 × 384 with a batch size of 32. The dashboard tracks loss, learning rates and class errors as training progresses.
    </td>
    <td width="50%" valign="top">
      <a href="docs/screenshots/live.webp"><img src="docs/screenshots/live.webp" width="100%" alt="A Firefox window showing a group photo in front of the Live preview with people and bags highlighted"></a><br>
      <strong>Live</strong><br>
      Live captures the desktop, including the Firefox window in the foreground. The enlarged preview behind it shows RF-DETR Seg Nano highlighting people and bags in the browser photo.
    </td>
  </tr>
  <tr>
    <td width="50%" valign="top">
      <a href="docs/screenshots/explore.webp"><img src="docs/screenshots/explore.webp" width="100%" alt="Explore gallery showing COCO validation images with colored labels, boxes, and masks"></a><br>
      <strong>Explore</strong><br>
      Browse all 5,000 COCO validation images, filter by class, and toggle labels, boxes, and COCONut masks to see exactly what’s in the compiled dataset.
    </td>
    <td width="50%" valign="top">
      <a href="docs/screenshots/explore-viewer.webp"><img src="docs/screenshots/explore-viewer.webp" width="100%" alt="Explore viewer with neural upscaling selected and individual masks over a crowded scene"></a><br>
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

The independent C++ systems architecture and its failure, shutdown, and GPU resource rules are documented in [CONTRACT.md](docs/CONTRACT.md).

## Third Party and AI Development Workflows

Third party contains aggressively modified upstreams. This project would not exist without AI, but at the same time you can't just say "One high quality C++ plz 🙏". There's a number of workflows this repo leans on to ensure proper class structure, reduced LOC, broadly DRY code, and best practices C++. All code goes through both cross file and within file deduplication, as well as the configured static analysis suites.

## Build

You'll need Linux, an [x86-64-v3 CPU](docs/build.md#release-builds), Docker
with Buildx, NVIDIA GPU access in containers and Wayland for the GUI.
On a [fresh Ubuntu host](docs/build.md#fresh-ubuntu-host), set up the
container runtime first. From the repository root, build and launch the GUI.

```bash
./tools/bootstrap/bootstrap_mmltk.sh --launch "$PWD" --build-tools
./mmltk --build
./mmltk --gui
```

The first command bootstraps the wrapper. After that, `./mmltk --build`
refreshes the tools and packages the CLI, browser host, Firefox and Iced
WebAssembly interface. Use `./mmltk --build-tools` for tools alone.
Keep the [build caches](docs/build.md#cache-and-output-locations) for the next build.

For a tour with screenshots, open the [handbook](https://mmltk.github.io/).
Browse the [API reference](https://mmltk.github.io/api/) by source file
or [build both locally](docs/build.md#documentation-site).

Open **System Info** beside **Settings** to check the GPU, storage and
active capture routes. [DMA setup](docs/gpu-dma.md) is separate. If you're
[replacing an enrolled package](docs/gpu-dma.md#replacing-an-enrollment),
enrollment restores the stock boot default until you activate DMA again.
The [workspace atlas](docs/layout.md) maps the seven tabs and their controls.

Open **Settings → Workspace layout** to switch between **Dock** (tabs and
a pinned action), **Sheet** (side navigation) and **Stage** (a **Setup**
drawer and more room for the work). The layout and **Dark mode** save
independently.

To try your own layout, [edit the Studio HTML and SCSS](docs/studio.md#add-a-workspace-layout)
and relaunch the installed GUI.

```bash
MMLTK_STUDIO_SITE="$PWD/src/frontend/iced/site" ./mmltk --gui
```

Relaunch after each edit. Omit the variable to use the packaged site.
Run `./mmltk --build` to package your edits or change typed controls.
Each GUI launch [replaces the current session](docs/commands.md#gui-session-replacement)
in this checkout. Close it before running CLI commands such as `./mmltk --help`.

## Live capture

Open **Live** and choose the GPU for capture and inference. For your screen,
click **Start Live** and choose a monitor in the desktop prompt. Use the full
source if it fits, or add a crop below the preview and drag or resize it.
Click **Apply and save**. **Auto (DMA first)** tries direct desktop capture.
If Live switches to a GPU copy or CPU upload, **Status** shows why.

For a camera, choose **Video** and select the camera by name and device path.
Click **Start Live**. [Auto](docs/gpu-dma.md#camera-and-desktop-admission)
checks the current hardware and can select V4L2 before streaming when direct
USB capture is unavailable. To use V4L2 explicitly, choose **V4l2** under
**System Info → Live capture → Camera**.
Stop Live to change devices. For a USB camera, `./mmltk --diagnose-usb --video`
shows the link and current mode without starting a stream.

For an iPhone on the same network, choose **Phone** in Live. Click **First
time? Get certificate** to [download and trust the certificate](docs/phone-camera.md)
once on the iPhone. Scan the camera QR and tap **Start camera** in Safari.
The first frame starts processing. Choose crops in Live to send a smaller
image over Wi-Fi. After reopening the desktop app with **Phone** selected,
click **Start Live** to let the same Safari tab reconnect. **Stop Live**
closes the endpoint.

Fresh settings start with the model off and RF-DETR Seg Nano with TensorRT
selected. To run detection, choose a model and engine and turn on
**Enable model**. You can keep watching the raw capture while the model gets
ready. If inference runs more slowly than capture, the detections stay paired
with the image the model saw. For smoother motion, turn on **Smooth boxes
and masks** and [Frame pace to annotations](docs/gui-interaction.md#frame-pacing)
in **Tracking**. The preview adds a short delay while detections are visible.

You can keep up to four models ready on one GPU. Assign a model to each
crop and pick the classes to use. To try a nested layout, stop Live and
load [Xbox 1080p — Four crops](docs/live-samples.md#xbox-1080p-four-crops).
It uses three models on four crops of the same frame.

To [collect training data](docs/live-samples.md#choose-what-to-save), open
**Samples → Training sample**. For **Full image**, match a compiled dataset,
keep the capture size or enter a custom size. A numbered crop keeps its
original pixels and uses the learning profile matching its dimensions.
Choose **Hold frame**, then **Keep** to save it or **Refine** to correct
the labels in Annotate. For recurring false positives, mark a background
rectangle and start collection. Live saves the whole crop with the other
qualifying objects. Compile the result as a Directory dataset.

For ordinary editing, **Hold and annotate** opens the next analysis with
its visible detections and authored masks. **Stop Live** clears the preview.
Use **Show last frame** to review, annotate or upscale the last processed image.

## Training, validation, and prediction

Click the model name to browse RF-DETR detection, segmentation and keypoint
models, or use the file picker for custom weights. Train, Validate, Predict
and Export each have their own GPU and output choices. **Auto output**
reserves a directory when a new run starts. **Status** identifies the source
of a warning or error and offers **Copy details** and **Dismiss**.
[Workspace controls](docs/gui-interaction.md#workflow-layout-and-navigation)

Train needs training and validation splits. A final test split is optional.
If you reuse the same classes, crop size and model, [add a learning profile](docs/rfdetr-workflows.md#learning-profiles)
in `training-profiles/<key>.json` and relaunch. Select it in **Train → Dataset**.
Train restores the latest compatible checkpoint, settings and charts from
that profile's numbered runs. With no match, you get the profile's preset
and default dataset paths. Check **Resume** and **Epochs**, then click
**Start Training** when you're ready.

You can also choose **Browse output** to open a saved run and its charts.
**Resume** continues a complete session. **Load weights → Transfer**
starts fresh from detector weights. **Scratch** pairs a pretrained base
encoder with new detector weights for any preset.
[Checkpoints and continuation](docs/rfdetr-workflows.md#checkpoints-and-continuation)

Training supports shared gradients, independent models,
periodic averaging, per-model recipes, and final model selection. GUI presets
enable EMA. Independent/periodic modes and model soups are experimental.

Use **Plots** to pick from nine [training charts](docs/gui-interaction.md#training-dashboard).
Scroll tall charts, click a title to expand one, toggle curves in **Legend**
and switch **Chart pages**. **Latest readings** lists the epoch, step and
value for each series. The live card counts images in the active training,
validation or final-test pass even when you're looking at a saved run.

- **Validate** computes metrics from final predictions and shows retained samples.
- **Predict** accepts compiled data, an image or local video, one image at
  a time on the desktop. [Video](docs/rfdetr-workflows.md#prediction-samples-and-full-video)
  supports pause, resume, stop, sample saving and full annotated H.264/MKV
  output. Interrupted runs keep partial media.
- **Export** writes ONNX, TensorRT or both. Choose FP32, FP16 (default)
  or [mixed INT8/FP16 with calibration](docs/rfdetr-workflows.md#deployment-precision).
  Load the selected weights after desktop training or Resume.
  [CLI training](docs/commands.md#rf-detr-deployment-commands) can export
  automatically. Validate, Predict and Live can use saved artifacts directly.

Local failures report their cause and exit status. Restarting is explicit.
See the [workflow guide](docs/rfdetr-workflows.md),
[training reference](docs/rfdetr-training.md), and
[merging and Resume reference](docs/model-merging.md) for controls, recipes,
class/joint meaning, artifact admission, and continuation.

## Prepare and explore data

For your own images, start with the [Directory dataset format](docs/datasets.md).
Compilation defaults to Stretch and also offers Letterbox and a choice of
[RGB resampling methods](docs/datasets.md#rgb-resampling-methods).
[Benchmark recipes](docs/benchmark-datasets.md) share a source cache.
COCONut's optional dropped-mask recovery starts off. Check the
[compilation report](docs/compile-execution.md) for omissions in each split.
Perceptual GPU augmentation is a separate training option.

The loader reads [format 12, Tensor13 and format 14](docs/datasets.md#compiled-binary-format).
Keep the originals when migrating. Format 14 [projected splits](docs/datasets.md#projected-training-splits)
share one Tensor13 image source across learning profiles. Native checkpoints
use format 5 and support reading compatible format-4 weights.

In Explore, choose the grid column count or use Stage's filmstrip.
Thumbnails keep source proportions. In Detail, **Show original dimensions**
restores the source aspect at compiled resolution. To create a Directory
dataset, pick classes in **Selection**, set the destination and choose
[Export visible classes](docs/gui-interaction.md#export-visible-classes).
This saves clean matching images and selected annotations across the gallery.

## Quick reference

```bash
./mmltk --help
./mmltk --test list
./mmltk --logs --family latest-wayland-test --triage
```

The [command reference](docs/commands.md) covers wrapper, CLI and desktop
operations. [Logging](docs/logging.md) covers diagnostics and transcripts.

- Before `./mmltk --test all` on CUDA, prepare the [ShiftLUT reference images](docs/validation.md#shiftlut-reference-images)
  and check [camera selection](docs/validation.md#live-camera-capture).
  Use the [owning suite and case](docs/validation.md#native-test-execution) for
  retries. A new `--test all` replaces earlier test runs in this checkout.
  Packaged Wayland acceptance runs separately. Its [screen fixture](docs/validation.md#live-screen-capture)
  uses a private monitor without a desktop prompt.
- [Upstream references and historical sessions](docs/validation.md#independent-upstream-diagnostic)
  need explicit preparation or retained evidence. [Encoder checks](docs/validation.md#encoder-pretraining-evidence),
  [timing benchmarks](docs/validation.md#timing-benchmarks) and
  [dataset profiles](docs/validation.md#data-compilation-and-resampling-profiles)
  including full COCONut are opt-in.
- [Numerical checks](docs/validation.md#numerical-gates-and-trajectory-observations)
  alone can't establish equal AP, convergence or throughput.
  See [capture performance](docs/validation.md#packaged-performance-comparisons)
  for paired runs and estimated display times.

## Codebase

Independent C++ systems own application work. Rust/Iced owns presentation
and interaction. Native rendering publishes completed images with geometry
and labels over a GPU connection. Firefox owns reusable Vulkan display
storage and Wayland presentation cadence. The interface can redraw the last
completed image while native work continues.

| Start here | Purpose |
| --- | --- |
| [Native driver](tools/mmltk.cpp) and [tools graph](tools/CMakeLists.txt) | Container orchestration and standalone tools |
| [Product graph](CMakeLists.txt) | Native application, browser, and packaged runtime |
| [CLI entrypoint](src/entrypoints/cli/cli.cpp) | Dataset commands and RF-DETR dispatch |
| [Desktop entrypoint](src/entrypoints/desktop/browser_runtime_entry.cpp) | Browser-host startup |
| [Application shell](src/controller/shell/application_shell.h) | System construction and lifetime |
| [Native declarations](docs/reflection.md) | Settings, commands and generated Rust bindings |
| [Studio site](src/frontend/iced/site/App.studio.html) | Workspace routes, components, and theme imports |
| [Iced app](src/frontend/iced/src/app.rs) | Presentation state, input, and native operations |

Use the [guide index](docs/README.md) to find the part you want to change.
The [architecture contract](docs/CONTRACT.md) explains why each system owns
its part of the work. See the [design guide](docs/design.md) for the desktop
and [AGENTS.md](AGENTS.md) for engineering policy.

## License

Copyright 2026 Ryan Michael Lewkowicz. Repository code is licensed under
[Apache 2.0](LICENSE). See [NOTICE](NOTICE) for attribution. Vendored code,
models, and bundled assets retain their upstream licenses and notices.
