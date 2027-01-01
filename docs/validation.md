# Validation and focused tests

[Handbook](README.md) · [Quick start](../README.md#build) · [Logging](logging.md) · [Headless Wayland](headless-wayland.md)

For a focused change, [choose a suite](#native-and-browser-suites) and
[filter by executable or case](#selection-environment-deadlines-and-debugging).
**Even filtered `--test all` [replaces active tests](#replacing-an-active-test-run)
in this checkout.**

For [Final Validation](../AGENTS.md#final-validation-workflow), check
[ShiftLUT images](#shiftlut-reference-images), [devices and storage](#device-and-storage-selection)
and [camera inputs](#live-camera-capture) before the two post-build runs.

```bash
./mmltk --test all
./mmltk --test workspace-wayland --headless-compositor
```

Keep passing cases. After fixing product code, run `./mmltk --build` and
[resume failed, affected and unexecuted checks](#native-test-execution).

| Optional evidence | Selection |
| --- | --- |
| [Timing](#timing-benchmarks) | Explicit case or tag |
| [Detector tensors and baseline session](#independent-upstream-diagnostic) | `--with-upstream`. Tensors alone can exceed 1 TiB. |
| [Encoder only](#encoder-pretraining-evidence) | `--with-upstream=encoder-pretraining` |
| [Deployment only](#deployment-conformance) | `--with-upstream=quantization` |

Choose one preparation mode with `all` or `rfdetr`. Only the detector
mode prepares a missing baseline session. Ordinary runs skip external
cases lacking evidence. To reuse existing inputs without preparing missing ones,
pass `--env NAME=PATH` for `MMLTK_RFDETR_UPSTREAM_ORACLE_DIR`,
`MMLTK_RFDETR_BASELINE_SESSION`, `MMLTK_RFDETR_QUANTIZATION_DIR` or
`MMLTK_RFDETR_ENCODER_PRETRAINING_DIR`. The last also enables an optional
Wayland lifecycle. New-model numerical acceptance requires passing comparisons.

## Documentation coverage

To review a [local render](build.md#documentation-site), run
`./mmltk --docs inspect`. Look under `build/validation/docs/` for desktop
and mobile captures. The full preview exercises the dataset workflow,
type and overload navigation, source links and qualified-name search.
Check the workflow against the application and inspect a long signature
and a private member.

Write the contract once at the owning declaration. For a reflected field
that supplies a generated Rust binding, describe its units, limits and
meaning on the native member. The generated binding needs no second copy.
Keep workflow steps and cross-system handoffs in the handbook.

Use `///` immediately above a C++ declaration. State what the caller needs
to know, including borrowed lifetimes, cancellation and failure behavior.
Use `@param name` for argument details and `@return` for results. See the
[worker pool](../src/common/concurrency/worker_pool.h) for examples. Rust
uses doc comments on ordinary declarations. Inside a Rust macro invocation,
put `////` directly above each variant or payload field on its own line.
This gives the reference a description without adding an attribute to the
macro input. Python accepts docstrings or leading `##` comments. Use
`##` above declarations in CMake and shell scripts.

The [DMA package](build.md#dma-package) pins its source files by content.
Keep its API descriptions in the tracked [website/dma.json](../website/dma.json)
so documentation edits preserve the package. The collector matches each entry
by file, line and declaration name and rejects stale entries.

For a source audit, run `./mmltk --docs adapter` and then
`./mmltk --docs inventory`. The inventory counts source locations. A
forward declaration and a definition contribute two locations to one
reference entry. Reopening a named namespace also shares its contract
across files. A clean inventory alone says nothing about missing prose.

Two kinds of articles can rely on documentation at the source.

| Article | Where to check its contract |
| --- | --- |
| Rust re-export resolved by rustdoc | Follow **Original declaration** to the definition. |
| C++ `MMLTK_REFLECT_FIELDS` or `MMLTK_REFLECT_ENUM` invocation | Follow **Registered type and macro**. The [native projection](../tools/docs/native/project.py) must identify a unique record or enum and a unique macro definition. Document both owners. |

Use `./mmltk --docs check` for a fresh extraction, render and coverage check.
Read the evidence in `build/docs/` in this order.

| Evidence | What to check |
| --- | --- |
| `inventory.jsonl` | Source names, locations and original declarations |
| `native/unresolved.json` and `collect.json` | Compiler observations and source sites that could not be matched |
| `symbols.jsonl` | Merged declarations, visibility and authored contracts |
| `audit.json` | Reachable pages, missing assets, broken anchors and site size |
| `coverage.json` | Missing or duplicate declarations, absent prose and rendering errors |

In `coverage.json`, compare `matched` to `declarations` for source locations,
and `rendered` to `records` for articles. Use `contracts.files` to find where
to write missing prose. `documented` and `missing` count owning articles.
`linked` and `unresolved` count both re-exports and reflection registrations
that rely on verified links for their prose. An unresolved article has at
least one owner missing a usable contract. Follow the links and fix the owner.

After a source edit, regenerate before judging coverage. On a current build,
`./mmltk --docs coverage` repeats the comparison. Review contracts against
callers and implementations for lifetime, failure and concurrency details.
Documentation coverage measures reference completeness separately from runtime
test coverage.

## Formatting and static analysis

Run `./mmltk --tidy` for all first-party native graphs and Rust formatting
(Iced, Studio and Phone). Supported translation units go through clang-tidy.
GCC builds the objects for reflection and module checks. Review the entire
[transcript](logging.md#wrapper-build-test-and-tidy-transcripts) and group
failures by cause before retrying.

| Task | Add to `./mmltk --tidy` |
| --- | --- |
| Retry changed units and blocked importers together | `--file PATH...` skips package-wide Rust formatting |
| Resume an interrupted run | `--start-at PATH` retains Rust formatting |
| Format native files | `--format-only` and optionally `--file PATH...` |
| Format Rust | `--rust-only` |

[Native formatting](../.clang-format) uses two spaces per level, four for
continuations and 100 columns. Align access labels with the class. Leave
[pinned sources](../.clang-format-ignore) untouched. Keep analysis settings
in [clang-tidy](../.clang-tidy).

### Native tool analysis

Use `./mmltk --tidy-tools` for the [standalone graph](build.md#standalone-tools-module-graph).
For a focused retry, use `./mmltk --tidy-tools --file tools/mmltk.cpp`.
Include changed modules and their direct importers in the same invocation.

## PCH include audit

Use `./mmltk --audit-includes report` on the Release graph. Review
`output/include-audit.{json,md}`, then run `./mmltk --audit-includes preview`
to see proposed edits. Use `fix` only after checking the matching compiler
contexts. A header can rely on a precompiled include in one target and
require a direct include in another. See the [auditor](../tools/cleanup/audit_includes.cpp)
and [target declarations](build.md#target-declarations-and-precompiled-headers).

## Deduplication reports

Run `./mmltk --cleanup-report all`. To narrow a retry, replace `all` with
`cpp`, `frontend` or `tools`. Check each output's freshness after a failure.
The wrapper stops at the first failed profile.

1. Read `hits` and `structural_hits` in `cleanup/<profile>-code-deduplication.json`.
   Start with behavior repeated across files. Include both `cpp` and
   `frontend` for Rust work and check the Studio findings in the latter.
2. Compare the full matching regions and their callers. Move a shared rule
   to its owner. Derive projections from [canonical declarations](reflection.md).
3. Inspect `cleanup/rejected.json` for filtering and suppression evidence.
   Apply [narrow suppressions](../AGENTS.md#deduplication-rules) only for
   verified false positives. Rerun the affected profiles.

## Raw CPD and declaration formatting

Use `./mmltk --raw-cpd` for exact token matches from 12 tokens, including
those hidden by normal report filters. Add `--tools` for standalone tools.
Read the original text and coordinates in `cleanup/declarations-raw.json`
or `cleanup/tools-raw.json`. Use `--output PATH.json` to retain another run.

### Native source audit

Compare two passes over unchanged `src/`. The first matches exact spelling.
The second normalizes identifiers for CPD. Both default to 49 CPD tokens
and four Duplo lines.

```bash
./mmltk --raw-cpd --src --output build/validation/raw.json
./mmltk --raw-cpd --src --ignore-identifiers --output build/validation/renamed.json
```

### Review candidates and the large-file queue

Run `./mmltk --raw-cpd --review`. Start with `cleanup/declarations-review.md`.
Open the sibling JSON for complete spans. Review files over 500 lines and
each candidate family. Size alone says little about whether two operations
belong together. The [review](../tools/cleanup/review_patterns.cpp) leaves
the extraction decision to the maintainer.

### Annotation formatter

Run `./mmltk --format-declarations check`. Exit 1 means safe edits are pending,
2 means an error. Check `cleanup/declarations-format.json` for manual findings
even on success. Replace `check` with `preview`, then `fix` to apply safe
[annotation](reflection.md#short-annotation-syntax) and include edits. Repeat
`--file PATH` for a focused pass. Macro checks still span the inventory.

## Native and browser suites

Start with `./mmltk --test list`. Native suites build their selected targets
in the cached graph before execution. Use the [suite inventory](../tools/driver/native_test_program.h)
to find an executable's owner.

| Change | Start with `./mmltk --test` |
| --- | --- |
| Data, system, CLI, model catalog | `core` |
| Controller, GPU, presentation or Live | `application-systems` |
| Shared contracts and serialization | `application-contracts` |
| Browser transport or process lifetime | `transport` or `browser-runtime` |
| Training, inference or export | `rfdetr` |
| Iced, Studio, Phone and browser adapters | `browser-app` |
| Rendered workflows | [`workspace-wayland`](#packaged-wayland-acceptance) |

An unfiltered `all` runs ordinary native tests, [physical cases](#live-camera-capture),
`browser-app` and the [three tool suites](#native-tool-fixtures). It builds
the packaged Wayland target for a separate run. Request [timing](#timing-benchmarks),
profiles and [CUDA/Vulkan](#standalone-cudavulkan-diagnostic) explicitly.

### ShiftLUT reference images

Before unfiltered CUDA tests, build [Release](build.md#release-builds) and
run `./mmltk --export-shiftlut --source ../ShiftLUT --verify-only` against an
independent [ShiftLUT checkout](commands.md#shiftlut-model-tooling). Keep both
source and expected RGBA images in `build/validation/atlas-viewer-residency/shiftlut/`.
Regenerate when the model or tables change. Missing references fail the
[resident comparison](../src/backend/imaging/upscale/tests/shiftlut_lookup.test.cpp).

### Native test execution

Use [process snapshots](commands.md#process-snapshots) for a quiet run and
[Catch records](logging.md#catch-selection-and-terminal-evidence) for its verdict.
`[ RUN ]` starts a case. Section times show progress. Check the case terminal
status, skip reason and process exit even if a later executable starts.

By default the wrapper runs one native executable or
[private Wayland session](headless-wayland.md#parallel-sessions) at a time.
Rust uses up to four test threads. Set `MMLTK_TEST_JOBS` to a positive
integer to override these defaults. The wrapper caps the count at the
number of online CPUs.

The [batch scheduler](../tools/driver/native_test_batch.cpp) writes a receipt
for a native batch even with one worker. With multiple workers and executables,
it splits RF-DETR core into two shards unless you pass runner arguments or
forward `BAZEL_TEST`. To opt in, use `MMLTK_TEST_JOBS=2 ./mmltk --test rfdetr`.

```text
build/validation/native-<pid>-<start>.tsv
  during run    job, exit, start and end in completion order
  after run     one row per executable in selection order
  .logs/        completed.tsv and individual job logs
```

Look for missing jobs and failed shards in `completed.tsv` after interruption.
The final receipt combines shards and the wrapper returns the first failure
in selection order. Standalone and supplemental cases report separately.
Retry partial jobs by case name. For a wholly unstarted shard on the same
build, retain its order and index.

```bash
./mmltk --test rfdetr --executable mmltk_backend_models_rfdetr_core_tests -- \
  --order decl --shard-count 2 --shard-index 1
```

#### Device and storage selection

Use container-visible decimal GPU ordinals. Set `--env MMLTK_CUDA_TEST_DEVICE=0`
for shared CUDA fixtures or `--env MMLTK_GDR_TEST_DEVICE=0` for GDR. Paired
training defaults to 0 and 1 and skips if a second GPU is absent. An explicit
`--env MMLTK_TRAINING_TEST_DEVICE_IDS=0,1` requires two distinct usable GPUs.
Record hardware skips as coverage gaps.

For file DMA configure [one to four volumes](gpu-dma.md#storage-and-tensor-layout)
in `/etc/mmltk-dma/storage-layout.json`. The directory and regular file must
be root-owned with no group or other writes. The [wrapper](../tools/runtime/prepare_dma_dataset.cpp)
projects the file read-only into eligible containers. Fixtures may skip
without a profile. A supplied profile must pass device, filesystem and space
checks. For distributed training confirm both GPUs admit a common file route.

**Raw tests can write a dedicated partition.** Complete [storage enrollment](gpu-dma.md#storage-and-tensor-layout)
and the protected serial and PARTUUID inventory first. Only then supply
`MMLTK_DMA_RAW_TARGETS` as colon-separated `/dev/mmltk-nvme-<PARTUUID>`
endpoints. Check [admission](../platform/gpu-dma/host/admit-raw-target) and
actual case outcomes. A file profile grants no raw access.

#### DMA package checks

Run `./mmltk --test core --executable mmltk_entrypoints_tools_tests -- '[dma_package]'`
for [package inventory, simulated installation and recovery](../src/entrypoints/tools/tests/gpu_dma_package.test.cpp).
Use the [host procedure](gpu-dma.md#package-selection) for real installation.

#### Local benchmark inputs

Check `build/validation/gpu-dma-execution/` before running a paired workload.
The [training quality case](../src/backend/models/rfdetr/training/tests/optimization/training_quality.test.cpp)
uses `training-benchmark-recipe.json`, `dataset/categories.json`, cached Atto
weights and file DMA. [Seg Nano comparisons](../src/acceptance/tests/wayland/session.cpp)
need `live-benchmark-input.json` and its matching weights. Preserve the
original inputs and their hashes.

### Timing benchmarks

Select hidden benchmarks explicitly. Check [storage](#device-and-storage-selection)
and [camera access](#live-camera-capture) first.

```bash
./mmltk --test core --executable mmltk_backend_data_tests -- '[dma_throughput]'
./mmltk --test rfdetr --executable mmltk_backend_models_rfdetr_training_tests -- '[dma_p2p]'
./mmltk --test application-systems --executable mmltk_backend_media_live_tests \
  --env MMLTK_LIVE_CAMERA_PATH=/dev/video0 --capture-usb=UsbVramDma --qualify-capture -- '[usb_acquisition]'
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_performance -c 'dma-buf 120/1'
```

The first two measure completed reads and peer publication. USB acquisition
excludes inference and presentation. Use [packaged comparisons](#packaged-performance-comparisons)
for the full path.

### Native tool fixtures

Rebuild with `./mmltk --build-tools` after a tool edit. Use runner arguments
after `--`. Omit native executable and environment selectors.

| Command | Narrow the selection |
| --- | --- |
| `./mmltk --test cleanup-tool` | `-- --test-name-pattern PATTERN` applies to four commands. Check counts since an empty selection can succeed. |
| `./mmltk --test log-query-tool -- --list-tests` | Replace `--list-tests` with exact `Class.test_method` names as separate arguments. |
| `./mmltk --test headless-compositor-tool -- --list-tests` | Supply one exact compositor name or a capture test substring. Check both summaries. |

The cold-bootstrap ownership case requires the explicit
`./mmltk --test log-query-tool --tools-ownership` invocation. Only that
mode grants container root and the capabilities needed for ownership changes.

### RF-DETR inference profiles

Choose one checkpoint, ONNX graph or engine alongside a compiled split.
Use the same artifact and companion for timing and accuracy.

```bash
./mmltk --test rfdetr-profile --executable mmltk_rfdetr_profile_runner -- \
  --compiled-path /workspace/compiled/val.bin --engine-path /workspace/output/model.engine \
  --batch-size 1 --device-id 0 --warmup-runs 20 --repetitions 1 --model-frames 200 \
  --report-path /workspace/build/validation/model-timing.json
```

Use `--model-frames N` to isolate forward execution on preloaded GPU inputs,
`--analysis-frames N --source-size S` for batch-one Live analysis through
settled annotations, or omit both for [validation](../src/backend/models/rfdetr/inference/tests/rfdetr_profile_runner.cpp).
Record the GPU, artifact hash, geometry, warmup and scope alongside the report.

### Data compilation and resampling profiles

Use a fresh output directory for each run. Hold geometry, input order,
worker count and CPU affinity fixed across comparisons.

```bash
./mmltk --test data-profile -- --mode Compile --encoding Jpeg \
  --test-dir /workspace/build/validation/data-profile-compile \
  --width 384 --height 384 --perceptual --mixed-geometry --shuffle-geometry \
  --num-images 256 --compile-workers 4 --warmup-runs 1 --repetitions 3
```

Use `Resample` for decoded RGB, `Pipeline` for local benchmark publication,
`Coconut` for the full recipe and `Loader` for compilation followed by CUDA
reads. Keep setup costs separate from repeated work.

### Replacing an active test run

Choose a named suite to preserve other runs. A valid `--test all`, even
filtered, asks earlier tests in the checkout to stop and retires their
containers before proceeding. Failed retirement blocks admission. Check
[processes](commands.md#process-snapshots) and [transcripts](logging.md#wrapper-build-test-and-tidy-transcripts).
Help and suite listing leave active tests alone.

## Selection, environment, deadlines, and debugging

Put wrapper options before `--` and runner arguments after it. Use one quoted
comma-separated Catch filter for a union. Verify the selected count and
treat unmatched filters or **No tests ran** as failed selection.

```bash
./mmltk --test core -- --list-tests
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests \
  --env MMLTK_GDR_TEST_DEVICE=0 -- '[gdr][hardware]'
./mmltk --test browser-app -- --js-test-name-pattern 'probe'
./mmltk --test browser-app -- --rust-package mmltk-browser-app view::workflow::gpu::tests
./mmltk --test browser-app -- --rust-package mmltk-studio-compiler --features compile-fail-tests
./mmltk --test core --executable mmltk_common_system_tests --config dev \
  --gdb-command run --gdb-command bt
```

Repeat `--env NAME` or `--env NAME=VALUE` for native tests. Select one native
executable for `--gdb` or ordered `--gdb-command` arguments. Packaged Wayland
debugging requires a private compositor. Native Catch has no whole-executable
deadline. Check [progress](#native-test-execution) before interrupting a run.
The [Wayland harness](../src/acceptance/tests/wayland/session.cpp) allows
20 seconds for startup, six for ordinary interaction and 15 for native
progress. Advancing model work can earn 90 seconds in its current phase.
Inspect the phase before diagnosing a timeout.

## Native symbol and link diagnostics

Inspect artifacts from the failing build in the existing development image.

```bash
./mmltk --diagnose-native-symbols --match RgbImageResizer --limit 30 \
  .cache/cmake/release/src/backend/data/libmmltk_backend_data.a
./mmltk --diagnose-native-symbols --elf-layout .cache/firefox/obj-minimal-opt/dist/firefox/libxul.so
```

For a [Firefox fault](logging.md#firefox-sigsegv-recovery), add the instruction
offset within its mapping to the mapping's file offset. Locate the executable
segment and add the offset within it to the segment virtual address. Pass
that value to `--address` on the matching [debug file](build.md#release-builds).
Confirm the defect with a test or gated diagnostics.

`./mmltk --diagnose-native-link mmltk` repeats the Release link in
`build/diagnostics/native-link.*`. Use it when builds are permitted.
Inspect `command.json` and `link.map` and trace a mangled name with
`--trace-symbol SYMBOL`. The diagnostic leaves the packaged binary untouched.

## Standalone CUDA/Vulkan diagnostic

Run `./mmltk --test cuda-vulkan -- --help` to build the Release probe and see
its arguments. Use `./mmltk --test cuda-vulkan -- 894 512 2 2 1 2 0 0` to
isolate interop from Firefox and the compositor. Check allocation, descriptor
ownership, timeline progress and pixels. The probe has a 120-second limit.
See [descriptor evidence](logging.md#vulkan-diagnostics-and-descriptor-provenance).

For a standalone C++ probe run `./mmltk --diagnose-gpu-program ./probe.cpp`.
Put `--torch`, `--onnx` and any `--input PATH` options before the source.
Pass program arguments afterward. Inputs appear read-only at
`/diagnostic/input/0`, `/diagnostic/input/1` and so on. See
[model inspection](gpu-execution.md#model-artifact-inspection).

## Packaged Wayland acceptance

Build with `./mmltk --build`. Run `./mmltk --test workspace-wayland --headless-compositor`
for [private Weston sessions](headless-wayland.md). Omit `--headless-compositor`
to use the visible desktop. Match package, viewport, fonts, theme, scale,
scroll and frame state before comparing pixels.

Read the [session output](headless-wayland.md#parallel-sessions), captures and
[presentation evidence](logging.md#rendered-ui-acceptance-evidence) together.

### Controller and process lifetime

Expect browser readiness, input settlement, native progress, a fresh draw
and a complete drain at shutdown. On a timeout read `workflow-stalled-<profile>`
and the log tails. Check host exit, Firefox terminal status, released readers
and [Weston teardown](headless-wayland.md#output-readiness-and-shutdown)
independently. [Recovery](logging.md#firefox-sigsegv-recovery) must show one
host and two browser identities across the fault.

### Responsive workspace captures

Select `workspace_wayland_workflows -c live-screen-masks`. Compare
`ui-redesign/` and `studio-redesign/` captures against the [layout atlas](layout.md)
at the granted sizes. Check clipped labels, independent scroll regions,
fixed footers and focus after a resize. Pair each PNG with the corresponding
[operation tree](gui-inspection.md#preserving-an-operation-tree).

### Keypoint and continuation workflows

Choose `keypoints` for joint editing, OKS, export and Live. Check saved paths
against the refreshed camera inventory. Verify the current draw and document
revision before importing a frame. Use `scratch` with [encoder evidence](#encoder-pretraining-evidence)
to check publication and Resume against the session saved by this attempt.

### Focused Wayland sections

Put `--list-tests` first after `--` to list cases without starting Weston.
Use one case and repeat `-c` to descend into nested sections. For independent
top-level workflows, pass distinct comma-separated names without spaces.

```bash
./mmltk --test workspace-wayland --headless-compositor -- --list-tests
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_retained -c direct
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c live-screen-masks,live-screen-refused
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c live-screen -c dma-buf
```

See the [scenarios](../src/acceptance/tests/wayland/scenarios.cpp) for available
sections. Use `workspace_wayland_quiet -c recover` for browser recovery and
`workspace_wayland_workflows -c workflows-oom` for canvas allocation recovery.

### Training chart captures

Select `workspace_wayland_workflows -c workflows`. Open the PNG, layout
and HTML siblings under `ui-redesign/training-charts-*`. Compare [tile order,
aspect and spacing](layout.md#train), then page and expand **Latest readings**.
Check resize, zoom, series visibility and the [rendered plot](logging.md#rendered-ui-acceptance-evidence).

### Studio parity

Choose a fresh, symlink-free reference under `build/validation/`. Check
repeatability on the same immutable Release package before comparing a second.

```bash
IMAGE=$(./mmltk --runtime-id)
REFERENCE=build/validation/studio-parity/local
MMLTK_IMAGE="$IMAGE" ./mmltk --test workspace-wayland --headless-compositor --studio-reference "$REFERENCE"
MMLTK_IMAGE="$IMAGE" ./mmltk --test workspace-wayland --headless-compositor --studio-compare "$REFERENCE"
./mmltk --test workspace-wayland --headless-compositor --studio-compare "$REFERENCE" --studio-case train-chooser-keyboard
```

Keep the sealed reference and its manifest intact. Match fonts, compositor,
driver and GPU. The [replay](../src/acceptance/tests/wayland/capture/studio_parity.cpp)
owns the launch environment and case. Omit Catch filters, `--env` and GDB.
Use `--studio-smoke` only when capturing a small reference. Repeat
`--studio-case` with manifest IDs on focused comparisons.

Open the sibling `.result-<pid>-<start>` directory. Under `cases/<id>/`,
match the first change in `diff.png` to `tree.json`, `inputs.json` and
`comparison.json`. A full pass requires a passing manifest and `full_matrix: true`.
Verify live workflows separately.

### Packaged performance comparisons

Use `workspace_wayland_performance` with a [section filter](#focused-wayland-sections).
Choose `shared-memory`, `dma-buf 60000/1001`, `dma-buf 120/1`, `dma-buf 240/1`
or `external HDMI`. Inspect `build/validation/capture-<desktop|camera>-<pid>-<start>.json`
against the [throughput targets](gpu-dma.md#throughput-targets).

#### Setup and sampling

Keep readiness, warmup and inspection outside the sampled interval.
[Analysis](../src/backend/media/live/analysis_duration.h) uses 20 completed
warmups and three five-second windows. Check complete windows, actual source
rate, measured GPU work and [observer effects](logging.md#live-measurement-records).

#### Capture and display qualification

For 1080p120 require a stable 1920 × 1080 source, at least 600 distinct
arrivals per window and complete loss and settlement accounting. Verify
camera input and USB timing independently. [The audit](../src/acceptance/tests/wayland/performance/performance_audit.cpp)
separates physical `capture_targets.met` from `capture_targets.headless_observed`.
A virtual pass leaves physical latency unverified. Check the read budget
and estimated display lag separately.

#### Matched Host and Device dispatch

```bash
./mmltk --test workspace-wayland --headless-compositor \
  --env MMLTK_WAYLAND_SELECTION_CROPS=3 --env MMLTK_WAYLAND_SELECTION_RESOLUTION=384 \
  -- workspace_wayland_performance -c '1080p120 Seg Nano matched dispatch'
```

Match [inputs](#local-benchmark-inputs), GPU, engine, precision, ordered
regions and intervals. Each selected cell keeps both methods. Require
parity and actual device dispatch. Report device-minus-host percentiles
only for `comparison_qualified: true`. Retain fallback observations separately.

#### Paired runtime comparisons

Set `BASELINE` to the full local image ID from `./mmltk --runtime-id`.
Run `./mmltk --test workspace-wayland --headless-compositor --compare-runtime "$BASELINE"`
against a distinct candidate image. To isolate selection instead, use
`MMLTK_IMAGE="$BASELINE"` for the candidate and add `--compare-rfdetr-selection=1`
or `=3`. Omit case filters and debugger options.

The wrapper alternates which image runs first across five pairs. Read
`build/validation/capture-performance-<pid>/comparison.json` for qualified
pairs and candidate deltas. If interrupted after one to four qualified
pairs, repeat the command with `--resume-comparison DIR` pointing to that
run directory. Keep both images, the model, selector and treatment options
unchanged. Preserve the earlier directory and its reports.

### Live camera capture

**A private display leaves physical inputs exposed.** Review the [host
effects](commands.md#supervised-camera-capture) before an unfiltered `all`
or a supervised retry. Select an idle camera. The wrapper can open the
device and change host settings temporarily.

```bash
./mmltk --test application-systems --executable mmltk_backend_media_live_tests \
  --env MMLTK_LIVE_CAMERA_PATH=/dev/video0 -- '[camera_restart_physical]'
./mmltk --test application-systems --executable mmltk_backend_media_live_tests \
  --env MMLTK_LIVE_CAMERA_PATH=/dev/video0 --capture-usb=UsbVramDma --qualify-capture -- '[usb_vram_physical]'
./mmltk --test application-systems --executable mmltk_controller_live_tests \
  --capture-desktop=DesktopVramDma --qualify-capture -- '[live_retained_physical]'
```

Verify negotiated mode and completed GPU frames across V4L2 restart. Direct
USB needs an active signal and device mapping. Confirm [restoration](logging.md#capture-supervisor-custody)
before reopening. Only positive evidence of absence or missing HDMI signal
can excuse unavailable hardware. Keep physical qualification false in that
case and require passing data and media Live suites. Permissions, setup
errors and restoration failures require investigation.

### Live screen capture

Use `workspace_wayland_workflows -c live-screen` with the private compositor.
The fixture supplies its own bus, portal and patterned PipeWire monitor.
[Real monitor consent](headless-wayland.md#live-monitor-consent) is opt-in.

| Section | Check |
| --- | --- |
| `live-screen` | Crop and scale, source changes, fresh draw after restart, native and exported providers |
| `live-screen-masks` | Known overlay pixels, review, clean frame after disabling masks |
| `live-screen-permission` | Stop during consent closes the request before publication |
| `live-screen-refused` | Invalid crops leave committed history intact |
| `live-screen-dma` | Actual DMA-BUF ingress on supported hardware |

Match each draw to the [completed transfer](logging.md#live-screen-capture-evidence).
Check fallback warnings against the actual Auto route. Use `[typed_desktop]`
for strict direct admission.

#### Continuous DMA-BUF capture

Compare fitted preview, a centered crop and the three analysis providers at
`60000/1001` and `120/1`. Separate first import from continuous ingress.
Check input age at the next tick. The [audit](../src/acceptance/tests/wayland/capture/screen_audit.cpp)
matches provider calls to GPU inputs and checks serial execution even when
receipts arrive late. These times exclude physical scanout.

#### Focused native checks

Use `application-systems` with `mmltk_backend_media_live_tests` to check
capture and with `mmltk_controller_live_tests` for retained readers. List cases
first and preserve the original device and transport during a retry.

### Dataset presentation and lifecycle

Choose `workspace_wayland_retained` for real compilation, cancellation and
restart and `workspace_wayland_dpi` for scaled layouts. Check active progress
at each resize against [native and rendered evidence](logging.md#dataset-presentation-evidence).
Verify a fresh generation on restart. Local progress fixtures establish
layout and caption behavior independently of actual compiler throughput.

### Packaged clipboard access

Select `workspace_wayland_workflows -c status-clipboard`. Copy a real error
using mouse and keyboard, then paste into an independent field. Check title,
two newlines and detail, including retry feedback. The [packaged browser](../third_party/firefox/dom/base/nsContentUtils.cpp)
uses the exact running application origin for content access.

## GUI behavior and evidence ownership

```text
input -> Iced intent -> native operation -> product -> draw -> presentation
```

Locate the first missing handoff. Check local state and focus with
[widget tests](#iced-input-and-rendering), admission and lifecycle in the
owning native suite, then [inspect](gui-inspection.md) and exercise the
packaged application. Correlate operation, frame and draw identities.
A valid control tree alone leaves the pixels unverified.

## Training mathematics and compilation evidence

Use `rfdetr` for [training equations](rfdetr-training.md), eager and compiled
paths, optimizer state and Resume. Use the [case results](logging.md#catch-selection-and-terminal-evidence)
to distinguish assertions, external comparisons and hardware skips.

### Independent upstream diagnostic

Use `./mmltk --test rfdetr --with-upstream` to prepare detector references
and a missing baseline session. Budget space before generation. For a separate
diagnostic, choose a fresh destination and clean [pinned sources](../tools/oracle/rfdetr_sources.json).

```bash
./mmltk --diagnose-rfdetr-upstream --output build/validation/rfdetr-math/upstream
./mmltk --test rfdetr --executable mmltk_backend_models_rfdetr_core_tests \
  --env MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=/workspace/build/validation/rfdetr-math/upstream \
  -- '[upstream_oracle]'
```

Use `--inventory-only` for asset checks or `--case ID` for one reference.
A generated manifest awaits comparison. Full numerical acceptance requires
the core, training, inference and export stages and `passed_required_checks`
in `verdict.json`. Preserve [comparison reports](logging.md#upstream-numerical-comparisons),
indexes and manifests. Remove tensor payloads after the last required
consumer, including optimizer and trained export. Prepare missing cases in a
fresh directory. Partially retained inputs cannot certify a new full run.

### Deployment conformance

Run `./mmltk --test rfdetr --with-upstream=quantization`. For a focused
retry use `mmltk_backend_models_rfdetr_export_tests` with the existing
`MMLTK_RFDETR_QUANTIZATION_DIR` and `-- '[quantization_oracle]'`. Match
[deployment precision](rfdetr-workflows.md#deployment-precision), calibration
inputs, graph and engine identities before comparing output.

### Encoder pretraining evidence

Run `./mmltk --test rfdetr --with-upstream=encoder-pretraining`. Retry
`mmltk_backend_models_rfdetr_core_tests` with `-- '[encoder_pretraining_oracle]'`.
Supply `MMLTK_RFDETR_ENCODER_PRETRAINING_DIR` to reuse the manifest and all
three original assets for training and Wayland lifecycles. Invalid explicit
inputs fail without repair.

### Numerical gates and trajectory observations

Check exact identities and shapes before numerical values. [The comparator](../src/backend/models/rfdetr/core/tests/checkpoint_fixture_support/upstream_oracle_fixture.cpp)
checks forward values elementwise and complete derivative vectors by maximum
and L2 error. Match weights for gradient checks and clipped gradients for
optimizer checks. Keep independent trajectories separate. They cannot
establish equal convergence, accuracy or throughput.

## Benchmark compilation evidence

Start with `./mmltk --test core --executable mmltk_backend_data_tests -- --list-tests`.
Use [bounded benchmark fixtures](../src/backend/data/tests/benchmark)
for acquisition, conversion, publication and recovery. Hold one resource
and require independent work to advance. Check cancellation and repair
against the prior published output. Trace [compiler progress](logging.md#benchmark-compilation-traces)
through the controller before comparing the [rendered status](#dataset-presentation-and-lifecycle).

### Compiled Explore opening measurements

```bash
./mmltk --diagnose-benchmark-image --compiled compiled/train.bin --sample 0 \
  --profile-compiled 8 --cold-compiled
```

Match input, affinity, NUMA and cache conditions. [Opening](datasets.md#loading-a-compiled-file)
measures metadata copy and aggregation. Keep verification, label summaries
and drawing separate. File-local eviction can leave other caches warm.

## Shared fixtures and evidence

Put reusable neutral setup in [test support](../src/test_support) and domain
fixtures with their owners. Keep the input, action, independent expectation
and failure boundary visible in each test. Register child executables with
[component CMake](../cmake/MmltkComponent.cmake). Keep production interfaces
intact. Save build or image identity, target, filters, terminal results and
skips under ignored `build/validation/`.

### Iced input and rendering

Use the [widget harness](../src/frontend/iced/src/test_support/widgets.rs)
for messages and invalidation and the [application shell](../src/frontend/iced/src/app/surface_input_tests.rs)
for focus and deferred operations. Target observed bounds, check emitted
intents and confirm rendered behavior in the [package](#packaged-wayland-acceptance).

### Asynchronous fixture lifetime

1. Choose a [notification](../src/test_support/async/async_test_utils.hpp)
   for a changing predicate, a gate for a deliberate hold and a future for
   the result or worker exception. Declare borrowed data and gates before
   workers so callbacks finish before their storage disappears.
2. Declare future slots, install `release_on_exit` and only then launch work.
   A later launch failure must release blocked workers before joining them.
   Check pending work, release explicitly and collect results on the Catch
   thread. A timeout fails the case.
3. Return worker errors to the test thread for [assertions](../src/test_support/async/async_test_assertions.hpp).
   Acquire and release GPU locks on their owning thread. Settle every reader
   before teardown and skip missing devices only for optional cases.
