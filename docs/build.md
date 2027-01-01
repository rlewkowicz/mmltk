# Build and reuse artifacts

[Handbook](README.md) · [Quick start](../README.md#build) · [Commands](commands.md) · [Validation](validation.md)

## Host and container boundary

Use the [native wrapper](../tools/mmltk.cpp) from a Linux checkout. The host
supplies container access, the GPU driver and a Wayland session. Containers
supply compilers and dependencies. Runtime and Wayland checks use privileged
containers with host mounts. Use a trusted checkout.

```text
Bootstrap → native tools → Release graph → staged package → runtime
                               ├─ C++ and CUDA
                               ├─ bindings + Studio → Iced and Wasm
                               └─ graphics ABI → Firefox
```

### Fresh Ubuntu host

1. Use the account that owns the checkout and can write its root, `.git`,
   `.cache/` and `build/`. Install Git, CA certificates, curl, Docker and
   Buildx. The bootstrap uses Bash and standard Linux utilities.
2. Install a compatible NVIDIA driver and NVIDIA Container Toolkit.
   Configure Docker with `sudo nvidia-ctk runtime configure --runtime=docker`.
   Restart the daemon when safe to interrupt containers. Docker control
   grants administrative access.
3. Allow the build to pull base images and the [pinned donor](../docker/nvidia-payload.json).
   Bootstrap below and build the runtime. For the desktop, check the
   [Wayland environment](commands.md#desktop-options-and-environment).
   [Host DMA setup](gpu-dma.md#install-and-use) is separate.

If CUDA works but Vulkan reports `VK_ERROR_INCOMPATIBLE_DRIVER`, compare
`./mmltk --diagnose-gpu-environment development` with
`./mmltk --diagnose-gpu-environment runtime`. Check NVIDIA library resolution
and ICD manifests. These [diagnostics](gpu-execution.md#read-only-capability-inspection)
inspect existing images. Use [application acceptance](validation.md#packaged-wayland-acceptance)
to exercise Vulkan.

## Native tools and checkout bootstrap

If `./mmltk` is missing, run once from the checkout root.

```bash
./tools/bootstrap/bootstrap_mmltk.sh --launch "$PWD" --build-tools
```

[Bootstrap](../tools/bootstrap/bootstrap_mmltk.sh) builds the driver and
its libraries in the [tools image](../docker/Dockerfile.tools). Use
`./mmltk --build-tools` after tool edits. A full build refreshes stale
tools. [Tools tidy](validation.md#native-tool-analysis) checks them separately.

Publication switches `build/tools` to a complete generation under
`build/.tools-generations/` and atomically replaces the root executable.
Keep older generations while their processes run. When adding shared product
dependencies update [driver inputs](../tools/cmake/driver-shared-inputs.txt)
so build membership and freshness checks agree.

## Documentation site

From a bootstrapped checkout, render the guides and start a local server.

```bash
./mmltk --docs preview
./mmltk --docs serve
```

Open <http://127.0.0.1:8080/>. Press `/` to search and Escape to close
search. Stop the server with Ctrl+C before regenerating. Preview reuses the
last API records, which may be incomplete or out of date. To explore a small
reference without a native build, use `./mmltk --docs scripts` before serving.

Edit the [introduction](../website/index.md) or a guide under `docs/`.
Add new guides to the [navigation](../website/navigation.json) and the
[task index](README.md). Use relative Markdown links and ordinary heading
anchors. The [renderer](../tools/docs/site/) resolves local guides, copies
screenshots and fonts, and writes static HTML. Pagefind indexes this tree.
The favicon and organization avatar come from the [app mark](../website/assets/mark.svg).

The [API map](../website/api.json) pairs each capability with a guide, a
workflow and a set of topics. The longest matching source prefix selects
the topic. Members follow their declaring type. In a flow, `@key` links
to a capability and `#Type` links to a declaration. Qualify ambiguous names.
Keep signatures, member lists and examples in source. The renderer reads
example excerpts from their owning tests.

Keep raw captures in `build/validation/`. Save a full-resolution WebP under
`docs/screenshots/` for each published image. Start at quality 88 with sharp
YUV conversion and compare the smallest text and colored edges at 100% zoom.
Try lossless WebP for screens with mostly text and flat colors. The site
build creates smaller inline versions. Clicking through opens the original.

Run `./mmltk --docs build` for a fresh reference. The first run builds
MrDocs and its pinned LLVM dependencies. Separate CMake graphs under
`.cache/cmake/docs-*` supply compiler commands, module inputs and generated
Rust bindings. The [documentation container](../docker/Dockerfile.docs)
keeps these tools out of the application runtime.

### Publish the site

The [public site](https://mmltk.github.io/) has its own [submodule](../.gitmodules).
Initialize it with `git submodule update --init website/published`. Publish
from the application's `main` branch. Both checkouts must be clean and match
their respective remote `main` revisions. The submodule can have a detached
HEAD. The [publisher](../tools/docs/publish) verifies both origins, commit
identities and SSH signatures.

`./mmltk --docs publish` runs [`check` and `inspect`](validation.md#documentation-coverage)
before promoting `build/docs/site/`. If the site changed, it signs and
verifies both commits, pushes the Pages site, then pushes the updated
submodule pin to the application repository.

## Standalone tools module graph

[Tools CMake](../tools/CMakeLists.txt) builds the driver independently of
the product. Keep command selection in the driver and implementations
in the owning module. Register dependencies directly in CMake.

### Composition and fixture isolation

```text
mmltk ────────────┐
                  ├→ production dispatch → modules → support
mmltk-tests ──────┘
    └→ private fixture dispatch
```

[Command names](../tools/driver/tool_command.cpp) and
[production dispatch](../tools/driver/tool_dispatch.cpp) share a typed
vocabulary. Only the [fixture runner](../tools/tests/tool_dispatch.cpp)
needs test implementations. [Test registration](../tools/driver/native_test_program.h)
describes membership and storage needs. The [scheduler](../tools/driver/native_test_batch.cpp)
owns processes and [receipts](validation.md#native-test-execution).

### Standard-library provider and textual boundaries

The [standard module gate](../tools/cmake/StdModules.cmake) applies before
compiler discovery. [Toolchain settings](../tools/cmake/Toolchain.cmake)
select the matching standard module per target. Import `std` in tools
modules. Include C, vendor and ordinary product headers directly where
needed. For an import error compare `compile_commands.json`, the target's
`.ddi` files and `CXXModules.json`. Keep compiled module artifacts in
their owning graph.

### Isolated process and plugin owners

Keep package-specific dependencies with their consumers. The
[image helpers](#benchmark-diagnostic-builds) need product libraries, the
[upstream producer](#upstream-reference-image) needs donor Python and the
[validation seat](headless-wayland.md#validation-input-seat) needs Weston.
The host driver can start without initializing any of them.

## DMA package

`./mmltk --gpu-dma build` stages a private package under `build/gpu-dma`.
Review the [source lock](../platform/gpu-dma/sources.lock.json),
[unlock inputs](../platform/gpu-dma/gpu-unlock.lock.json) and
[package selection](gpu-dma.md#package-selection). Ordinary Release builds
leave kernel installation and boot selection alone. Follow the separate
[enrollment and recovery procedure](gpu-dma.md#enroll-activate-and-restore).

## Release builds

```bash
./mmltk --build
./mmltk --runtime-id
./mmltk --gui
```

The default CPU target requires x86-64-v3, including AVX2 and FMA. For
local tuning set `MMLTK_CPU_TARGET=native` consistently for builds and tests.
[CPU selection](../tools/toolchain/product_cpu.cpp) separates tuned compiler
and Firefox caches.

The wrapper builds native code, Firefox and the browser bundle in parallel
as their inputs become available. It checks the [package inventory](../tools/toolchain/runtime_package.cpp)
before switching the stage and assembling the runtime. The browser host
needs its sibling CLI for local training. Rebuild after changing native
contracts, bundled assets or packaged [learning profiles](../training-profiles/).

### Studio site compiler

`./mmltk --build-gui` checks Iced and publishes
`.cache/cmake/gui/frontend/iced/dist`. Use `./mmltk --build` to update
the installed bundle. [Local previews](studio.md#preview-local-values)
use the installed compiler and its matching prepared graph.

```sh
./mmltk --exec --no-gpu /opt/mmltk/bin/mmltk-studio-compiler --reference
```

The [frontend rules](../src/frontend/iced/CMakeLists.txt) track templates,
styles, layouts and assets from [App.studio.html](../src/frontend/iced/site/App.studio.html)
and standalone mounts. Unreachable files can fail compilation. Check
`studio.inputs.json` for import paths and `studio.map.json` for source
positions under the graph's `generated/frontend/iced/`. Fix the
[authored input](studio.md#diagnose-an-edit) and regenerate the entire set.

## Toolchain and image inputs

| Boundary | Source of truth |
| --- | --- |
| CMake and Ninja | [Project](../CMakeLists.txt), [presets](../CMakePresets.json) and [product toolchain](../cmake/MmltkToolchain.cmake) |
| Native code | GCC 16.2 and C++26 reflection. NVCC 13.5 uses CUDA C++23 with the same host compiler. |
| Development and runtime | Independent Ubuntu 24.04 bases using the [NVIDIA payload](../docker/nvidia-payload.json) for paths, libraries, dependencies and notices |
| Desktop | [Iced workspace](../src/frontend/iced/Cargo.toml), Wasm and [Firefox runtime manifest](../src/entrypoints/desktop/firefox_runtime_files.txt) |

To locate a missing public NVIDIA header, compare the pinned donor with
the existing development image. Pass filenames without directory prefixes.
The donor command builds a diagnostic stage. The development command
inspects the local image and fails if it is absent.

```bash
./mmltk --diagnose-nvidia-payload donor cudalibxt.h cufftXt.h
./mmltk --diagnose-nvidia-payload development cudalibxt.h cufftXt.h
```

### Numerical compilation policy

Compare actual compile commands for optimization and per-source exclusions.
Check runtime compilation separately. Fused multiply-add alone tells you
nothing about flush-to-zero or division policy. See [selective compilation](rfdetr-training.md#native-selective-compilation).

### Upstream reference image

`./mmltk --diagnose-rfdetr-upstream --build-only` checks the [validation image](../docker/Dockerfile.rfdetr-oracle)
without acquiring weights. It embeds donor Python in a separate producer.
Keep [source pins](../tools/oracle/rfdetr_sources.json), [shared inputs](../tools/cmake/oracle-shared-inputs.txt)
and image copies aligned. [Numerical validation](validation.md#independent-upstream-diagnostic)
owns explicit reference preparation and reuse.

### Native Parquet dependency

[Dependencies](../docker/Dockerfile.dependencies) verify and build static
Arrow and Parquet for [COCONut import](benchmark-datasets.md#native-import-and-provenance).
On upgrades check the [Data target](../src/backend/data/CMakeLists.txt),
the exact version under `/opt/arrow` and packaged dependency notices.

### Native caption and video assets

[Raster](../src/backend/imaging/raster/CMakeLists.txt) embeds the caption
font during configuration. [Video](../src/backend/media/video/CMakeLists.txt)
uses FFmpeg. Check development headers and runtime codecs together for
[video output](rfdetr-workflows.md#prediction-samples-and-full-video).

### Live screen capture dependencies

[Capture](../src/backend/media/capture/CMakeLists.txt) uses the session bus
and PipeWire. [Live](../src/backend/media/live/CMakeLists.txt) imports
compatible DMA-BUFs on the GPU. Verify the DRM render node and GBM backend
with the [private producer](validation.md#live-screen-capture) before testing
[desktop consent](headless-wayland.md#live-monitor-consent).

## Target declarations and precompiled headers

1. Register sources, visibility and header sets with the owning
   [component](../cmake/MmltkComponent.cmake). Include neighboring headers
   locally and use paths rooted at `src/` across components.
2. [Propagate declaration requirements](../cmake/MmltkSourceRegistration.cmake)
   through compile-only dependencies. Link execution dependencies only
   where used. This keeps the [binding generator](../src/controller/browser/CMakeLists.txt)
   independent of running systems.
3. Enable header isolation. Each registered header compiles alone under the
   owner's settings without a precompiled header or module scan. Register
   retained modules and importers separately so Ninja orders providers.
4. Add a target-local PCH after source registration for groups of at least
   two ordinary C++ sources. Declaration headers, CUDA, C, module providers
   and importers keep direct includes.

For mismatches inspect `CMakeFiles/<target>.dir/mmltk-pch-policy.txt`
and the compiler's forced include in every context. Run the
[include audit](validation.md#pch-include-audit) before applying changes.

## Cache and output locations

Keep caches for incremental work. `MMLTK_CACHE_ROOT` must stay inside
`.cache/` and `MMLTK_RELEASE_STAGE_ROOT` below `build/`. Relative settings
start at the checkout. The wrapper serializes mutations of shared state.

| Default path | Contents |
| --- | --- |
| `.cache/cmake/` | Separate tools, release, dev, GUI, analysis and generation graphs |
| `.cache/ccache/`, `.cache/cargo/`, `.cache/firefox/` | Reusable compiler results, Cargo artifacts, Firefox objects, Clang and sysroot |
| `.cache/buildkit/`, `.cache/image-fingerprints/` | Image layers and verified identities |
| `.cache/benchmark-dataset/v1/` | [Persistent source inputs](benchmark-datasets.md#persistent-cache-and-publication) |
| `build/release/` | Staged application and `share/mmltk/browser-app` |
| `build/validation/`, `build/logs/`, `build/diagnostics/` | Acceptance evidence, [transcripts](logging.md#wrapper-build-test-and-tidy-transcripts) and diagnostics |
| `output/` | [Workflow results](rfdetr-workflows.md#run-output-directories) |

### Model asset cache

The [artifact store](../src/controller/services/artifact_store.cpp) shares
`.cache/mmltk/weights/` across GUI and CLI independently of build-cache
overrides. It verifies cached weights and [original encoder files](../src/backend/models/rfdetr/contract/encoder_pretraining.h)
before reuse. A cancelled download cannot publish a partial asset.

Export and Live share prepared bundles under `.cache/mmltk/engines/`.
Keep graph, external tensors, class companion and integrity information
together. Changes to inputs, calibration or device compatibility can force
a rebuild. Active readers retain their installed generation. Keep
[generated comparison evidence](validation.md#encoder-pretraining-evidence)
separate from reusable model assets.

### Benchmark diagnostic builds

[Image inspection](commands.md#benchmark-image-geometry) uses published
tools for headers and indexes. Compiled samples and Parquet or panoptic
masks trigger separate [native helpers](../src/entrypoints/tools/CMakeLists.txt)
in `.cache/cmake/benchmark-image-release`. Preparation writes to stderr
and the read-only inspection writes JSONL to stdout.

## Generated bindings and dependency maintenance

| Operation | Choice |
| --- | --- |
| `./mmltk --generate-application-bindings` | Dedicated `.cache/cmake/application-bindings-release` without Firefox |
| `./mmltk --generate-protocol` | Shared `.cache/cmake/release` graph |
| `./mmltk --update-gui-lock` | Refresh the browser-test Cargo lock |
| `./mmltk --update-firefox-lock` | Refresh offline metadata against Firefox's vendored sources |

Both generators publish under `generated/frontend/iced/` in their own graph.
For [wire compatibility](application-wire.md#connection-compatibility-and-failure-behavior)
compare bindings, protocol marker, both direction fixtures and the graphics
ABI. A marker alone cannot reveal a changed schema. Fix declarations or
generation rules and regenerate. Keep generated Rust in the build tree.

Firefox reuse depends on source, toolchain, manifest and generated ABI.
Keep the matching `.cache/firefox/obj-minimal-opt/dist/bin/libxul.so.debug`
for [symbol lookup](validation.md#native-symbol-and-link-diagnostics).
Exercise Firefox through first-party checks and packaged acceptance.

## Isolated build timing

```bash
./mmltk --tool build-time-trace -- --cache-key comparison --label cold
./mmltk --tool build-time-trace -- --cache-key comparison --warm-rebuild --label warm
./mmltk --tool build-time-trace -- --cache-key comparison --no-op --label noop
```

Choose a new key for a cold build. Warm mode removes only that key's
CMake graph, Firefox objects and stage. No-op mode keeps the outputs too.
Both require a successful run under the same key. Compare
`build/time-trace/<key>/runs`. The [profiler](../tools/profiling/build_time_trace.cpp)
keeps reusable state in `.cache/build-time-trace/<key>`.
