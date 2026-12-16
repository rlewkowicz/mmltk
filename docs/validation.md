# Validation and focused tests

[Wiki index](README.md) · [Quick start](../README.md#build) · [Logging](logging.md) · [Headless Wayland](headless-wayland.md)

[AGENTS.md](../AGENTS.md#final-validation-workflow) owns validation scope, stage
order, fix/review ownership, checkpoints, and the final documentation pass.
Outside action-plan execution, use focused checks for the changed behavior and
affected boundaries. During action-plan execution, the initial checks after the
final full build run in this order.

```bash
./mmltk --test all
./mmltk --test workspace-wayland --headless-compositor
```

Keep passing results, including successful cases in a suite that had failures.
After a fix, rebuild changed product code with `./mmltk --build`, then use
the owning suite and case filters for failures and directly affected checks.
Finish any required checks left unexecuted. Validation completes when every
required check has a passing result across these runs. Each of the two tidy
stages separately requires a complete clean tidy pass. [Final Validation workflow](../AGENTS.md#final-validation-workflow)
· [Choosing a focused suite](#replacing-an-active-test-run)

Unfiltered `all` runs native, browser JavaScript/Rust, cleanup/declaration,
log-query, and compositor fixtures. External RF-DETR upstream comparisons,
encoder-pretraining comparisons and historical-session acceptance are opt-in:
ordinary runs do not prepare their data and report those cases as skipped when
no explicit evidence is supplied. `--with-upstream` prepares the full detector
references and historical session; the separate
`--with-upstream=encoder-pretraining` selects only encoder evidence preparation.
Both options apply to `all` or `rfdetr` and are mutually exclusive.
`--env MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=PATH` and
`--env MMLTK_RFDETR_BASELINE_SESSION=PATH` reuse existing evidence without
generating either missing fixture. Explicit
`MMLTK_RFDETR_ENCODER_PRETRAINING_DIR` selects existing
[encoder evidence](#encoder-pretraining-evidence), including its optional Wayland
lifecycle. Full upstream references can exceed 1 TiB;
they are tensor snapshots, separate from diagnostic logs. New-model numerical
acceptance still requires the explicitly selected comparisons to pass.

## Formatting and static analysis

```bash
./mmltk --tidy
./mmltk --tidy --rust-only
./mmltk --tidy --file src/common/system/cpu_affinity.cpp src/common/system/execution_policy.cpp
./mmltk --tidy --file src/backend/imaging/explore/explore_render_core.cu
./mmltk --tidy --start-at src/common/system/cpu_affinity.cpp
```

Full tidy runs [tools analysis](#native-tool-analysis), formats tracked
first-party C/C++/CUDA and the `mmltk-browser-app` Rust package, refreshes
`.cache/cmake/analysis`, then runs supported clang-tidy checks and exact GCC
objects for reflection units. Clang-tidy uses C++23 for ordinary C++ units,
preserves C mode for `.c` files and covers CUDA host/device at `sm_86`.
[PCH/header isolation](build.md#target-declarations-and-precompiled-headers)
remain enabled. Cppcheck and `--cppcheck-only` are disabled because reflection
syntax is unsupported.

| Selection | Scope |
| --- | --- |
| `--file PATH...` | One/grouped tracked sources; skips package-wide Rust formatting |
| `--start-at PATH` | Resume native units; retains Rust formatting |
| `--rust-only` | Containerized Rust formatting only; no native configuration/analysis |

File/resume selections are mutually exclusive. Rust-only rejects native
selection and third-party options. Each action-plan tidy stage finishes with
a full tidy pass after any focused retries. `--rust-only` runs the Rust formatter.

[.clang-format](../.clang-format): Google base, 200 columns, one-column indent
and continuation, no tabs, Clang 22 long braced-list opening/closing breaks,
`LambdaBodyIndentation: OuterScope`. Local aggregates can anchor callback tables;
formatting alone is not structural reduction. [.clang-tidy](../.clang-tidy)
sets `modernize-use-auto.MinTypeNameLength=5`, a spelling threshold that does
not replace ownership clarity.

[run_static_analysis.cpp](../tools/toolchain/run_static_analysis.cpp) owns
analysis overrides. [Transcripts](logging.md#wrapper-build-test-and-tidy-transcripts)
use `MMLTK_TIDY_LOG_FILE` for an explicit destination.

### Native tool analysis

```bash
./mmltk --tidy-tools
./mmltk --tidy-tools --file tools/mmltk.cpp tools/driver/tool_command.cpp
./mmltk --tidy-tools --start-at tools/logging/log_query.cpp
```

Tools tidy uses `.cache/cmake/tools`, the tools image, and registered units
only. C++26/modules are checked by building exact GCC objects/dependencies;
clang-tidy cannot consume GCC BMIs. Grouped file/resume rules match full tidy;
resume uses registration order. Focused selections require the database from
`--build-tools`.

Full `--tidy` routes mixed file selections to their tools/product graphs.
Product-dependent diagnostics belong to product analysis. Full formatting also
covers isolated oracle/Weston sources, whose compilation stays in their own
images; oracle preparation is `--diagnose-rfdetr-upstream --build-only`.
Tools tidy rejects foreign-graph, Rust, and third-party selections. It retains
the tidy transcript without publishing tools; rebuild them before exercising
changed behavior.

## PCH include audit

```bash
./mmltk --audit-includes report
./mmltk --audit-includes preview
./mmltk --audit-includes fix
```

[audit_includes.cpp](../tools/cleanup/audit_includes.cpp) lexically inventories
checked-in PCH groups and conservatively replaces includes; it is not semantic
include-what-you-use. Default `report` and `preview` leave source unchanged;
`fix` applies admitted edits. The existing Release graph is default;
`--refresh` first reconfigures it with browser-host/Firefox enabled.
`--build-dir PATH` selects a graph; `--output PREFIX` replaces default
`output/include-audit.{json,md}`. Use the wrapper for every mode.

Reports retain folder/large-file inventories, standard/Linux frequencies,
repeated local bundles, every source compiler context, proposals, PCH issues,
and concrete retention reasons. Inactive branches count lexically; frequency
alone proves no redundancy.

Rewriting requires every context's owner, generated policy, output, and exact
target-local forced PCH to agree; only common eligible groups apply. Conflicting
use/skip, missing groups, wrong forced includes, mismatched owners, or hidden
response-file evidence block edits. Declaration headers remain self-contained.
CUDA, modules/importers, no-PCH/standalone/excluded contexts, and unconsumed groups
retain direct includes; that retention is not a cleanup failure.

`fix` first runs [toolchain invariants](../tools/toolchain/check_toolchain_invariants.cpp),
including creation/use environment equality and exclusions. It preserves
comments/branches, checks original snapshots, and atomically replaces files
with modes retained. [Build policy](build.md#target-declarations-and-precompiled-headers)
owns registration/generated paths. Audit success proves neither tests nor speedup.

## Deduplication reports

```bash
./mmltk --cleanup-report cpp
./mmltk --cleanup-report frontend
./mmltk --cleanup-report tools
./mmltk --cleanup-report all
```

[generate_cleanup_json.cpp](../tools/cleanup/generate_cleanup_json.cpp) writes
`cleanup/{cpp,frontend,tools}-code-deduplication.json`; `all` runs all profiles.
`hits`/`structural_hits` contain match sizes, paths/ranges, consolidation patterns,
with cross-file hits first. Reports change no source. [AGENTS rules](../AGENTS.md#code-deduplication)
own applicable profiles and resolution.

`cleanup/rejected.json` separately retains profile configuration, inventory,
producer, rejected candidates, suppressions, and Duplo `raw_hits`. Updating one
profile preserves others. Every output is replaced atomically. Producer records
native module/source, executing ELF path/SHA-256, and adjacent tools input hash;
raw reports use the same identity.

| Profile | Inventory / minimum |
| --- | --- |
| C++ | First-party native; Duplo 6 lines, CPD 39 tokens, identifiers anonymized/literal sequences ignored |
| Frontend | Duplo 9 lines, CPD 75 tokens |
| Tools | Recursive authored `tools/` modules/sources/headers, driver/fixtures, untracked-unignored files; excludes build/generated/vendor/deleted paths; C++ settings |

C++ context filtering applies at every CPD size and code-bearing Duplo hit. It
compares complete statements with operation/type/member/constants/assertions
and local-variable relationships restored; independent dimension/storage reads
retain role names. It rejects fragments hiding different callees/arguments,
signature boilerplate, aliases, adjacent getters, isolated calls, lock-forward
bodies, and bodyless loop headers. Receiver/local-value forms can match through
one method API while repeated-input relationships remain distinct. Arithmetic,
CUDA setup, and scalar/admission work have no blanket exclusion.

Candidates include repeated executable sequences, identical complete records in
distinct declarations, and same-name overloads sharing complete first parameter
and meaningful opening setup; a guard/alias alone is insufficient. Repeated
parts of one statement/declaration are not independent occurrences. Cross-function
fragments are compared as balanced complete statements; default arguments do
not interrupt indexing, compound returns keep constants, and unbalanced syntax
stays visible. Equivalent CPD patterns consolidate without dropping targets.
Duplo preserves multiline literals/embedded scripts for manual inspection;
non-code rejections retain reasons.

The lexical index loads/indexes one affected file at a time, caches boundaries/
owners, and groups spans without all-pairs function comparison. No filename
exclusions or suppression registry apply. Review containing operations, existing
APIs, ownership, and lifetime before extraction; sizes/covered lines are not
removable-line estimates.

Only inspected false positives permit narrow `CLEANUP-IGNORE` or bounded
`CLEANUP-OFF`/`CLEANUP-ON`; rejected coordinates/reasons/counts remain in output.
[Detector integrity](#raw-cpd-and-declaration-formatting) applies throughout.
Clean ordinary reports prove neither zero raw repetition nor complete human review.

## Raw CPD and declaration formatting

```bash
./mmltk --raw-cpd
./mmltk --raw-cpd --min-tokens 12 --output cleanup/declarations-raw.json
./mmltk --raw-cpd --review
./mmltk --raw-cpd --review --output cleanup/declarations-review.json
./mmltk --raw-cpd --tools
./mmltk --raw-cpd --tools --review
./mmltk --format-declarations check
./mmltk --format-declarations preview --file src/backend/models/rfdetr/contract/train_recipe.h
./mmltk --format-declarations fix --file src/backend/models/rfdetr/contract/train_recipe.h
```

[generate_cleanup_json.cpp](../tools/cleanup/generate_cleanup_json.cpp) owns both
ordinary cleanup and raw evidence. Raw CPD defaults to 12 tokens (minimum 2),
preserves exact identifier/literal spelling, disables block skipping,
and applies no source-context filter or inline suppression. Its first-party
C/C++/CUDA inventory includes ordinary and template headers, modules, and
untracked unignored files, excludes `third_party`, and omits deleted paths.
This is declaration triage, not a verdict that every lexical match should be
extracted into a shared algorithm. `--tools` selects the standalone native tool
inventory and defaults to `cleanup/tools-raw.json`, or
`cleanup/tools-review.json` and `.md` with `--review`.

Ordinary and raw CPD both scan immutable temporary copies with unique supported
`.cpp` or `.rs` suffixes, so CUDA, module, and template-header inputs actually
reach the selected lexer. A one-to-one map restores the original source paths.
PMD `CPD-OFF`/`CPD-ON` markers are neutralized only inside comments, preserving
their length; strings containing marker-like text remain unchanged. Original
line endings, offsets, ranges, and reported text remain intact. End columns are
exclusive, and coordinate validation rejects spans outside the original source
or splitting a Unicode surrogate pair. Both modes require complete per-file
lexer coverage and valid match records, and compare source SHA-256 identities
before publishing. An error cannot become an apparently clean partial report.

The format-1 raw report defaults to
`cleanup/declarations-raw.json`: `inventory`, detector configuration/status,
`raw_matches` with original occurrence coordinates/text, independent
`classified_context`, and a summary. Classification supplies context without
adding or deleting detector matches. Raw mode rejects nonzero detector status,
error/processing-error XML, diagnostic exceptions, or incomplete lexer coverage;
ordinary mode uses the same detector-integrity checks.

### Review candidates and the large-file queue

`--review` adds `review` to the raw report and defaults to
`cleanup/declarations-review.json` plus `cleanup/declarations-review.md`.
`--output` chooses the JSON path and the same-stem Markdown sibling. Both
renderings are prepared before publication and each replacement is atomic;
the pair is not a filesystem transaction. Candidate presence is successful
analysis, not a failing check.

The review inventory includes first-party authored native, Rust, JavaScript/
TypeScript, Python, shell, CMake, HTML/CSS, and Dockerfile code, including the
native wrapper sources. It uses tracked and untracked-unignored Git inputs and omits
deleted paths, third-party code, and generated/output trees. Each entry records
language, byte and physical-line counts, SHA-256, dedicated/embedded test
evidence, family IDs, and `status: "unreviewed"`. Non-C++ languages receive size
triage only. The queue includes every file **over 500 physical lines** and any
file with a candidate family. A file with exactly 500 lines needs a candidate
family to enter the queue.

[review_patterns.cpp](../tools/cleanup/review_patterns.cpp) groups bounded lexical
CLI bindings, CLI exclusions, trait declarations, repeated qualifications, and
same-name mappings with at least three distinct occurrences. Families retain
original spans and owner evidence, invariant tokens, varying slots and values,
file/owner/occurrence counts, and overlapping raw-match IDs. Raw matches,
independent declaration classifications, and review families stay separate;
manual/rejected classification context remains in the JSON. Covered-line counts
merge overlapping spans and do not estimate removable or production lines.

Markdown lists the queue and shows up to three excerpts per family, each at
most eight lines and 800 characters. Full anchors and values remain in JSON.
Every entry remains unreviewed until a person inspects it; generating the queue
does not establish a complete visual inspection, semantic equivalence, or safe
extraction. File size is an inspection trigger, not a refactoring requirement.

### Annotation formatter

[format_declarations.cpp](../tools/cleanup/format_declarations.cpp) shares the lexical
index and classifiers in
[declaration_patterns.cpp](../tools/cleanup/declaration_patterns.cpp). It is not
a semantic C++ parser. By default it examines the complete first-party C++
inventory; repeat `--file PATH` to narrow it. Files must belong to that
inventory. Macro-conflict inspection still covers the full inventory.
`--report PATH` selects the format-1 JSON report, default
`cleanup/declarations-format.json`; both tools require a `.json` output path.

Every formatter mode writes original spans, reasons, proposed edits, retained
candidates, manual findings, and summary counts atomically. **Check** exits 1
when safe edits remain, 0 otherwise (manual findings can still remain), and 2
on an error. **Preview** leaves sources unchanged and reports before/after
text. **Fix** applies only proven annotation spelling/direct-include edits,
checks that each original file is unchanged, preserves its mode, and replaces
it atomically. Repeated fix is idempotent.

Automatic policy rewriting requires an absolute canonical name or an absolute
global alias to the absolute canonical namespace. Relative lookup remains
manual, as do conditional dependencies, annotation comments, conflicting
macros, ambiguous syntax, and unsupported comma-containing type arguments.
Template module inputs such as `.cppm.in` retain manual include placement.
The [authoring guide](reflection.md) owns macro semantics and examples. This
formatter does not consolidate repeated records or infer application owners.

The `cleanup-tool` fixtures cover inventory, ordinary filters and suppressions,
raw exact-spelling evidence and incomplete-scan rejection, original ranges,
source hashes, supported detector suffixes, review-family/queue accounting,
classification, conservative policy lookup, and formatter idempotence. They
run within unfiltered `all`. A standalone filtered retry is:

```bash
./mmltk --test cleanup-tool -- --test-name-pattern PATTERN
```

## Native and browser suites

```bash
./mmltk --test list
./mmltk --test core
./mmltk --test application-systems --executable mmltk_controller_visual_systems_tests
./mmltk --test application-systems --executable mmltk_controller_explore_tests
./mmltk --test browser-app
```

Native selections configure the cached Release graph by default, explicitly
build selected test targets, and run their executables. Current targets can be
Ninja no-ops. `--config dev` selects the development graph where supported.
The browser-app suite owns the GUI graph, direct JavaScript-module tests, and
Cargo tests for the browser app and vendored `iced_plot` workspace member,
plus an explicit `iced_aw --lib` invocation with `--no-default-features` and
`--features number_input,selection_list`. The iced_aw selection covers its
library tests; dependency-generated illustrative icon doctests are outside that
selection. The [frontend CMake registration](../src/frontend/iced/CMakeLists.txt)
owns both execution and the corresponding `--no-run` check commands.
Its JavaScript selection includes
[browser_bundle.test.mjs](../src/frontend/iced/tests/browser_bundle.test.mjs),
which exercises the native bundle publisher's Wasm-reference admission and
the index's gated window observations. This runs with the existing integration,
graphics, and recovery adapter cases.
Whether invoked directly or through `all`, `browser-app` requests NVIDIA
graphics access, requires the container's NVIDIA Vulkan ICD manifests and
sets `WGPU_BACKEND=vulkan`. The wrapper preloads the NVIDIA Vulkan ICD,
`libGLX_nvidia.so.0`, for the frontend test command. This reserves static
thread-local storage for `libnvidia-tls` at process startup and keeps the
driver loaded as tests create and release headless devices. [Browser test launcher](../tools/mmltk.cpp)

The browser-app/iced_plot Cargo invocation sets `RUST_TEST_THREADS=1` to
serialize cases that own independent Vulkan devices. The iced_aw library
invocation retains its own test scheduling. `iced_plot` declares the native
dependencies for its package tests and doctests. [Plot manifest](../third_party/iced_plot/Cargo.toml)

These are first-party application suites. `browser-runtime` exercises desktop
startup and process ownership with fixtures; `workspace-wayland` runs the
packaged application. Firefox coverage remains indirect through these routes,
under the [repository test policy](../AGENTS.md#tests); Firefox-owned suites are
outside the permitted test set.

| Suite | Selection |
| --- | --- |
| `application-systems` | Annotation, browser, service, shared test-support, shell, data/compute, presentation, Explore, Upscale, Live, GPU, and media Live/video suites |
| `application-contracts` | Annotation, browser, service, shared test-support, presentation, Explore, Upscale, Live, and serialization suites |
| `transport` | Physical browser transport and attachment |
| `browser-runtime` | Desktop entrypoint and Firefox process-owner fixtures |
| `core` | Core acceptance, presentation, dataset, image resampling, model catalog, system/concurrency, CLI, and tool tests |
| `rfdetr` | Native RF-DETR contract, core, augmentation, training, inference, export, ML CUDA/layers, raster, and video suites |
| `rfdetr-profile` | Instrumented training runner in `dev` by default. Select `mmltk_rfdetr_profile_runner` for [inference profiles](#rf-detr-inference-profiles) in the Release graph. |
| `data-profile` | Opt-in CPU Directory compile, benchmark pipeline/archive, pixels, retained-RGB resample, full Coconut or CUDA loader profile. Defaults to the Release graph. |
| `browser-app` | Rust/Iced protocol, workflow state, plots, transport, image-custody, and integration-driver tests; vendored `iced_plot` and selected `iced_aw` library tests; direct JavaScript adapter tests |
| `workspace-wayland` | Packaged Firefox/NVIDIA hardware acceptance |
| `cuda-vulkan` | Standalone CUDA/Vulkan allocation, FD, timeline, pixel, and exporter-exit diagnostic |
| `headless-compositor` | Real NVIDIA Weston availability and protocol checks |
| `headless-compositor-tool` | Supervisor ownership/failure fixtures without GPU |
| `cleanup-tool` | Cleanup/raw-CPD evidence, declaration formatter, review-candidate, and include-audit fixtures |
| `log-query-tool` | Log parser/query/correlation/triage fixtures |
| `build` | Build the configured native test targets without running them |
| `all` | Build native test targets; run ordinary native executables, browser JavaScript/Rust tests, cleanup/declaration, log-query, and compositor fixtures |

`all` builds `mmltk_workspace_wayland_integration` but excludes it from its run
list. With no native executable or runner-argument filter, it then executes
`browser-app`, `cleanup-tool`, `log-query-tool`, and `headless-compositor-tool`,
retaining the first nonzero status while running the remaining groups.
`all --executable TARGET` and `all -- FILTER`
remain native selections and do not append those fixture groups. `all` does not
execute `cuda-vulkan`, the real `headless-compositor` check, or either profile
runner. Full Coconut download/compilation is never implicit in `all`.
`gui` and `tsan` suite names are currently unavailable even though other
GUI/development build facilities exist.
Product-build `--no-run` checks prove Rust test compilation only. Execution
requires unfiltered `all` or standalone `browser-app`, including its JavaScript
cases.

Some RF-DETR tests download model checkpoints and derive normalized weights,
ONNX, and TensorRT engines in `.cache/tests/rfdetr` on first use. Hardware-gated
tests may skip when their requirements are unavailable; a skip is not hardware
acceptance evidence.

### Native tool fixtures

The [separate tools runner](build.md#composition-and-fixture-isolation),
`mmltk-tests`, owns these fixtures. The production driver starts that runner
for internal fixture requests and contains only production code. Public suite
routing stays containerized:

| Public suite | Native fixture commands |
| --- | --- |
| `cleanup-tool` | `test-generate-cleanup-json`, `test-format-declarations`, `test-review-candidates`, `test-audit-includes` |
| `log-query-tool` | `test-log-query` |
| `headless-compositor-tool` | `test-headless-compositor`, `test-capture-isolation` |

The native commands support `--list-tests`; the public log-query and compositor
suites forward it after `--`. The cleanup suite instead supports the shared
`--test-name-pattern` selection described [below](#selection-environment-deadlines-and-debugging).
Rebuild changed fixtures with `./mmltk --build-tools` before running them.
Standalone log-query and compositor fixture suites require the existing build
image, use read-only repository mounts without GPU/network access, and build
or pull no image. The cleanup suite uses the ordinary build-image preparation.

The log-query tooling suite also exercises wrapper capture and process
ownership with isolated checkouts and a simulated Docker command. Its runtime
cases cover [GUI replacement](commands.md#gui-session-replacement) of shared
raw sessions, an existing GUI, and an owner still preparing its container;
retention of other checkout/test owners; and rejection of a delayed older GUI
after a newer invocation has started. These checks exercise wrapper admission
and cleanup without requiring a display or stopping real application sessions.

The explicit `./mmltk --test log-query-tool --tools-ownership` selection runs
the cold-bootstrap ownership/handoff fixture as container root with the
required UID/GID and ownership capabilities. Ordinary fixture discovery and
`all` omit that case and retain restricted container permissions.

### RF-DETR inference profiles

The [C++ runner](../src/backend/models/rfdetr/inference/tests/rfdetr_profile_runner.cpp)
requires `--compiled-path` and exactly one model input, `--checkpoint-path`,
`--onnx-path` or `--engine-path`. Use the same saved engine and companion
for timing and accuracy. The example measures a fixed batch-one engine against
a compiled validation split mounted inside the wrapper.

```bash
./mmltk --test rfdetr-profile --executable mmltk_rfdetr_profile_runner -- \
  --compiled-path /workspace/compiled/val.bin --engine-path /workspace/output/model.engine \
  --batch-size 1 --device-id 0 --warmup-runs 20 --repetitions 1 --model-frames 200 \
  --report-path /workspace/build/validation/model-timing.json
```

| Scope | What the report measures |
| --- | --- |
| `--model-frames N` | Raw model forward through completion on preloaded normalized GPU inputs. By default the first eligible square image is repeated across the batch at binding geometry. Matched crops use batch one and join all forwards. Preparation, copies, ranking, capture and drawing are outside the timed interval. |
| `--analysis-frames N --source-size S` | The production Live provider on batch one. Up to 32 preloaded BGR images cycle through preprocessing, model, postprocessing and settled annotations. Capture, drawing and scanout lie outside this measurement. |
| Omit both frame options | Full production validation, including loading, inference and evaluation. `--limit-images 0` uses the entire eligible split. `--report-path` writes the validation report with per-task metrics. |

For frame timing, each repetition adds a window of N measured frames after
the initial warmup. JSON includes GPU UUID, artifact path and SHA-256,
throughput, wall and CUDA stream times in milliseconds, both overall and by
window. [Nearest-rank quantiles](../src/test_support/sample_quantiles.h)
need one sample for p50, 20 for p95 and 100 for p99. Shorter samples leave
the corresponding value null. `wall_median_ms` separately retains the upper
middle sample. Full validation runs one complete pass for each warmup and
repetition. Use `--warmup-runs 0 --repetitions 1` for a single accuracy pass.

To match a packaged run, take the actual ordered `[x,y,width,height]` crop
rectangles, source extent, model and precision from its report. This example
uses a compatible checkpoint and compiled images at model resolution.

```bash
./mmltk --test rfdetr-profile --executable mmltk_rfdetr_profile_runner -- \
  --compiled-path /workspace/compiled/val.bin --checkpoint-path /workspace/checkpoints/model.pt \
  --batch-size 1 --device-id 0 --native-precision Float16 --warmup-runs 20 \
  --repetitions 5 --analysis-frames 200 --source-width 1024 --source-height 768 \
  --analysis-crops 1 --analysis-regions '[[192,64,640,640]]' \
  --measure-detector 1 --selection-method StableSort \
  --report-path /workspace/build/validation/provider-stable.json
```

Use `--analysis-crops 1` or `3`, with one in-bounds rectangle per crop.
Width and height default independently to `--source-size` (640). Preloading
resizes compiled images to this source extent. Matching geometry alone says
nothing about matching the original pixels. Repeat with `Bounded`, with
`--measure-detector 0` for provider timing without detector callbacks, and
with `--model-frames` replacing `--analysis-frames` to isolate forward work.
Give each result its own path. A method label on a model-only run sets up
matching crop inputs without executing selection.

For provider measurements, check `crop_work` for the [executed ranking](rfdetr-workflows.md#model-input-and-detection-selection)
on each crop. An explicit method with observed ranking also produces
`selector_only` using fixed FP32 post-sigmoid probabilities of the first
crop's shape. Additional peaks, retained bytes and cumulative allocations
describe the CUDA caching allocator. They measure different quantities from
resident memory and driver allocation counts. Compare each scope directly.
Subtracting independent runs cannot isolate a pipeline stage.

Use `--native-precision Float32|Float16|BFloat16` with a checkpoint. Supply
`--preset NAME` for artifacts needing a preset. To prepare and save an engine
from weights or ONNX, use `--deployment-precision Float32|Float16|MixedInt8Float16`
and `--save-engine PATH`. In this runner, mixed calibration takes a compiled
split or a normalized `.npy` through `--calibration-path`. With a compiled
training split, `--calibration-images N --calibration-sample-path NEW.npy`
writes normalized midpoint-spaced eligible samples and a `.npy.json` manifest
with the exact slots and class coverage. Preparation uses that new array. For
an existing engine, select `--engine-path` and omit preparation options.
[Production calibration sources](rfdetr-workflows.md#choosing-calibration-data)

### Data compilation and resampling profiles

`./mmltk --test data-profile -- --help` prepares the selected profile target and
its dependencies, then prints its reflected options. The
[runner](../src/backend/data/tests/profile_runner.cpp) calls production owners;
its [shared reflected options](../src/backend/data/tests/profile_support.h)
and [option admission](../src/backend/data/tests/profile_support.cpp) serve
every mode. All runner arguments follow `--` and
paths there are container-visible paths (`/workspace` is this checkout).
Select a mode explicitly:

| Mode | Timed work |
| --- | --- |
| `Compile` | Directory preparation, STB decode/resize, labels, and compiled-file finalization; synthetic `Png` or `Jpeg` bytes use Directory's numbered `.png` filenames |
| `Pixels` | Shared benchmark decode/resize/store into bounded memory destinations; benchmark JPEG uses TurboJPEG, PNG uses STB |
| `Resample` | Shared CPU resize/store from RGB decoded before timing; setup is reported separately |
| `Pipeline` | Bounded local benchmark publication, image/label processing, file services, mapped output, and finalization; Archive input selects the focused transport variant described below |
| `Coconut` | Complete Coconut recipe with Stock validation and dropped-mask recovery, Stretch, and the chosen perceptual setting, through final publication |
| `Loader` | Directory compilation followed by sequential, shuffled, and overlapped CUDA loading; this is the default mode |

For a bounded synthetic compilation profile:

```bash
./mmltk --test data-profile -- --mode Compile --encoding Jpeg \
  --test-dir /workspace/build/validation/data-profile-compile \
  --width 384 --height 384 --perceptual --mixed-geometry --shuffle-geometry \
  --num-images 256 --compile-workers 4 --warmup-runs 1 --repetitions 3
```

`--mixed-geometry` cycles 384×384, 640×480, 768×768, 1024×768, 2048×2048,
640×360, and 320×240 inputs. `--shuffle-geometry` uses seed 1729.
`--cpu-affinity` optionally fixes an eligible Linux CPU list inherited by the
production workers. A matching mixed-core mask does not guarantee matching
core-type distribution. Use the [read-only topology diagnostic](gpu-execution.md#read-only-capability-inspection)
to select a fixed CPU/core-type set and retain its SMT/frequency-policy facts
alongside paired measurements. Printed input dimensions and SHA-256 values let
paired runs establish identical encoded inputs. Synthetic Compile/Loader working
directories are removed afterward unless `--keep-artifacts` is set; use a
dedicated scratch directory.

Pixels/Resample can instead use `--input-manifest /workspace/PATH.txt` with one
JPEG/PNG path per nonempty line. Relative entries resolve beside the manifest.
Admission limits are 64 retained inputs and 256 MiB of encoded bytes;
Resample additionally caps retained decoded RGB at 512 MiB, checked from the
decoder's actual RGB extent for both JPEG and PNG before decoding. Per-worker
output destinations total at most 512 MiB. `--num-images` cycles those inputs for the
measured iteration. `cpu_profile` reports setup separately from work time,
images/second and logical source/output bytes/second, plus retained decoded
bytes and plan count. Those output rates are memory-store work, not disk or
network throughput.

Pipeline accepts 256–1,024 images, square output, at most 64 MiB of unique
synthetic encoded inputs and 1 GiB of logical cycled input, and a checked
staging/output cap of 1–2,048 MiB (default 2,048).
`--input-storage Mapped|Pooled` selects encoded-input custody.
`--task-records 0` uses production record sizing; 1–1,024 explicitly bounds
the record bank. Encoded-input hashes are printed separately; `pipeline_profile`
JSON includes output hashes, native-fixture annotation hashes when applicable,
setup, production, and finalization including sync. A selected sync event
additionally separates sync duration. Output is verified after timing;
`--keep-artifacts` retains the latest `pipeline-last.bin` under `--test-dir`.

```bash
./mmltk --test data-profile -- --mode Pipeline --encoding Jpeg \
  --test-dir /workspace/build/validation/data-profile-pipeline \
  --width 384 --height 384 --perceptual --mixed-geometry --shuffle-geometry \
  --num-images 256 --compile-workers 4 --input-storage Mapped \
  --warmup-runs 1 --repetitions 3
```

Pipeline's focused causal variants reuse production owners:

- `--input-storage Archive` accepts 128–256 members in a generated gzip archive
  bounded to 64 MiB. It checks exact returned bytes and physical resource
  retirement, reports `archive_profile`, and does not run image conversion or
  publish a compiled split. `--archive-pressure None|Arena|Bytes|Exclusive`
  selects bounded admission pressure; non-None requires Archive input.
- `--annotations Ready|Gather|DeferredClean|DeferredRecovery` selects ordinary
  ready labels, normalized gather, unchanged native finalization, or deferred
  recovery. Non-Ready variants require Mapped/Pooled input and at least 256
  images. Native/gather preparation precedes image publication, so these fixtures
  establish work counts and custody, not full-recipe overlap.
- `--completion-gaps` records bounded image-completion intervals only when
  `profile.pipeline.completed` is selected. These traced intervals are not
  UI frame times.

For selected causal evidence, add `--trace-file /workspace/PATH.jsonl` and repeat
`--trace-prefix`, for example `compile.execution.retired`,
`benchmark.pipeline.retired`, or `benchmark.split_sync.completed`. Other useful
aggregates are `benchmark.archive.completed`, `profile.pipeline.completed`,
and `profile.resize.completed`; [logging](logging.md#benchmark-compilation-traces)
defines their fields and collection demands. Setup, warmups, measured samples,
trace policy, hashes, affinity, and output checks all belong in a comparison.

Coconut mode requires `--cache-dir` and square target dimensions. It uses the
complete recipe: `--num-images` does not limit its population. Each warmup or
repetition is another complete compilation and can acquire/repair missing cache
sources. Its output remains under `--test-dir/compiled`. An explicitly requested
single production measurement therefore uses zero warmups and one repetition:

```bash
./mmltk --test data-profile -- --mode Coconut \
  --cache-dir /workspace/.cache/benchmark-dataset/v1 \
  --test-dir /workspace/build/validation/data-profile-coconut \
  --width 384 --height 384 --perceptual --compile-workers 24 \
  --warmup-runs 0 --repetitions 1
```

The example cache path is the default; supply the selected retained cache's
actual container path. Coconut prints phase changes and at most one ordinary
progress observation every five seconds, including canonical
`phase_completed`/`phase_total`, independent tracks, and JSON-escaped activity.
During Finalizing those quantities report split sealing. Final
`coconut_profile` counts come from the published manifest; output bytes are
logical compiled lengths, not physical disk allocation or device throughput.

Tracing is explicit via `--trace-file`; repeat `--trace-prefix` to collect
selected event prefixes. A prefix requires a trace file. Selected aggregates
still incur their own collection and delivery costs; omit the file option for
untraced throughput comparisons. [Trace fields and query statistics](logging.md#benchmark-compilation-traces)
separate CPU time, worker wall-time sums, and elapsed time. Controlled fixtures
remain the routine compiler checks; full-cache acquisition and production-sized
Coconut profiles are separate opt-in work.

### Replacing an active test run

A valid new `./mmltk --test all` first stops earlier test runs owned by this
checkout. It does this before waiting
for build/cache mutation locks. A short admission lock protects registration
and replacement; it is released before the new suite runs. Registrations under
the repository cache's `locks/test-run-*.owner` cover tooling suites and gaps
between containers. Container labels and registrations identify the owner by
PID and process-start identity, avoiding an unrelated process that reused a PID.

Replacement requests graceful wrapper shutdown and stops repository-labeled
test containers, then uses bounded waits and forced cleanup when needed. It
verifies retirement before admitting the new run. If owners or containers
cannot be retired, or enumeration/verification fails, the new run is not
admitted. Normal exit removes the run's registration. Other repositories,
non-test containers, and unrelated processes are outside this replacement scope.

Focused suite names preserve active tests. An `all` invocation still replaces
earlier runs when it carries `--executable` or runner filters; use the owning
focused suite when replacement is unwanted. Test help/list routes neither
register nor cancel a run. Use [process snapshots](commands.md#process-snapshots)
for activity and [wrapper transcripts](logging.md#wrapper-build-test-and-tidy-transcripts)
for command status.

## Selection, environment, deadlines, and debugging

Put test-runner arguments after `--`:

```bash
./mmltk --test core -- --list-tests
./mmltk --test rfdetr -- '~[optin]'
./mmltk --test browser-app -- presentation
./mmltk --test browser-app -- --js-test-name-pattern 'probe'
./mmltk --test browser-app -- --rust-package mmltk-browser-app view::workflow::gpu::tests
./mmltk --test browser-app -- --rust-package iced_plot --doc
./mmltk --test log-query-tool -- FileQueryTests.test_training_failure_is_an_explicit_triage_anchor
./mmltk --test log-query-tool -- --list-tests
./mmltk --test headless-compositor-tool -- --list-tests
./mmltk --test headless-compositor-tool -- test_normal_completion_and_command_status
./mmltk --test application-systems --executable mmltk_frameworks_gpu_tests \
  --env MMLTK_GDR_TEST_DEVICE=0 -- '[gdr][hardware]'
./mmltk --test all --executable mmltk_backend_imaging_explore_tests
./mmltk --test all --executable mmltk_backend_imaging_upscale_tests -- '[capture],[probe]'
```

For several Catch case names, pass one quoted comma-separated union filter,
for example `-- 'first case name,second case name'`. Separate positional names
do not express that union. An unmatched selection or **No tests ran** is failed
selection evidence, not a passing run; [log parsing](logging.md#catch-selection-and-terminal-evidence)
exposes both under `--errors`.

| Option | Behavior |
| --- | --- |
| `--executable TARGET` | Select one target owned by the suite |
| `--config release` or `--config dev` | Select the supported native graph |
| `--env NAME` or `--env NAME=VALUE` | Forward a native-test environment variable; repeatable |
| `--with-upstream` | With `all` or `rfdetr`, explicitly prepare upstream references and the historical session; full references can exceed 1 TiB |
| `--with-upstream=encoder-pretraining` | With `all` or `rfdetr`, prepare only encoder evidence unless its explicit directory is already supplied; mutually exclusive with bare `--with-upstream` |
| `--gdb` | Run one selected native executable in containerized GDB |
| `--gdb-command COMMAND` | Add an ordered debugger command; also enables GDB |
| `--headless-compositor` | Use private NVIDIA Weston with `workspace-wayland` |

For example:

```bash
./mmltk --test core --executable mmltk_common_system_tests --config dev \
  --gdb-command run --gdb-command bt
```

Noninteractive GDB uses batch mode; without supplied commands it runs the
executable and prints a backtrace. Native Catch2 runs have no wrapper-imposed
whole-executable or whole-suite timeout. `MMLTK_TEST_TIMEOUT_SECONDS`
is no longer a supported timeout control. Standalone GPU diagnostics have
their own bounded execution described below.
For current activity during a quiet command, use the read-only
[process snapshot](commands.md#process-snapshots); it does not interrupt the
running build or test.

Fixtures retain bounded startup, entered-boundary, progress, operation, and
shutdown waits. The packaged Wayland harness currently uses these deadlines:

| Boundary | Deadline |
| --- | --- |
| Browser startup | 20 seconds |
| Ordinary interaction progress | 6 seconds |
| Native work progress | 15 seconds |
| Screen workflow center-crop and ONNX/TensorRT preparation stages | 10 minutes |
| Optional desktop monitor chooser | 120 seconds |
| Failure settlement | 5 seconds |
| Application shutdown | 15 seconds |

Only actual progress in the relevant phase renews its deadline. A timeout is
a failure, never successful EOF or inferred completion. Source constants and
phase selection live in
[wayland/session.cpp](../src/acceptance/tests/wayland/session.cpp).
Compositor startup and process-group teardown have their own bounded waits in
[headless Wayland](headless-wayland.md).

`workspace-wayland` requires the packaged Release graph; GDB additionally requires
`--headless-compositor`. The debugger wraps the acceptance executable inside the
private compositor session and returns its child result.
`browser-app` accepts Cargo test arguments after `--` and explicit `--env`
diagnostic variables, but does not support native executable or debugger options. Optional prefix selectors
must precede ordinary Cargo arguments:

| Browser selector | Behavior |
| --- | --- |
| No prefix | Run all JavaScript cases, then the ordinary Cargo selections; Cargo filters apply to both Rust invocations |
| `--js-test-name-pattern PATTERN` | Run only matching JavaScript cases |
| `--rust-package PACKAGE` | Omit JavaScript and select `mmltk-browser-app`, `iced_plot`, or `iced_aw` |

The two prefixes are mutually exclusive. `iced_aw` always retains its existing
`--lib --no-default-features --features number_input,selection_list` selection.
The JavaScript `probe` command selects matching Node cases. The
`iced_plot --doc` command selects that package's doctests.
[Browser test commands](../src/frontend/iced/CMakeLists.txt)
`headless-compositor` accepts a command after `--` and owns its runtime.
`log-query-tool` accepts one or more `Class.test_method` selectors after `--`;
with none it runs ordinary discovery. `-- --list-tests` lists its native cases;
the [tools ownership case](#native-tool-fixtures) has its explicit option.
`headless-compositor-tool` accepts one exact `test_name` or `--list-tests`
after `--`. Both reject native test options.
`cleanup-tool` accepts only `-- --test-name-pattern PATTERN` for filtering and
rejects native test options. The same regular expression goes to all four
cleanup fixture commands; each prints its selected count, including zero when
only another group matches.

## Native symbol and link diagnostics

```bash
./mmltk --diagnose-native-symbols --help
./mmltk --diagnose-native-symbols --match RgbImageResizer --limit 30 \
  .cache/cmake/release/src/backend/data/libmmltk_backend_data.a
./mmltk --diagnose-native-symbols --elf-layout .cache/firefox/obj-minimal-opt/dist/firefox/libxul.so
./mmltk --diagnose-native-link --help
./mmltk --diagnose-native-link mmltk
```

These standalone operations require the existing development image and a
running Docker daemon. Both have a 120-second deadline and use no GPU or
network; neither builds/pulls an image. Symbol inspection is read-only and uses
GCC's archive-aware `gcc-nm`. It accepts repository `.a`/`.o` paths or installed
artifacts below `/opt` in the development image, a regular
expression over symbol records, `--mangled` for linker names, and a bounded
`--limit` (default 200, range 1–10000). JSONL contains symbol records and a final
matched/emitted/exit-status summary.

Repeat `--address HEX` with exactly one repository or installed `/opt` ELF
artifact to resolve instruction addresses through `addr2line`. Values accept
hexadecimal digits with an optional `0x`; their count cannot exceed `--limit`.
This route emits one JSONL `owner: "native-symbols"`, `event: "address"` record
per result, with `artifact`, `address`, and the demangled location in `message`.
It does not emit the symbol-list summary. Use addresses in that artifact's
address space and retain the matching binary/debug information; unresolved
locations or symbols alone do not establish an implementation defect.

For a Firefox instruction in `libxul.so`, use `--elf-layout` on the stripped
library that ran. Its `elf-layout` JSONL record includes the load segments and
ELF notes. Starting with the recorded `instruction_mapping`, add the instruction's
offset from the mapping start to the mapping's file offset. Find the executable
load segment containing that file offset. Its ELF virtual address plus the
offset within the segment gives the address to pass to `--address` on the
matching `libxul.so.debug`. Compare build IDs when available. [Debug sidecar](build.md#release-builds) · [Firefox fault fields](logging.md#firefox-sigsegv-recovery)

The link diagnostic reads the existing `.cache/cmake/release` Ninja executable
rule, then repeats that direct GCC link into a unique
`build/diagnostics/native-link.*` directory. Use the generated executable output
name, such as `mmltk`, rather than its phony CMake alias. It saves
`command.json`, `link.map`, `link.d`, the diagnostic executable, and available
LTO intermediates. The checkout/build graph stays read-only; the packaged
executable is not replaced or run.

`--trace-symbol SYMBOL` is repeatable and takes mangled names.
`--linker-directory DIR` selects a repository-contained directory with
`ld.mold`. This performs real linking, so use it only in the permitted
validation/diagnosis stage. Sources:
[diagnose_native_symbols.cpp](../tools/diagnostics/diagnose_native_symbols.cpp) and
[diagnose_native_link.cpp](../tools/diagnostics/diagnose_native_link.cpp).

## Standalone CUDA/Vulkan diagnostic

```bash
./mmltk --test cuda-vulkan -- --help
./mmltk --test cuda-vulkan -- 894 512 2 2 1 2 0 0
./mmltk --test cuda-vulkan -- 894 512 2 2 1 2 1 0
./mmltk --test cuda-vulkan -- 894 512 2 2 1 2 2 0
./mmltk --test cuda-vulkan -- 894 512 2 2 1 2 1 1
./mmltk --test cuda-vulkan -- 894 512 2 2 1 2 2 1
```

The wrapper builds the small opt-in `mmltk_cuda_vulkan_interop` target in the
Release graph and runs it in the validation image, without starting Firefox
or a compositor. Even its program help uses this target-selection path.
It rejects `--env` and debugger options and has a 120-second execution deadline.
Arguments after `--` are positional:

| Position | Meaning and default |
| --- | --- |
| `width height` | Pixel extent, default `894 512`; each dimension is 1–4096 |
| `allocation-pairs transfers` | Two alternating images per pair and transfers per image, default `32 8`; each is 1–256 |
| `validation` | `0` off (default), `1` Vulkan validation |
| `context-mode` | `0` primary, `1` isolated, `2` separate producer/semaphore contexts (default) |
| `memory-owner` | `0` CUDA VMM (default), `1` Vulkan, `2` Vulkan dedicated |
| `process-mode` | `0` same process (default), `1` separate Vulkan/CUDA processes; requires owner `1` or `2` |

The five examples cover the three allocation owners and both Vulkan-owned
cross-process cases. A CUDA kernel writes every pixel before each timeline
handoff and comparison. Cross-process mode checks native retention after the
Vulkan exporter exits and after replacement. The source is
[cuda_vulkan_interop.cpp](../src/acceptance/diagnostics/cuda_vulkan_interop.cpp).
This establishes low-level interop behavior for the selected case; packaged
Wayland acceptance owns application input, draw custody, compositor behavior,
and rendered UI evidence.

For a focused standalone `.cpp` diagnostic outside that retained target:

```bash
./mmltk --diagnose-gpu-program ./probe.cpp
./mmltk --diagnose-gpu-program --torch ./probe.cpp
```

This wrapper capability compiles one C++26 source against the CUDA driver and
Vulkan using the existing development image, then runs it in the existing
Wayland validation image. `--torch` must precede the source path and adds the
pinned PyTorch headers, its C++ ABI definition, Torch/C10 CPU and CUDA libraries,
and the CUDA runtime. The wrapper queries that installed Torch package for its
location and ABI; it does not install a diagnostic dependency. Extra arguments
after the source go directly to the program.
Compilation and execution each have a 120-second deadline; neither starts a
compositor, builds/pulls images, nor uses the network. It writes its executable
under a printed unique `build/diagnostics/gpu-program.*` directory. Use this
only during the permitted validation stage; it is not the product build or a
replacement for the retained interop and application suites.

## Packaged Wayland acceptance

```bash
./mmltk --test workspace-wayland
./mmltk --test workspace-wayland --headless-compositor
./mmltk --test workspace-wayland --headless-compositor \
  -- 'workspace_wayland_retained,workspace_wayland_dpi'
./mmltk --test workspace-wayland --headless-compositor \
  --env WGPU_VALIDATION=1 --env WGPU_DEBUG=1 --env RUST_LOG=wgpu_hal=warn
```

Build the package with `./mmltk --build`. Visible runs mount host Wayland;
headless runs add private NVIDIA Weston with identical assertions. The
[wrapper](../tools/mmltk.cpp) checks required hardware entrypoint names before
running the selected comma-separated Catch union. The current
[scenario registrations](../src/acceptance/tests/wayland/scenarios.cpp) are below;
standalone evidence-audit cases also live in this executable.

| Entrypoint | Native host lifetimes / required behavior |
| --- | --- |
| `workspace_wayland_retained` | Direct and copy-preferred H2D sessions exercise Dataset disclosures/input, real Cancel/restart, capacity growth, integer typing/paste, cached/held-miss gallery/detail returns, Detail-open resize both orientations, augmentation retention, fractional/wrapped/partial rows, wide/tall layouts, native labels/semantics, light/dark copy, Annotate layout/long lists, FPS, rapid changes, SIGINT |
| `workspace_wayland_sparse` | One H2D: physical compiled slot IDs across holes, exact range editing, gallery/detail selection |
| `workspace_wayland_workflows` | Separate H2D lifetimes cover Train/Validate/Predict/Export, video Pause/Resume/EOF/Stop, export cancellation, resized-canvas recovery, [packaged clipboard access](#packaged-clipboard-access), keypoints with video-device Live and the [unattended screen profiles](#live-screen-capture). Screen DMA-BUF depends on hardware and scratch/Resume requires explicit encoder evidence. Each lifetime ends with SIGINT. |
| `workspace_wayland_dpi` | One H2D, scale 1.5: Dataset fixtures, theme/copy, rapid changes |
| `workspace_wayland_terminal` | Two H2D: real window close and abrupt peer loss after Annotation edit, completed draw, independent redraw |
| `workspace_wayland_probe_recovery` | Four H2D: startup-latched allocation/reset/begin/end probe failures, exact-content recovery, final pixels/semantics |
| `workspace_wayland_quiet` | Three H2D: blocked reads, completed gesture, and an injected Firefox SIGSEGV followed by rendered interaction in its replacement; diagnostics/reporting/probes inactive |
| `workspace_wayland_gdr` | One optional GDR lifetime; absent hardware explicitly skips |
| `workspace_wayland_performance` | [Packaged workload windows](#packaged-performance-comparisons) for shared memory, three DMA-BUF rates, matched dispatch and available camera hardware. |
| `workspace_wayland_screen_portal` | Hidden interactive case for a [visible desktop and real monitor consent](headless-wayland.md#live-monitor-consent) |

Compatible scenarios reuse browsers. Startup-latched settings and destructive
exits require separate lifetimes.
Window-close uses lifecycle diagnostics without probes. Quiet scenarios retain
real input pressure, typed control, settlement, and drawn readiness. The
acceptance driver allocates its set of pending callbacks on the first request
to wait for presentation. With reporting disabled, clicks waiting for a matching
draw and pressure gestures run without allocating that set. Closing the driver
settles each outstanding callback once. Reopening waits for its submitted Open
to settle and publish a new gallery frame before pointer selection.
[Input and callback cases](../src/frontend/iced/tests/integration_control.test.mjs)

The `live-screen` workflow settles two preference checkpoints before starting
capture. At each checkpoint the parent waits for the native restart acknowledgement
and reloads the same packaged page. Complementary TTD preference values survive each new component mount.
The driver observes card mode, operates both checkboxes and restores the defaults.
In `live-screen-masks`, trusted wheel input over the retained image checks native
zoom, explicit Fit, browser page scale and the delivered Ctrl flag. The inspector
also checks the nine compact TTD rows, the model title's hover and clipboard
content, and repeated Explore-to-Annotation transfers at two desktop widths.
The same case types a fractional Live rate and checks both saved integers. It
edits and restores the Explore column count, measures readiness with View options
open and closed, and scrolls the gallery with plain and Ctrl-wheel input.
Rendered evidence for these cases is retained under `build/validation/studio-redesign/`.

The recovery lifetime keeps one native host alive across two browser processes,
verifies their distinct identities and the bounded crash record, then requires
a healthy requested shutdown. The record must include the root's fault context,
sender identity for the injected signal, nonzero instruction address, a mapping
containing that address, and bounded memory mappings even with ordinary diagnostics disabled.
The desktop entrypoint fixtures exercise both the root map prefix and the
child's mapping-only form with an instruction beyond the first 64 KiB. They
check both ends of the mapping's half-open address range and the owner's
handling of missing, malformed, oversized, FIFO and symlink handoffs.
After a quiet-workflow deadline expires, the harness requests one bounded
frontend failure context through typed acceptance control; the scenario still
fails. This collects no continuous trace and cannot extend a passing deadline.

[WaylandSession](../src/acceptance/tests/wayland/session.h) owns process/fixtures,
artifact cursors, deadlines, and lifetime custody. Advancement requires typed
frontend settlement **and** independent native/browser evidence. Scenario entry
closes overlays, restores settings through ordinary messages, and settles before
reopening; physical allocation/claim/release history survives scenario-local resets.
Primary compilation owns a private destination; other lifetimes reuse fixtures.
Padding-sensitive retention selects Letterbox in the real Dataset radio;
workflow models keep default Stretch. Geometry evidence is specific to that choice.

| Harness owner | Responsibility |
| --- | --- |
| [session.cpp](../src/acceptance/tests/wayland/session.cpp) | Process/fixtures, advancement, deadlines, final drain |
| [artifact_cursor.h](../src/acceptance/tests/wayland/artifact_cursor.h) | Incremental extent reads, 16 KiB chunks, ≤64 KiB retained line; appends wait for notification |
| [native_audit.cpp](../src/acceptance/tests/wayland/native_audit.cpp) | Command/operation/input/product facts |
| [browser_audit.cpp](../src/acceptance/tests/wayland/browser_audit.cpp) | Interaction, displayed geometry, rendered UI |
| [surface_audit.cpp](../src/acceptance/tests/wayland/surface_audit.cpp) | Allocation/acquisition/draw/settlement ledger |
| [pixel_audit.cpp](../src/acceptance/tests/wayland/pixel_audit.cpp) | Independent native/browser pixel joins |
| [screen_audit.cpp](../src/acceptance/tests/wayland/screen_audit.cpp) | Portal closure, negotiated transport, source ticks and usable GPU inputs, provider calls and their exact crops, and receiver publications joined to sampled draws |

[audit](../src/acceptance/tests/wayland/audits.test.cpp) and [cursor](../src/acceptance/tests/wayland/artifact_cursor.test.cpp)
cases exercise these owners. Malformed native JSON, overflow, truncation, or
incomplete final records fail. Probe reconciliation uses ordered generation/frame
ranges and matching slot identity before geometry scan; evidence ordinals,
predecessor/suffix rules, independent drains, and late conflicts remain binding.

The [Rust driver](../src/frontend/iced/src/integration_control.rs) separates
lifecycle, retained, annotation_product, workflows, and Dataset presentation;
reporting is effect-only. It uses [native model/video inputs](../src/acceptance/tests/workflow_wayland_inputs.cpp),
ordinary actions/viewers, sibling CLI, and product systems:

| Behavior | Required independent observations |
| --- | --- |
| Train / GPU cards | Real startup/resize, typed terminals and chart pixels. [Train and scheduled validation bar captures](logging.md#rendered-ui-acceptance-evidence) match the native pass, source, counts and measured fill across live, saved-chart, dark and narrow layouts. Hidden-tab metric sequences and [admitted generation/device/rank](logging.md#workflow-gpu-evidence) cover pre-progress cancellation and Output/GPU layouts. |
| Scratch / Resume | With explicit encoder evidence: rendered checkbox and Custom/Resume availability before/after toggles, canonical encoder preparation/provenance, fresh native training and bounded Stop, original source removal, saved-session inspection and successful source-independent Resume |
| Validation | Detail opens during capture and survives successful settlement; closing returns six same-generation samples without reevaluation; canvas may lag metrics. All saved PNGs verified |
| Confidence / captions | Exact `0.437`, invalid/blank retention, inert arrows/wheel, settled `0→1→0`; [pixel oracle](logging.md#rendered-ui-acceptance-evidence) retains raw detections/clean identity/evaluation generation. Groundtruth/Detections below preview, 20 px spacing, narrow wrap, Advanced text. Seven atlas/detail caption cases cycle GT/Det; actual glyphs and Det-over-GT pixels required |
| Workflow fixture | Real six-query detector calibrated against selected proposals to overlap captions; Validation FP32 matches calibration, Train still updates actual model. Native completion/caption cache alone proves no drawing |
| Predict / outputs | Saving-control state, compiled/image samples, completed video, playable cancelled partial; disabled media/report leaves only empty `.mmltk-run-claim` with unchanged processing. [Failure records](logging.md#prediction-media-acceptance) distinguish invalid from missing evidence; native media tests own timestamps/audio/write faults/shortfall/crash-prefix recovery |
| Explore return / layout | Direct Validate→Explore with paired ready-tile pixels. The run pages place Output above GPU on the right. Live places Inspector tools first on the right and GPU in setup. Rendered bounds check primary-action placement, Train augmentation groups and Predict saving controls. |
| Charts | Populated chart tiles reflow into measured rows or columns while the selector stays open. Expansion, paging, grid wheel routing, pan, legend state and sparse curve pixels exercise the dashboard at its selected aspect. |
| Gallery | Measured N/N+1/N rows, forward/reverse demand, exact cached cells, held visible miss, known pending selection/hover, drawn compiled identity before/after release. Native controlled fixtures separately establish disk/GPU priority |
| Detail resize | Repeated layout changes each orientation while retaining gallery measurements; ordinary close requires reconciled viewport, paired atlas draw, ready/new lower rows. Temporary inline canvas sizes invoke normal observer and are restored |
| Retained semantics | Exact original/derived detail draws and overlay labels; holds initial automatic Basic during original stages, then releases and uses ordinary derived actions. Square/wide/tall retain automatic Basic |
| Integers | Five Explore controls: min/max instances, seed, first/last compiled index. Spinner edges, wheel suppression, invalid unsigned text, native persistence/restoration; seed typing/paste uses exact value above `2^53`. Digits advance across render frames; rapid resize does not repeat audit |
| Annotate | Wide and narrow editor layout, timeline below the canvas, and independently reachable final entries in the 32-row object and class lists. Changing drawing tools preserves the canvas bounds. Gestures retain full-image and visible-region geometry. |
| Status | Real overlay, bounded fixture notices: add/update/dismiss/overflow, long wrapping/selection/exact Copy, hover/Escape/reentry, keyboard/touch, themes/narrow/modal, shortcut isolation, pulse/reduced motion, hidden quietness. [Records](logging.md#rendered-ui-acceptance-evidence) join identity; fixtures are not native failures. Rust covers rendered right-click Copy/Select All and menu dismissal, reconnect/dedup/ack/stale delivery/clipboard |

The `live-screen-masks` profile also requests native window widths of 1019,
1020, 1500, 1920 and 2560 CSS pixels and the monitor's available width at scale
one. It checks column proportions against the measured viewport, including
when the compositor limits a request. At 1020 and 1500 it captures all seven
workflow pages. The harness scrolls each ordinary page to the top before
capture. Explore keeps its independent pane positions. Train, Validate and
Export show the fixture checkpoint
`model-0-epoch-0-ema-a826dda1bd854567e7e85c6ee858c182.pt` for inspecting
long titles. Separate Explore captures show the open dataset after the
nested-list and persisted-order checks. A short Settings window exercises its
fixed footer.

The `workflows` profile checks chart rows and columns with populated history
at increased UI scale. Both profiles write inspector snapshots under
`build/validation/ui-redesign/`. For example, `navigation.train-1020.png`
shows Train at the smaller navigation capture width. [Packaged session checks](../src/acceptance/tests/wayland/session.cpp) · [Workflow fixture](../src/acceptance/tests/workflow_wayland_inputs.cpp) · [Working with snapshots](gui-inspection.md)

The [keypoint driver](../src/frontend/iced/src/integration_control/workflows/keypoints.rs)
also exercises dataset compilation, named-joint Explore/Annotate edits and saved
imports, training/validation OKS, ONNX export, Predict, and Upscale. Its Explore
export first requires masks and skeletons on the same object and checks the
empty result. Clearing Masks produces a published Directory dataset.

The same driver exercises optional deployment controls on Train, Validate,
Predict and Live, including mixed calibration source edits and the precision
reported for installed artifacts. The opt-in scratch/Resume case checks both
FP16 deployment files on the resumed selection and recovers the same outcome
when opening saved results. [Scratch/Resume driver](../src/frontend/iced/src/integration_control/workflows/scratch.rs)

For Live, the driver selects **Video**, clicks **Refresh devices**, waits
for a newer completed inventory, selects the named fixture camera and checks
the saved path before Start. It uses the same selection on restart. A
confidence-filtered image retains its objects in Annotation. A model with no
foreground output slots produces an empty editable document. The driver checks
raw and analyzed frames, model failure followed by fresh raw frames, replacement
models, and clean or upscaled imports. Pixel checks require the current drawn
frame, document epoch and scene revision. The driver waits for settings and model
admission before each dependent operation. Run the case with the `keypoints`
section filter. The same [Live review driver](../src/frontend/iced/src/integration_control/workflows/live_review.rs)
exercises class thresholds, drawn rectangles, clean-color sampling, connected
seeds, held frames, automatic/kept samples and reviewed mask edits on the
camera and the mask-monitor profile. The native
[artifact check](../src/acceptance/tests/wayland/session.cpp) opens the resulting
Directory segments and checks their files and sample provenance.

```bash
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c keypoints
```

Every row in the [model catalog](../src/backend/models/rfdetr/contract/preset_catalog.h)
is prepared and operated: detection/segmentation models predict, and the keypoint
model trains. The native/browser audits join model and operation generations,
resolution, actual GPU execution, and completion. The final training audit
resolves the selected output/checkpoint inside the fixture root, matches the
persisted output directory and run ID, and checks `run.json`, canonical original
weights, dataset/query admission, and the completed checkpoint's topology and
class/joint layout. UI completion alone is insufficient; the
[artifact verifier](../src/acceptance/tests/workflow_wayland_inputs.cpp) owns these
checks. [Diagnostic records](logging.md#rendered-ui-acceptance-evidence) retain
the corresponding paths and identities.

The optional [scratch driver](../src/frontend/iced/src/integration_control/workflows/scratch.rs)
uses the same ordinary controls. Native verification checks saved configuration,
class layout, initialization, provenance and cleared launch paths independently
of frontend completion. The [encoder fixture](#shared-fixtures-and-evidence)
admits all original assets before running; missing environment alone skips,
while an explicitly empty, missing or invalid path fails. No Wayland route
generates references or downloads an evidence fixture.

The [physical ledger](logging.md#physical-presentation-evidence) requires inventories,
exact transfers/acquisitions, mode-specific settlement, encoded/submitted draws,
final release, and pixels; exact draw IDs permit out-of-order callbacks. Capacity
retry delivers arena availability before a held completion receipt. A typed
undersized-candidate hold proves completed fallback before candidate release.
Empty notice consumption waits for paired zero-match atlas draw; submission and
settlement remain separately required. FPS combines real submissions and async
canvas read, not numerical performance claims.

Independent card/frame probes, clipped atlas patches, Annotation geometry/background,
and [Vulkan output](logging.md#vulkan-diagnostics-and-descriptor-provenance) complement
custody. Window-close and intentional loss have distinct terminals; exit alone
proves neither balanced destruction nor GPU completion. [Headless operation](headless-wayland.md)
owns compositor limits; [logging](logging.md#delivery-and-acceptance-ownership)
owns delivery/artifact families. Query one captured lifetime at a time.

### Packaged performance comparisons

The [packaged case](../src/acceptance/tests/wayland/scenarios.cpp) covers
shared memory and private DMA-BUF at `60000/1001` and `120/1`. The default
suite also exercises `240/1` when supported. Only a lower granted rate with
otherwise matching DMA-BUF mode before preview admission can mark that
optional comparison unavailable. Explicit requests and failures after
admission remain required checks. Camera USB windows join request completion
or userspace reap and assembly to independent source arrivals and GPU-ready
samples. Uncorrelated UVC producer time stays unknown. V4L2 and PipeWire
still require source timestamps.
Analysis uses twenty completed warmup operations and three 60-second
windows. Other short interaction windows default to 1.1 seconds. For a
focused retry use
`./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_performance`.
See [throughput and timing](gpu-dma.md#throughput-targets) for independent
transfer, analysis and display populations and matched dispatch at both
resolutions.

The ordinary suites check the supported camera inventory. Only positively
identified physical absence or an authoritative missing HDMI signal can
use the alternative of passing NVMe and production capture-path GPU
assembly, bounds, lifecycle and failure checks. Retain the exact evidence
and leave physical USB timing unmeasured and camera admission unqualified.
Permission, missing observation, unsupported mode or capacity, active
failure and failed restoration remain failures. Continue the independent
desktop, control and functional cases.

For five paired runs with five-second windows, set `BASELINE` to the full
local runtime image ID (`sha256:` and 64 hexadecimal digits). The candidate
comes from `MMLTK_IMAGE` or the default package. Package comparisons need
distinct IDs. For a method or camera comparison use the **same image** to
isolate the requested change. Omit case filters and debugger options.

```bash
./mmltk --test workspace-wayland --headless-compositor --compare-runtime "$BASELINE"
MMLTK_IMAGE="$BASELINE" ./mmltk --test workspace-wayland --headless-compositor \
  --compare-runtime "$BASELINE" --compare-rfdetr-selection=1
```

| Selection | Baseline and candidate |
| --- | --- |
| No additional option | Private shared-memory screen on the two packages |
| `--env MMLTK_WAYLAND_SCREEN_DMA_RATE=60000/1001`, `120/1` or `240/1` | One private DMA-BUF monitor rate. Verify the negotiated geometry, rate, SPA format, planes, modifier and actual copy route. |
| `--compare-rfdetr-selection=1` or `=3` | StableSort and Bounded on the same ordered crops. The wrapper owns the method, crop count and result path. Check `executed_selection` and `selection_reference` for actual operation, provider, artifact, precision, score shape, heads and capacity. |
| `--env MMLTK_LIVE_CAMERA_PATH=/dev/video0 --capture-rt` | Ordinary V4L2 baseline and isolated V4L2 candidate. Compare dequeue-to-ingress acquisition counts, tails, maximum and delivery-period misses. |
| `--env MMLTK_LIVE_CAMERA_PATH=/dev/video0 --capture-usb=ROUTE` | Isolated V4L2 and the selected supervised USB route. Both require the same physical device, workload, reservation, effective IRQ routing and policy, with route-specific workers and storage. |

Use the actual camera path and read [host effects and admission](commands.md#supervised-camera-capture)
first. The wrapper runs the read-only USB diagnostic before each camera role.
Do not combine camera and private DMA-BUF inputs, or isolated capture and
selector comparisons. Use `--env MMLTK_WAYLAND_MODEL=/workspace/checkpoints/model.pt`
for a compatible existing checkpoint. Otherwise the fixture prepares the
shared model under the comparison directory.

The [harness](../src/acceptance/tests/wayland/session.cpp) separates cold
navigation and model readiness from static, preview, uninstrumented analysis
control, instrumented analysis, held, stopped and stopped-with-meter windows.
It verifies advancing analysis, stable negotiated inputs, actual submitted
canvas draws, retained image identity and trusted interaction. A separate
direct USB check withholds control traffic and verifies frame and canvas
progress through disconnection and reconnection. That check contributes no
timing samples to the paired windows.

Each invocation creates `build/validation/capture-performance-<pid>/`.
Keep `comparison.json`, `N-baseline.json`, `N-candidate.json`, available
`.json.log` transcripts and the model together. The first role alternates
by pair, starting with the baseline. Each qualified pair records its fixture
SHA-256 and `candidate_minus_baseline`. `paired_spread` summarizes available
paired differences by count, minimum, median and maximum. A median of paired
quantile differences differs from a pooled quantile or a confidence interval.

To continue **one to four qualified pairs**, repeat the same baseline,
treatment options, model path and environment and add
`--resume-comparison "$PRIOR"`, where `PRIOR` is that directory under this
checkout's `build/validation/`. Resume uses the original immutable application
and validation image IDs, copies completed pairs and raw reports to a fresh
directory, and resumes the original alternating order. Keep the old images
locally available. Check each pair's fixture hash if the harness has changed.
Incomplete roles do not count toward the five pairs.

| `comparison.json` status | Meaning |
| --- | --- |
| `incomplete` | Work is in progress or was interrupted. Inspect `current_run` and the retained pairs. |
| `complete` (0) | Five qualified pairs. The direction and size of each effect still need interpretation. |
| `failed` (normally 1) | Operational failure, malformed evidence or failed restoration. Retain the command transcript and any underlying exit status. |
| `unavailable` (2) | Required capability or observation absent. Examples include an older package without the workspace inspector endpoint and a supervisor refusing host admission (77). |
| `ineligible` (3) | Incompatible measured conditions, unsupported comparison or unequal clock quality. |

Use [matched observations](../tools/runtime/capture_comparison.cpp) at the
reported clock quality. The first displayed product of each distinct forward
can be joined to its own arrival and, independently, its source timestamp.
Check unmatched and ambiguous commits, overflow, incomplete frames and
display coverage. Keep estimated and confirmed display clocks separate. Missing
confirmed endpoints cannot be recovered from producer cadence or canvas FPS.
The older Studio package lacks the workspace observation endpoint, so it
provides no historical screen timing comparison. See [Live timing](gpu-execution.md#live-timing)
and [native profiles](#rf-detr-inference-profiles) for the separate boundaries.

### Live camera capture

The ordinary media Live suite covers BGR preference, NV12 fallback, persistent pinned
USERPTR addresses, real-time capture policy, padded plane strides and GPU BGR
conversion. Delayed GPU readers exercise host upload retirement independently
of conversion and display. Telemetry checks cover 15-completion windows,
missing source timestamps, distinct physical inputs, producer commit and
separate consumer drops. The same `[live][telemetry]` selection checks direct
Wayland timestamps, estimated raw-clock translation and unavailable timestamps
after invalid or ambiguous clock reads. Cadence cases cover exact fractional rates and live caps.
Camera crop cases compare BGR and padded NV12 crops against their full-frame
GPU pixels, including odd origins and extents, while checking pinned USERPTR
reuse, one stream start, model reuse, Cancel and Undo. The rendered keypoints
workflow opens the camera's centered editor, applies and changes its region,
recenters it, undoes the change, and cancels an edit.

For an idle hardware camera advertising 1920 × 1080 BGR at 120 fps:

```bash
./mmltk --test application-systems --executable mmltk_backend_media_live_tests -- '[live][telemetry]'
./mmltk --test headless-compositor -- /usr/bin/env MMLTK_LIVE_CAMERA_PATH=/dev/video0 \
  /workspace/.cache/cmake/release/mmltk_backend_media_live_tests \
  'Live hardware camera delivers 1080p120 BGR through restart'
```

This opt-in case configures the selected device, requires a completed GPU frame
and the accepted mode, then repeats after Stop. Add `--capture-rt` before
`--` on the headless command to exercise supervised restart. Review
[host settings](commands.md#supervised-camera-capture) first. Supervisor exit
77 before execution leaves restart unverified. The case checks negotiation
and lifetime. Ordinary test selection does not open physical cameras.

For USB comparisons, inspect request backing, writer placement and driver
restoration. `subframe_overlap` counts matched writes submitted before the
final request separately from physically completed writes before that
request. A positive submission count alone cannot prove physical overlap.
Zero positive observations with a valid denominator means measured absence
of overlap. Missing observations are unavailable. The ordinary V4L2 case
does not qualify isolated capture or any direct USB transport.

### Live screen capture

The required unattended screen checks run the packaged client against a private
session bus, ScreenCast portal and patterned PipeWire monitor. Use the workflow
case to exercise the full group. For a focused retry, select one Catch section
per invocation.

```bash
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c live-screen
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c live-screen-masks
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c live-screen-dma
```

| Profile | What the harness verifies |
| --- | --- |
| `live-screen` | Shared-memory and DMA-BUF capture at high DPI. Actual canvas samples verify fitted preview, handles, shade, move/resize, Center, typed dimensions, Reset, Apply, Undo, Cancel, source resize and navigation. The same session exercises Native, ONNX and TensorRT on paired crops, source-controlled and half-rate negotiation, and incoming frames during preparation. Stop followed by Start must close the first session and draw fresh preview and analyzed pixels from the second. Stop retains the crop for raw and upscaled Annotation draws. The mounted TTD controls save and restore their browser-local choices. The native three-crop stage requires observed source, detector, product and compositor timing, a displayed sample from its admitted model generation, and a matched display backlog. After Stop, an ordinary TTD click must produce a matched physical presentation and then allow the retained canvas to quiesce. |
| `live-screen-masks` | A patterned source and known masks produce independently predictable overlay pixels. The profile also holds an analyzed frame, exercises policy and sample review, publishes training segments and verifies clean pixels when Masks is turned off. |
| `live-screen-permission` | Stop while the desktop holds its Start response closes the pending request and session before a frame is published. |
| `live-screen-dma` | A GPU producer on the CUDA device's DRM render node renders a 2560 × 1440 XRGB8888 monitor into reusable GBM allocations. It selects a renderable modifier supported by both EGL displays and exports the actual planes. Missing producer capabilities are recorded as skips. A running measurement requires actual DMA-BUF ingress. |

The inspector verifies trusted plain and Ctrl-wheel delivery and unchanged
browser scale within each action batch. The retained Live image keeps its
source identity while plain wheel preserves its pixels, Ctrl-wheel zooms it
and Fit restores the baseline. The gallery scroll case measures actual travel
with one column in a short window. At 1020 and 1500 pixels, the driver selects
the visible interior of a drawn slot and matches its dataset and compiled
index to the detail viewer. At 1500 it also waits for the completed Basic
upscale. It then checks the new Annotation document, changes between Box
and Select, and compares the canvas bounds.

The full screen fixture selects the second crop, removes all three through
the mounted strip, inspects the empty editor, adds one crop and applies it.
The driver checks the native single region, committed bounds and previous
ordered layout, then uses Undo and reopens the restored three-crop draft.

The full workflow samples a changing producer-sequence marker from the rendered
canvas, waits through buffer reuse, and checks it again before and after restart.
The audit checks one monitor selection per private session. It joins each
sampled draw to its settled graphics submission, physical input and applicable
model generation, and checks every recorded provider call against a processing
frame. The detection and mask fixtures also compare three sampled provider-input
pixels with the monitor pattern. Long-session audit fixtures exercise rotated
logs and delayed draw or transfer receipts beyond the in-memory history limit.
The separate desktop chooser case is opt-in.
[Capture fixture](../src/backend/media/capture/tests/support/screen_capture_fixture.cpp) · [Rendered workflow](../src/frontend/iced/src/integration_control/workflows/live_screen.rs) · [Screen evidence](logging.md#live-screen-capture-evidence) · [Desktop consent](headless-wayland.md#live-monitor-consent)

#### Continuous DMA-BUF capture

At each fixed producer rate, `60000/1001` and `120/1` frames/s, the DMA-BUF case
measures five windows in order. They cover the fitted full-monitor preview,
the centered 640 × 640 crop without analysis, then that crop with Native, ONNX
and TensorRT running. The producer timestamps the completed sequence marker
before queueing each buffer. The capture interval ends when Live publishes the
settled, usable GPU ingress slot. Each window compares that interval with one
nominal source period and checks the age of the newest usable input at the
next actual tick. The final frame closes the last interval. Replay still
checks that frame's physical identity if a subsequent crop edit reuses it.
[Producer clock](../src/backend/media/capture/tests/support/screen_producer.cpp) · [Window and provider checks](../src/acceptance/tests/wayland/screen_audit.cpp)

The one-period target applies to continuous capture. Initial storage setup
and the first EGL import of a producer allocation can exceed a source period.
Each model window pairs calls with their exact GPU input and engine installation.
A model can complete fewer calls than there are captured frames. Preparation,
inference and receiver publication have separate timings. The canvas checks
verify rendered output. Physical monitor scanout lies beyond these measurements,
and a desktop portal may leave the source clock or refresh rate unknown.
[Capture timing records](logging.md#live-screen-capture-evidence)

#### Focused native checks

The focused native suite covers portal cancellation, denial and loss,
renegotiation, malformed buffers, rotation/flip and negative stride,
stationary-monitor edits, fractional and unknown cadence, refused storage growth,
slow or failing inference, pending-input replacement, exact retained results
and outstanding GPU reads. Its native DMA-BUF case also reads a three-byte
sequence marker from the settled destination in full-monitor and cropped
transfers at both rates. It checks the pixels and production-to-settlement
time, and bounds the import count by the producer's allocation count. The
controller suite covers independent model settings, edit admission, Stop,
peer changes and retained products. Run these suites independently of
packaged rendering.

```bash
./mmltk --test application-systems --executable mmltk_backend_media_live_tests
./mmltk --test application-systems --executable mmltk_backend_media_live_tests -- 'Continuous DMA monitor transfer*'
./mmltk --test application-systems --executable mmltk_controller_live_tests
```

The same media executable has `[live][policy]` and `[live][collection]` cases
for full proposals, class meaning, retained evidence, storage pressure and
draining accepted writes. The shared GPU selection cases run with
`./mmltk --test rfdetr --executable mmltk_backend_imaging_raster_tests -- '[raster][assist]'`.
[Media cases](../src/backend/media/live/tests/live_output_lease.test.cpp) · [Raster cases](../src/backend/imaging/raster/tests/image_assist.test.cpp)

### Dataset presentation and lifecycle

[lifecycle.rs](../src/frontend/iced/src/integration_control/lifecycle.rs) clicks
both recipes/all three Coconut validation choices with native settlement,
visibility, disabled Browse behavior, and restoration. Actual ordinary/narrow
draws verify indentation, aligned descriptions, small recovery type, clip, and
label pixels; narrow uses 480 px canvas with normal horizontal page scroll.

Nested-choice opening/closing/reversal, manual split/Compile-size disclosures,
and non-Dataset Diagnostics exercise [shared transitions](gui-interaction.md#shared-form-expansion-and-dividers):
absolute viewport/scroll stability, outgoing-input rejection, drag-selected split
editing under both offsets, and held-checkbox offscreen release without mutation.
Settings and restored canvas must settle before navigation.

[dataset_presentation.rs](../src/frontend/iced/src/integration_control/dataset_presentation.rs)
renders production progress in 36 local cases: nine states × widths 224/360 ×
themes, repeated at DPI 1.5. Cases include unknown/grouped totals, cached/resumed
sources, shorter active updates, completed tracks while Syncing/Publishing,
cancellation request/Cancelled/Failed/Completed, and late post-settlement progress.
They never enter native model/work counts. Progress/divider pixels and complete
expected caption draws are required; clipped intermediate frames establish
reflow only.

Retained acceptance starts real Directory compilation, observes active work/all
three tracks, clicks Cancel, requires inactive Cancelled state without live rows,
then starts a fresh successful generation. Independent audits reconstruct exact
captions for **both** generations; fast completion cannot substitute. [Caption
policy](benchmark-datasets.md#reading-compilation-progress) owns Directory acquisition.

Both active generations require 480×900, 960×720, real fullscreen, and restored
window steps. Each joins current native revision, fresh Dataset root draw,
CSS/backing/configured/presented extents, full-root coverage, and zero pointer/
wheel/keydown events during resize. Native progress may stay unchanged during
Syncing; draw/presentation must advance. DOM fullscreen/request alone is
insufficient. [Resize records](logging.md#dataset-presentation-evidence) identify
unmet predicates without extending deadlines.

The asynchronous canvas probe exercises borrowed-input reuse, same-key supersession,
geometry restoration, owner replacement, and retired-callback drain; replacement
scratch/evidence must remain untouched. [Record definitions](logging.md#dataset-presentation-evidence)
separate draw/caption/pixel/custody. These cases acquire no benchmark release and
claim no production download throughput or full-release capacity.

### Packaged clipboard access

Packaged Firefox uses the same principal check for DOM reads/writes and parent
clipboard reads. It grants access to the browser system principal and the
content principal for the exact running application origin. The browser host
supplies that origin for each launch, including a replacement browser.
[Principal check](../third_party/firefox/dom/base/nsContentUtils.cpp) · [DOM clipboard](../third_party/firefox/dom/events/Clipboard.cpp) · [Parent clipboard](../third_party/firefox/widget/nsBaseClipboard.cpp)

```bash
./mmltk --test workspace-wayland --headless-compositor -- workspace_wayland_workflows -c status-clipboard
```

This profile launches with the integration flag unset and an unrelated
inherited origin. It provokes a real Explore failure, checks the compact
Status row and its source, then verifies the exact title, two newlines and
detail after mouse and keyboard Copy. It checks visible and accessible
pending, failed and successful feedback, retries, and pastes the final
text into an independent field. The integer paste case separately verifies
the value accepted by a rendered numeric field. [Clipboard scenario](../src/acceptance/tests/wayland/session.cpp)

## GUI behavior and evidence ownership

The native picker cases cover launch-root containment, paging, filters, hidden
entries, file/folder modes, overwrite, cancellation and selection settlement.
The Iced input cases exercise row navigation, in-flight edits, stale actions,
focus restoration and nested scroll. The optional scratch/Resume workflow
selects its output and model through the packaged picker.
[Native directory and service cases](../src/controller/services/tests/application_services.test.cpp) · [Iced input cases](../src/frontend/iced/src/app/surface_input_tests.rs) · [Scratch/Resume driver](../src/frontend/iced/src/integration_control/workflows/scratch.rs)

| Existing target | Evidence it owns |
| --- | --- |
| `mmltk_controller_annotation_tests` | Independent input/render progress, normalized-run hit testing, disk cleanup against scalar support, document/history/save behavior, immutable scene reuse, complete journal moves, packed upload reuse and allocation-local damage, stable target identity through Undo/Redo, retained input pressure, ordered command continuations, fractional raster boundaries, Original crop/aspect materialization, masks beyond boxes and present-empty masks, rejection, and cancellation |
| `mmltk_controller_services_tests` | Counter-read interruption/size/error policies, reflected named settings including complete Explore fields and label visibility, benchmark choices and preview-confidence defaults/repair/persistence, immutable CUDA inventory versus saved device IDs, independent optional-test settings, training command construction and bounded child failure causes, current-format saved history, bounded cursor reads, directory replacement/truncation, and output/resume admission |
| `mmltk_controller_data_compute_systems_tests` | Start/input admission including absent or incompatible optional test splits, selected-GPU admission and missing devices, TensorRT reinspection, captured NUMA placement, complete session/stream retirement and sealed unsafe custody, selected validation results and progressive/detail retention through settlement/refusal/retry, preview-confidence recomposition without another evaluation, compact RGB8 preview transfers/reuse and failure, incremental prediction, and video playback cancellation |
| `mmltk_controller_browser_tests` and `mmltk_frameworks_serialization_tests` | Reflected field/enum/schema and graphics ABI facts, nested/array metric projection fixtures, package fixtures, positional output versus named persistence, named-field lookup/error precedence, exact CBOR bytes and borrowed map keys, split owned/borrowed payloads, UTF-8 block/page tails, lossless compact input, and control receipts |
| `mmltk_frameworks_transport_tests` | Peer replacement, reconnect, output continuity, ring wrap, and transport custody |
| `mmltk_controller_explore_tests` | Explore domain admission, settings/filter persistence, thumbnail identity, viewport priority, augmentation refresh, staged replacement, cancellation, and failure |
| `mmltk_controller_upscale_tests` | Exact receiver copies, complete retained writes, semantic-only clean preservation, checked output geometry, paired source extent, retained derived results, once-only warm admission, provider readiness/fallback, activation, cancellation, and resource retirement |
| `mmltk_controller_live_tests` | Coalesced camera refresh and disconnection, GPU and path captured at Start, model preparation on that GPU, complete retained capture writes, held readers across a device change, receiver completion/failure, queued cancellation, settled snapshots and [screen edit and Stop admission](#live-screen-capture) |
| `mmltk_backend_media_live_tests` | Query-only camera discovery, capability and permission results, [screen capture, transfer and processing](#live-screen-capture), analysis products, composite leases and physical retirement |
| `mmltk_controller_visual_systems_tests` | First-start device selection, same-GPU runtime reuse, replacement and cancellation before the first frame, presentation protocol/custody, native gallery cache/priority/atlas integration, acceptance gates, and cross-system workspace behavior |
| `mmltk_frameworks_gpu_tests` | Independent raw-product/display storage, late workspace admission and availability wakes, Vulkan-owned CUDA import and backing lifetime, complete receiver/device transfers, sparse display coverage/coarsening/history recovery and scratch custody, acquisition/release/settlement, pressure, failure, and retirement |
| `mmltk_acceptance` | Compiled Explore integration, frozen export order across browsing and filters, clean offscreen PNGs and provenance, retained residency, projection, control-reader settlement, independent prepared/released artifacts, and bounded fatal reporting with disabled/uninitialized/failed sinks and broken pipes |
| `mmltk_entrypoints_cli_tests` and `mmltk_entrypoints_tools_tests` | Reflected CLI names/aliases/negation, canonical member presence and width-only square compilation, GPU selection for bounded streaming and training-option exclusivity, scalar/item/fixed-capacity error precedence and unchanged rejected destinations; CLI/ONNX fatal stderr, logging overrides and named file identities, and command exit behavior |
| `mmltk_common_concurrency_tests` | Borrowed cancellation, scoped stop-token bridging, pre-requested/concurrent cancellation, unwind, and source destruction policy |
| `mmltk_entrypoints_desktop_tests` and `mmltk_controller_firefox_process_tests` | Desktop startup/child failure status, exact launch OS errors, bounded SIGSEGV recovery/crash records with logging off, and quiet requested shutdown including stop during recovery |
| `mmltk_backend_imaging_explore_tests` | Rendered-card geometry, semantic planes, filtered padding fringes, exact two-sided copy evidence, and [Directory export round trips](../src/backend/imaging/explore/tests/explore_export.test.cpp) covering type combinations, empty results, cancellation and destination races |
| `mmltk_backend_imaging_annotation_tests` | Resolved-mask foreground support, tight bounds, empty masks, and HSV filtering against independent scalar expectations |
| `mmltk_backend_imaging_upscale_tests` | Exact Basic sharpening bytes and guards, bitwise neural tile preparation, tile stitching, ONNX capture/replay, explicit allocation-counter ownership, and separate independent raster-oracle cases |
| `mmltk_backend_imaging_resample_tests` | Independent CPU/CUDA perceptual values including fractional SIMD lanes/tails, AVIR float4/scalar comparisons and signed rounding boundaries, bitwise quantized planar projection and CUDA accumulator traversal, worker-local reuse, checked views, completion, and resource custody |
| `mmltk_backend_imaging_raster_tests` | Pitched BGR row orientation, exact RGB8/planar-float conversion with odd extents and pitch guards, inclusive detection-confidence filtering, overwrite painter order and independent blended/additive behavior, clipped flat-mask runs, native named captions, and owned PNG staging/publication/failure settlement |
| `mmltk_backend_media_video_tests` | Packaged encoder availability, odd geometry, variable timestamps, multiple audio tracks/dispositions, write/rename failures, cancelled partial settlement, and a decodable flushed MKV prefix after SIGKILL without a trailer |
| `browser-app` | Primary-action preparation, independent optional-test/output editing, generated scalar selection, bounded live/saved chart histories and gaps, camera/legend retention and plot picking cancellation, live progress availability, validation viewer and video-control admission, shared immediate mouse input and transport retention, typed state reduction, component/crop identity, retained gallery measurements and reconciliation, exact integer/filter reduction, shared layout/navigation, image metadata independent of logical snapshots, encoded/submitted draw custody, completed fallback through navigation, local labels, FPS submission counting, exact displayed gallery interaction, quiet failure receipts, and JavaScript probe/input/callback settlement |
| `workspace-wayland` | Real training/validation/prediction workflows and actual chart/progress/sample/preview pixels, confidence editing/pixel filtering, Validation group placement/wrapping, direct Validate-to-Explore atlas pixels, dashboard aspect/retention/wheel behavior, packaged integer typing/paste and spinner/wheel policy, Detail-open resize returns, shared Annotate layout and long-list reachability, retained sessions, native-source/browser-arena identity, negotiated direct/copy draws, recovery, and shutdown |

RF-DETR backend evidence is separately owned by the core evaluator/matcher/class
layout cases, training checkpoint/continuation/EMA/telemetry and native image-count
cases, inference session/JSON cases, and ML CUDA readback/context cases selected
by `--test rfdetr`.
`mmltk_backend_data_tests` owns compilation, loading, acquisition, and exact
compiled-catalog cases; `--test core` also selects the separate resampling
target above. These checks cover functional values, boundaries, failure, and
custody; they do not substitute for the real rendered workflow case.

The data/compute target additionally owns the captured validation sample payload,
required PNG failures with retained metrics, independent export combinations,
prediction subset/reservoir selection, unchanged inference coverage, shortfall,
failed replacement preservation and browser-independent saved composition.
The service target owns exclusive run claims, numbered-directory races and
the separation between current selections and admitted output facts.

The data cases also cover locally scheduled batch capacity, empty shards,
categorical RLE sampling, parser scratch reuse, both resize modes, authoritative
fractional boxes, source metadata/order/duplicates, present-empty masks, v12
indexed extents, sample-local run offsets, inactive physical slots, measured
label maxima and older-format rejection. Compiled inference cases check a
100-image read followed by a three-image tail under a 103-image limit, ordered
delivery, configured prefetch depth and backend-imposed batch sizes.
[Prediction and validation cases](../src/backend/models/rfdetr/inference/tests/prediction_session.test.cpp)

RF-DETR core
cases cover full physical-slot ranking, post-selection class filtering,
query/mask alignment, focal-alpha assignment,
crowd matching/ignore precedence, original-area ranges, per-category maxDets,
and inclusive COCO thresholds. Training and inference cases exercise shared
normalization and the separate candidate/evaluation budgets. These are focused
numerical and integration checks, not a full COCO accuracy or external parity
run; [compiled-mask limits](rfdetr-workflows.md#evaluation-metrics-and-retained-samples)
still apply.

RF-DETR core cases also compare packed-mask encoding with scalar runs and
exception-time state, retained evaluation prefixes with complete ordering, and
compact matcher matrices with independent CUDA pair values and target lookup
ranges. Inference cases cover packed-readback budget/fallback decisions,
odd-byte strides, retained device/pinned capacity, and CLI image identity.
Export cases retain deterministic dependency ordering and cycle rejection;
ML layer cases check fully overwritten deformable-attention output and its
existing gradients. The common I/O cases check empty/multi-chunk file digests,
cancellation, mutation, and replacement.

The `browser-app` cases additionally cover generated resize settings, paired
source/aspect geometry and inverse input mapping, Original changes without
restarting Upscale, and rapid-navigation requests using the current selected
source while Annotation import retains the exact drawn source, crop, and target
extent. They verify shared paired caption colors and referenced-category
membership, separated GT/Det collections, actual texture-view binding reuse and
retirement, borrowed pending filter presentation, and redraw input cancellation.
They also exercise destination-owned foreground routing from every page with
and without retained Validation results, a first gallery measurement waking
pending Open, bounded pending Next/Previous movement, paired preview-confidence
caption filtering, exact debounced decimal edits, and responsive control groups.
The iced_plot shader case compares every RGBA pixel against the prior three-pass
sequence for fractional and opaque alpha, with separate fixed opaque-color,
painter-order, and clip-guard checks. Plot cases also cover caption reconciliation
after camera changes and quiet unchanged redraws. The selected iced_aw library
cases exercise retained numeric-input trees, exact editing, focus/selection,
partial decimal spellings across rebuilds, button/wheel/typed-only arrow policy,
and selection-list behavior.

Use `--test all --executable TARGET` for targets not owned by a narrower suite.
The source/CMake registrations and [wrapper inventory](../tools/mmltk.cpp)
define executable membership. `core` includes image resampling,
`application-systems` includes backend imaging Explore, and `rfdetr`
includes raster, including the `[raster][assist]` CUDA cases. The backend
imaging Annotation and Upscale executables use `all --executable TARGET`.

## Training mathematics and compilation evidence

The [training reference](rfdetr-training.md) owns the pinned equations and
native adaptations. Numerical gates and measurement limits are defined below.
Coverage is colocated
with these existing suites, selected
by `all` and the standalone `rfdetr` route. This inventory describes source
coverage, not a record that the current checkout passed these cases:

| Source | Required evidence |
| --- | --- |
| [layers/tests/ms_deform_attn.test.cpp](../src/backend/ml/layers/tests/ms_deform_attn.test.cpp) | Custom CUDA attention, exact support boundaries, nonfinite propagation, chunk tails, dispatcher capture and mixed-precision replay/VJPs |
| [core/tests/encoder_pretraining.test.cpp](../src/backend/models/rfdetr/core/tests/encoder_pretraining.test.cpp) | Bounded safetensors/integrity admission, exact source coverage, transactional initialization and nonencoder preservation, patch/position identity and adaptation; explicit independent references for all 16 presets |
| [core/tests/upstream_model_parity.test.cpp](../src/backend/models/rfdetr/core/tests/upstream_model_parity.test.cpp) | Actual pinned upstream model/resize artifacts, complete fixed-cotangent VJPs, discrete identities, and numerical-policy admission |
| [training/tests/upstream_optimizer_parity.test.cpp](../src/backend/models/rfdetr/training/tests/upstream_optimizer_parity.test.cpp) | Actual upstream criterion at matched weights, complete gradients/clipping, identical-gradient production AdamW state/updates, and separately measured independent trajectories |
| [core/tests/upstream_training_parity.test.cpp](../src/backend/models/rfdetr/core/tests/upstream_training_parity.test.cpp) | Independent geometry/epsilon/promotion equations and VJPs; categorical half-pixel sampling; representation-specific empty masks; learned encoder projection; grouped classification/box and dense/sparse mask objectives; full-domain nonfinite matcher sanitization; depthwise AMP derivatives and updates; direct DN mask equations |
| [training/tests/stock_training_parity.test.cpp](../src/backend/models/rfdetr/training/tests/stock_training_parity.test.cpp) | Literal two-stage K-squared scaling, per-parameter AdamW ages, managed warmup, device clipping, first/later/resumed EMA, recoverable AMP overflow cadence, backward outside autocast and distributed group/update equations |
| [core/tests/training_supervision.test.cpp](../src/backend/models/rfdetr/core/tests/training_supervision.test.cpp) | Match-Free correspondence/probes and mask costs, background-only images, DN layout/noise/leakage protection, invalid and empty boundaries, direct mask gradients and sampling behavior |
| [core/tests/selective_compilation.test.cpp](../src/backend/models/rfdetr/core/tests/selective_compilation.test.cpp) | First recording and retained live weights, signature/tail fallback, transactional replacement, dynamic query extents, direct grouped/DN SDPA and independent decoder-tail derivatives with outstanding backwards |
| [core/tests/full_compilation.test.cpp](../src/backend/models/rfdetr/core/tests/full_compilation.test.cpp) | First-real-forward full tracing with custom CUDA/depthwise operators, replay/VJPs, signature/mode/owner changes, supervision restrictions and final versus full predictions across compilation modes and batch tails |
| [core/tests/evaluator.test.cpp](../src/backend/models/rfdetr/core/tests/evaluator.test.cpp) | Indexed eligible images, ordered matching across delayed CPU readers, partial submission and failure, COCO crowd/area/maxDets and OKS semantics |
| [training/tests/evaluation_runtime.test.cpp](../src/backend/models/rfdetr/training/tests/evaluation_runtime.test.cpp) | Inference-only runtime, versioned lane weights, bounded pinned readback, delayed GPU completion and CPU readers, safe retirement of partially submitted copies and sample outputs |
| [training/tests/training_supervision.test.cpp](../src/backend/models/rfdetr/training/tests/training_supervision.test.cpp) | Production Hungarian/Match-Free and optional DN, FP32/FP16/BF16, empty images and accumulated updates, eager/selective values/RNG/live state, target-ring reuse and delayed backward protection, partial DMA failure, selected donor uploads, grouped input preparation with a delayed count and one loader slot, exact continuation and parameter versions |
| [inference/tests/prediction_session.test.cpp](../src/backend/models/rfdetr/inference/tests/prediction_session.test.cpp) | Native weights compilation-request propagation, file-image resampling, incremental inference, compiled batch handoff and unwind, selection/validation results, export snapshot isolation including failed publication, and scratch-origin prediction/validation after encoder-source removal |
| [training/tests/execution_policy.test.cpp](../src/backend/models/rfdetr/training/tests/execution_policy.test.cpp) | Literal SGD warmup exit/round-even behavior, native schedule reference clocks, final-epoch latches, sparse membership/repeats, semantic samples, and donor identity |
| [training/tests/training_gradient_reducer.test.cpp](../src/backend/models/rfdetr/training/tests/training_gradient_reducer.test.cpp) | Logical objective across physical capacities, early-bucket overlap, direct exclusive-gradient storage and alias isolation, exact count-wave/attempt admission, cross-stream count/metric completion, cancellation, partial failure and physical collective custody |
| [augmentation/tests/gpu_augment.test.cpp](../src/backend/models/rfdetr/augmentation/tests/gpu_augment.test.cpp) | Deterministic prepared identities/donors, RGB/output-domain paths, high-water reuse, host staging retirement before delayed pixels, exact visible support and erasure geometry, continuous boxes with empty raster masks, failure custody |
| [training/tests/distributed_training.test.cpp](../src/backend/models/rfdetr/training/tests/distributed_training.test.cpp) | Two selected physical GPUs: global objective/update equivalence, uneven/empty-rank contributions, early NCCL overlap, cancellation/failure retirement, shared scratch initialization/source-independent Resume and peer retirement after rank-zero import failure |
| [training/tests/distributed_placement.test.cpp](../src/backend/models/rfdetr/training/tests/distributed_placement.test.cpp) | Independent known/unknown GPU locality resolution and explicit rank placement |
| [training/tests/model_merging.test.cpp](../src/backend/models/rfdetr/training/tests/model_merging.test.cpp) | Native averaging, cadence and zero intervals, final policies/ties/duplicates, finite mask metrics, unanimous contributing encoder provenance, immutable publication faults, whole-session leases and replaced/mixed artifact rejection |
| [training/tests/training_continuation.test.cpp](../src/backend/models/rfdetr/training/tests/training_continuation.test.cpp) | Exact restoration/inventory, SGD held values, schedules/offsets/donor support, named optimizer/EMA state, applied epoch policies, independently recomputed family trajectories, legacy launch-field migration and scratch-origin Resume/Transfer without the source encoder |
| [core/tests/inference_lanes.test.cpp](../src/backend/models/rfdetr/core/tests/inference_lanes.test.cpp) | Bounded lanes, ordered delivery, source-copy release, backpressure, failure, and drain |

Two-GPU cases require two eligible CUDA devices and report a skip when that
capability is absent. A single-rank pass cannot establish physical NCCL overlap
or cross-rank cancellation. Controller/contract and frontend fixtures also
cover recipe projection, source-specific live/saved metrics, selected-output
metadata, and whole-session capability admission. The native/Rust protocol
fixture compares the generated metric sources for model EMA and session Soup
records through named and transport encodings. [Server fixture](../src/controller/browser/tests/protocol_v17_server_fixture.cpp)
· [Rust consumer](../src/frontend/iced/src/bin/protocol_v17_client_fixture.rs)

CLI [runtime cases](../src/entrypoints/cli/tests/cli_runtime.test.cpp) reject
ambiguous scratch sources before acquisition and exercise verified source reuse
plus source-independent Resume. Original-asset cases require the explicit
encoder directory below; synthetic decoder, request, persistence and selection
cases run without it.

The data suite's [roundtrip cases](../src/backend/data/tests/roundtrip.test.cpp)
exercise reordered/repeated source reads with preserved destinations, an upload
that completes while another slot's consumer is held, retained buffer reuse,
and independent read failure/cancellation under both admitted transfer routes.
They are included by `all`; their existence does not establish throughput or
hardware coverage for an unexecuted route.

The small complete-model compilation fixture compares four accumulated microbatches
using the production `TrainingStep`, including the K-squared divisor, frozen
and trainable parameter policy, then an optimizer update. It preserves exact
RNG state across matched eager/selective forwards and losses, and exercises
training/evaluation mode changes, padded evaluation, `2 → 1 → 2` batches,
explicit disable and changed-state copies. It exercises Selective with reference
and custom CUDA deformable attention, and FullTrace with custom CUDA attention
for stock supervision. Match-Free and DN retain their explicit FullTrace
restriction. Custom attention also has independent ML-layer evidence.

For that composed fixture, logits/boxes/losses use relative and absolute
tolerances of `0.004`; BF16 spatial features use `0.02` for both. FP32 gradients
use elementwise relative `0.01` and absolute `0.004`. AMP gradient comparisons
require finite L2 norms and bound both L2 error and maximum element error by
`0.02 * corresponding_reference_scale + 0.004` per tensor. Updated parameters
use relative `0.001` and absolute `0.0003`. Independent primitive/criterion
fixtures retain their tighter elementwise equation checks and explicit samples.
The source assertions own the exact bounds for each case; a composed AMP
tolerance is not a universal tolerance for arbitrary training inputs.
The one-query SDPA positional-gradient cancellation case permits the same
`0.003` absolute rounding residue as its dense gradient oracle. The separate
exact next-batch/Resume trajectory fixture enables deterministic cuDNN and
disables cuDNN benchmarking for its comparison, then restores both settings.
That fixture policy does not change ordinary training defaults.

The separate full-session family comparison runs independently resumed FP32
trajectories for Femto, XLarge, and Keypoint Preview with Shared, Independent,
and Periodic Averaging. It uses fixed `torch.testing.assert_close` FP32 defaults
(`rtol=1.3e-6`, `atol=1e-5`) for recomputed FP32 tensors and requires finite values.
Tensor definedness, dtype, shape, names, metadata, nonfloating state, and restored
state remain exact. Its deterministic-cuDNN/no-benchmark setting is fixture-local.
These bounds do not alter the separate preparation comparison or the
[independent upstream gates](#numerical-gates-and-trajectory-observations).
[Optional difference diagnostics](logging.md#training-session-comparison)
report tensor-level error without changing admission.

Graph capture, executor reuse, fuser availability, fused ATen operators, graph
fusion, and throughput are separate claims. Inspect the actual optimized graph
with [compilation diagnostics](logging.md#native-selective-compilation); functional
compilation tests alone establish no training fusion or speedup.

These are controlled functional, numerical, update and lifetime checks. The
independent producer below executes actual upstream model/criterion/optimizer
work on bounded saved inputs; it is not a full dataset training or measured
COCO accuracy/convergence study.
Native data membership and TF32 policy remain as documented in the reference.
GPU-gated cases explicitly skip when their required CUDA or physical
capabilities are unavailable; BF16 branches require compatible hardware.
GDRCopy mappings additionally need a usable `gdrdrv` or CUDA DMA-BUF mmap route.
A host lacking both cannot prove GDRCopy mapping even when CUDA/Wayland pass.

### Independent upstream diagnostic

```bash
./mmltk --diagnose-rfdetr-upstream --help
./mmltk --diagnose-rfdetr-upstream --upstream ../rf-upstream \
  --output build/validation/rfdetr-math/upstream
./mmltk --diagnose-rfdetr-upstream --upstream ../rf-upstream \
  --output build/validation/rfdetr-math/upstream-math --sdpa math
./mmltk --diagnose-rfdetr-upstream --case CASE_ID --output FRESH_PATH
```

This diagnostic explicitly generates references and compares native code.
Ordinary `all`/`rfdetr` never prepare them. Test `--with-upstream` opts into shared
references and historical-session preparation; explicit `--env` evidence paths
reuse only supplied data. Missing optional evidence skips; supplied invalid
evidence fails admission.

| Mode | Result |
| --- | --- |
| Full numerical (default) | All catalog references, then core/training/inference/export `[upstream_oracle]` cases |
| `--case ID` | Exactly one named matrix case; same source/checkpoint/precision/archive checks, no native comparisons, manifest `selected_reference_native_comparison_pending`; cannot certify full matrix |
| `--case ID --backward-operators` | Bounded intermediate gradient diagnostics; disabled by default |
| `--case ID --export-reference` | Prepared CPU/CUDA controls and an actual pinned upstream ONNX artifact for one controlled FP32 batch-one case; disabled by default |
| `--inventory-only` | Verify/download official assets; topology/class/joint/tensor metadata, no product build/forward/training/comparisons |
| `--encoder-pretraining-only` | Original encoder acquisition, bounded references for all presets and independent CPU/CUDA controls; [separate native comparison](#encoder-pretraining-evidence) |
| `--quantization-only` | Pinned deployment exporter, calibrated graph and physical engine references for seven presets. See [deployment conformance](#deployment-conformance). |
| `--build-only` | Prepare isolated image/environment only, no weights/source checkout/numerical execution |

Admission requires clean core/Plus sources (including untracked files) at
[`rfdetr_sources.json`](../tools/oracle/rfdetr_sources.json) revisions/trees.
Omitted paths use managed pins; omitted output uses capability-addressed cache.
Inventory verifies all sixteen official detector assets in the
[shared model cache](build.md#model-asset-cache).
Command-local Git trust/read-only metadata supports linked/differently owned
checkouts without global changes. Numerical work binds source/weight identities,
uses the [pinned donor image](build.md#upstream-reference-image), and has a
48-hour deadline with bounded cancellation.

[Native producer](../tools/oracle/generate_rfdetr_upstream_oracle.cpp) embeds donor
CPython and executes actual upstream model/matcher/criterion/PyTorch optimizer.
`manifest.json` format `mmltk.rfdetr.upstream-oracle.v2` binds source/payload/
dependency/producer hashes, model/execution policy, and checked tensor inventories.
`producer_sha256` identifies the executable; unsupported precision is explicit.
Archives retain official/normalized weights, constructors, inputs/masks/outputs,
operator boundaries, cotangents/VJPs, stochastic samples, criterion terms,
optimizer groups/moments/ages, and held-input results.

Controlled FP32 batch-one cases also retain `export-math/`: the pinned source's
prepared CUDA export graph with math SDPA, matching native export execution.
Training cases capture this copy after their ordinary-policy update on the held
input. Export comparisons use these outputs with the same value bounds and row
order; native forward, gradient and optimizer comparisons retain the ordinary
case policy. The manifest records the separate export policy. The optional
`--export-reference` adds CPU and ordinary-policy CUDA controls plus a hash-bound
artifact from the pinned upstream `OnnxExporter`. The export test's opt-in
`MMLTK_RFDETR_EXPORT_SOURCE_RUNTIME=1` measures that independent artifact through
the same runtime with matching precision options. These extra measurements do
not replace required comparisons. `MMLTK_RFDETR_EXPORT_BACKEND=onnx|tensorrt`
scopes a focused retry to the failed backend; default acceptance retains both.

The sixteen-preset stock-resolution matrix includes full-stock FP32 training
and controlled two-group train/eval, batches 1/2, FP32/FP16/supported BF16.
Controlled batch-two training keeps eight updates/precision, others one:
with BF16, **208 cases / 544 step archives**. Full tensor/gradient/update/moment
payloads can exceed **1 TiB**; JSONL logs are separate and small.

The native comparison uses production custom CUDA attention. Default SDPA keeps
backend selection; `--sdpa math` explicitly selects both upstream math and native
model-local math. Both disable matmul/cuDNN TF32; manifest precision is `highest`.
Main AMP matcher references use original functions with FP32 operands; untouched
upstream AMP matcher also runs under `stock/`, with explicit policy differences.

Only all four successful native stages publish `verdict.json`,
`status=passed_required_checks`. Full production status
`references_complete_native_comparison_pending` is never rewritten as native
success. Selected references never publish a full verdict. Per-attempt receipts,
appended comparison JSONL, wrapper/executable logs, and references survive failure;
cancellation retires only owned producer/test processes.

Retry against explicit retained evidence without regeneration:

```bash
./mmltk --test rfdetr --executable mmltk_backend_models_rfdetr_core_tests \
  --env MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=/workspace/build/validation/rfdetr-math/upstream \
  -- '[upstream_oracle]'
./mmltk --test rfdetr --executable mmltk_backend_models_rfdetr_training_tests \
  --env MMLTK_RFDETR_UPSTREAM_ORACLE_DIR=/workspace/build/validation/rfdetr-math/upstream \
  -- '[upstream_oracle]'
```

Prepare unfinished cases individually, consume, then retire their payloads after
**every required consumer** passes. Keep training inputs through optimizer and
trained-export checks; preserve authenticated indexes, manifests, and reports.
Omitted combinations stay unrun; deleting inputs does not change required scope.
Official export reads explicitly selected inputs/task outputs, authenticating the
full index and every selected physical shard; complete archive admission requires
all payloads. Partially retained generations cannot serve fresh full checks and
never regenerate implicitly. Preparation rejects `retention.json`-marked
directories; use a fresh destination for missing cases.

`MMLTK_RFDETR_UPSTREAM_REPEAT_DIR` optionally supplies a second independent
reference for upstream-to-upstream observation; normal diagnostics do not need
it. [Comparison logging](logging.md#upstream-numerical-comparisons) owns fields,
retries, and queries.

### Deployment conformance

The first command generates a fresh independent reference. The second consumes
the completed reference in the focused native comparison.

```bash
./mmltk --diagnose-rfdetr-upstream --quantization-only \
  --output build/validation/rfdetr-quantization
./mmltk --test rfdetr --executable mmltk_backend_models_rfdetr_export_tests \
  --env MMLTK_RFDETR_QUANTIZATION_DIR=/workspace/build/validation/rfdetr-quantization \
  -- '[quantization_oracle]'
```

The combined route is `--test rfdetr --with-upstream=quantization`. Ordinary
suites skip the external comparison unless given this mode or an explicit
reference directory. The isolated producer uses the independently pinned
deployment and Plus sources. It executes the upstream CPU calibration and
exporter and saves actual ONNX graphs, TensorRT engines, engine inspector
reports and distinct CPU ONNX and TensorRT output archives. The
`mmltk.rfdetr.quantization.v1` manifest authenticates the references. The
seven presets are Nano, Atto, Seg Nano/Small/Medium/Large and Keypoint Preview.
Each uses five calibration images and three separate held-out images. Crafted
preprocessing, rounding and refusal cases supplement these models.
[Pins and image identities](../tools/oracle/rfdetr_sources.json) · [Reference producer](../tools/oracle/generate_rfdetr_upstream_oracle.cpp)

| Comparison | What must agree |
| --- | --- |
| Identical serialized upstream engine on native TensorRT, or identical upstream mixed graph on the installed CPU provider | Every raw task output has the expected shape and finite values and satisfies the [existing forward tensor bounds](#numerical-gates-and-trajectory-observations). |
| Native mixed emission with the same upstream statistics | Placement, axes, integer weights, scales and zero points agree. The emitted graph's CPU outputs satisfy the same reduced-precision bounds. |
| Real patch rewrite | Compare the outputs of the replaced convolution operators directly using the pinned upstream relative tolerance `1e-5` and absolute tolerance `1e-4`. Continuous activations and calibration statistics before TopK retain their applicable FP32 or reduced-precision bounds. |
| Different providers or independently calibrated full models | Check the finite, correctly shaped outputs. Match queries once using boxes and logits and apply the same one-to-one permutation to every role, including masks and joints. Record raw differences, counts exceeding the original tensor bounds and task AP. Ranges downstream of TopK record drift because a small score change can select different queries. |

Under `native-engine-inspectors/<preset>/` the comparison writes calibration
and numerical reports, detailed engine inspectors and `held-out-ap.json`.
The latter records box and applicable mask/OKS metrics, differences from the
upstream reference and from native FP32-engine results. Mixed arithmetic
requires evidence of INT8 and FP16 compute layers or typed tactics in both
engines. The three-image fixture establishes conformance on those samples.
Independently calibrated engines can differ pointwise even when the controlled
comparisons pass. [Native conformance case](../src/backend/models/rfdetr/export/tests/deployment_graph.test.cpp)

For a deployment decision, run the [full validation profile](#rf-detr-inference-profiles)
on a representative held-out split and compare each required metric against the
same checkpoint at native FP32. Use absolute mAP percentage-point loss and
measure the saved engine's speed on the target GPU. The deployment target
accepts a 1–2 point loss for a useful speed gain, flags about 3 and rejects 4
or more. These are acceptance criteria for the measured workload. Reference
storage and retirement follow the [upstream evidence procedure](#independent-upstream-diagnostic).

### Encoder pretraining evidence

Prepare this selected mode independently of the full detector/training oracle:

```bash
./mmltk --diagnose-rfdetr-upstream --encoder-pretraining-only \
  --output build/validation/encoder-pretraining
./mmltk --test rfdetr --executable mmltk_backend_models_rfdetr_core_tests \
  --env MMLTK_RFDETR_ENCODER_PRETRAINING_DIR=/workspace/build/validation/encoder-pretraining \
  -- '[encoder_pretraining_oracle]'
```

Alternatively, `./mmltk --test rfdetr --with-upstream=encoder-pretraining`
prepares encoder evidence and runs the selected suite. It uses an explicit
encoder directory when supplied, without regenerating missing content.
Bare `--with-upstream` retains its full upstream-reference and historical-session
meaning; the two preparation selections cannot be combined. Encoder-only mode
rejects `--inventory-only`, `--case`, `--backward-operators` and
`--export-reference` combinations. Like the full producer, it admits clean pinned
core/Plus sources and the [isolated donor environment](build.md#upstream-reference-image);
it requires FP32 CUDA controls, without requiring FP16/BF16 support.

An explicitly exported host directory is forwarded into ordinary `all`, `rfdetr`
and `workspace-wayland`, translated to its host mount in the container. This
enables the required complete gates without changing their commands:

```bash
export MMLTK_RFDETR_ENCODER_PRETRAINING_DIR="$PWD/build/validation/encoder-pretraining"
./mmltk --test all
./mmltk --test workspace-wayland --headless-compositor
```

Explicit `--env MMLTK_RFDETR_ENCODER_PRETRAINING_DIR=PATH` instead expects a
container-visible path and can override the ambient selection. Absence skips
external encoder cases. Native comparison rejects an explicitly empty, missing,
corrupt or incompatible directory; lifecycle fixtures require manifest presence
and exact integrity of all three original assets. Environment forwarding never
schedules generation.

The [producer](../tools/oracle/generate_rfdetr_upstream_oracle.cpp) consumes the
compiled [native catalog projection](../tools/oracle/native_catalog.cpp), loads
each complete original source strictly through its upstream Transformers/timm
model, and adapts it through pinned upstream operators. It produces these files:

| Evidence | Ownership and format |
| --- | --- |
| `assets/<BackboneKind>.safetensors` | Three verified original source files copied from the shared asset cache |
| `references/<preset>.safetensors` | Sixteen deterministic input/adapted-state/feature payloads, including independent controls |
| `manifest.json` | `mmltk.rfdetr.encoder-pretraining.v1`, mode `encoder-pretraining`, status `encoder_references_complete_native_comparison_pending` |
| `encoder-control-calibration.json` | Producer's execution/numerical policy, per-preset independent controls and failures; written before the completed manifest |
| `encoder-comparison.json` | Native `mmltk.rfdetr.encoder-pretraining-comparison.v1` receipt, atomically replaced from `incomplete` to `passed_encoder_initialization` only after all checks |

The manifest binds source revisions/hashes, asset/tensor inventories, native
catalog/configuration, dependency and producer identities, resize-operator
sources, execution/precision policy and all reference hashes. Failed independent
controls prevent completed-manifest publication. Producer completion alone is
not native comparison success; this mode does not emit the full oracle verdict.

Import upstream model modules before setting precision: those imports can change
matmul policy. This mode sets the pinned donor's current `fp32_precision="ieee"`
controls globally and for CUDA matmul, cuDNN and CPU MKLDNN operations, with
`TORCH_ALLOW_TF32_CUBLAS_OVERRIDE=0`, no gradients and math-only SDPA. It records
and rechecks these controls without mixing legacy `allow_tf32` or
`set_float32_matmul_precision` APIs. Independent controls compare CPU FP32 patch
adaptation with FP64 pseudoinverse results and upstream CPU with CUDA FP32 features.

Native [comparison cases](../src/backend/models/rfdetr/core/tests/encoder_pretraining.test.cpp)
require exact hashes/shapes for unchanged encoder tensors, exact prefix tokens,
complete source coverage, staged adaptation and unchanged detector state. Adapted
state uses `atol=3e-5, rtol=3e-4`; feature controls/comparisons use `rtol=5e-4`
with `atol=5e-4` for DINOv2 and `2e-3` for PE. Bounds are fixed by independent
controls before native comparison. The native feature check runs CPU math;
upstream CPU/CUDA controls separately establish its numerical reference.

All 16 presets retain their actual patch and stored-position geometry, with
bounded batch-one runtime side `4 × patch_size × num_windows`. This evidence
covers encoder initialization and bounded features, not full detector training,
stock-resolution performance, default accelerator trajectories or convergence.
Actual CUDA training, saved-state Resume/Transfer, CLI, inference and rendered
Wayland lifecycle are covered by their existing optional original-asset cases.

Retain reference tensors until every selected numerical consumer finishes, then
remove generated payloads while preserving manifests, calibration/comparison
receipts and retention metadata. Keep original `assets/` through all training,
CLI, inference and Wayland consumers; the shared asset cache is separately
reusable. A directory with retired reference tensors can support original-asset
lifecycle cases, but cannot rerun the complete encoder comparison. Missing
payloads are never regenerated implicitly; preparation rejects a
`retention.json`-marked directory, so use a fresh destination for fresh references.

### Numerical gates and trajectory observations

[OracleComparison](../src/backend/models/rfdetr/core/tests/upstream_oracle_fixture.cpp)
owns these exact bounds. Value comparisons use elementwise
`abs(error) <= atol + rtol * abs(reference)`. Derivative comparisons require
both the maximum error and L2 error to satisfy that formula using the
corresponding reference maximum or L2 norm.

| Comparison | FP32 rtol / atol | FP16 rtol / atol | BF16 rtol / atol |
| --- | --- | --- | --- |
| Forward, criterion values, full parameter values | `0.0003 / 2e-5` | `0.015 / 0.002` | `0.03 / 0.002` |
| Complete derivative vectors and update deltas | `0.002 / 1e-7` | `0.015 / 1e-7` | `0.03 / 1e-7` |
| Optimizer second moments | `0.002 / 1e-12` | `0.015 / 1e-12` | `0.03 / 1e-12` |

Every per-tensor derivative discrepancy remains reported at its original bound,
including near-null attention key biases. The required derivative gate joins
the complete defined tensor inventory into one vector. At each matched training
step, the model and criterion start from the exact saved upstream weights.
Production `NativeOptimizer` then consumes identical saved upstream clipped
gradients while retaining its own continuous moments and ages; full parameters,
moments, ages, and groups have separate comparisons. Parameter deltas additionally
allow one representable FP32 parameter interval at
`max(abs(reference_before), abs(reference_after))` before the unchanged error
bound. Subtracting nearby stored weights cannot resolve smaller updates. Raw
errors, original normalized errors, and the explicit interval remain in the
report. This allowance does not apply to arbitrary forward or gradient errors.

Matched-state selection/assignment/sample identities and optimizer ages are
exact. Hyperparameters admit eight float64 epsilons for equivalent arithmetic,
with zero settings and group membership exact. Independent native/upstream
trajectories and independent Match-Free AdamW updates are observations, not
equality gates. Their measurement mode still fails invalid
inventories, shapes, dtypes, definedness, and nonfinite values. Match-Free is a
native objective extension: its compiled forward, objective, and complete
derivative gates compare against native eager execution, not stock upstream
objective parity. Representative coverage uses official pretrained Nano 384,
a frozen encoder, 13 groups, FP16/BF16, production `TrainingStep`, and fused AdamW.

Independent upstream reruns can differ under finite precision; that does not
classify a native discrepancy as upstream noise. PyTorch distinguishes
[finite-precision operation order](https://docs.pytorch.org/docs/2.14/notes/numerical_accuracy.html)
from [seeded randomness and deterministic algorithms](https://docs.pytorch.org/docs/2.14/notes/randomness.html).
Trajectory measurements do not establish AP, convergence or throughput equivalence.

## Benchmark compilation evidence

The existing native suites exercise bounded release fixtures through the
production compiler and local HTTP server. They establish cache identity,
mask/provenance conversion, actual transfer progress, publication, and failure
behavior independently of rendered UI acceptance:

| Owner | Evidence |
| --- | --- |
| [benchmark_dataset.test.cpp](../src/backend/data/tests/benchmark_dataset.test.cpp), `mmltk_backend_data_tests` | Cache-root/output overlap, retained generations and row-admission proofs, shared CPU/byte/descriptor/storage admission, bounded image services and continuations, mixed ordinary/range transport, Open Images continuation, independent pixels/labels/cache work, stable pixel runs, indexed label replacement, cancellation/repair, native progress units, and lazy diagnostics |
| [coconut_dataset.test.cpp](../src/backend/data/tests/coconut_dataset.test.cpp), same target | Pinned recipe/validation choices, exact masks and physical/release joins, independent image/annotation acquisition, archive/Parquet continuation, native recovery, source ordinals and incomplete provenance, healthy subsets, Large/XL claim replacement, cache reuse/repair, and atomic publication |
| [roundtrip.test.cpp](../src/backend/data/tests/roundtrip.test.cpp), same target | Flat-index admission and checked access, capacity and measured maxima, malformed/inactive-slot rejection on access, present-empty masks, Directory output equality across workers, prepared stream reuse, and preservation of published output on failure |
| [compile_progress.test.cpp](../src/backend/data/tests/compile_progress.test.cpp), same target | Exact counters behind a held observer, dirty deadlines and lifecycle/repair flushes, terminal/failure propagation, preparation budgets, Directory continuations and class floors, annotation/mask meaning, and automatic annotation workspace growth |
| [benchmark_image_diagnostic.test.cpp](../src/entrypoints/tools/tests/benchmark_image_diagnostic.test.cpp), `mmltk_entrypoints_tools_tests` | Native helper execution, v12 physical slot inspection, malformed/old-format rejection, normalized mask export, and raw PNG/Parquet inspection |
| [application_compute_services.test.cpp](../src/controller/subsystems/system/tests/application_compute_services.test.cpp), `mmltk_controller_data_compute_systems_tests` | Environment cache selection and staged/final output overlap through the artifact service, retained choices through materialization, and real resumed/restarted/unknown-total HTTP observations projected as typed transfer facts separately from bounded activity at an unchanged image fraction |
| [dataset_system.test.cpp](../src/controller/subsystems/system/tests/dataset_system.test.cpp), same target | Explicit compile captures settled choices, later settings edits preserve the admitted request, owned diagnostics survive runtime reconstruction and stop/join, a retry publishes real compiled output after failure leaves the destination absent, compilation/inspection/publication failure traces preserve their original cause, open-ended/recovered progress remains valid, and malformed progress including transfer/retained-byte bounds is rejected |
| [path_publication.test.cpp](../src/common/io/tests/path_publication.test.cpp), `mmltk_backend_data_tests` | New and replacement file/directory publication, occupied empty directories and dangling symlinks, parent-sync rollback, and best-effort old-generation cleanup after commit |
| [numa_memory.test.cpp](../src/common/system/tests/numa_memory.test.cpp), `mmltk_common_system_tests` | Page-locked ownership/move/reuse, locked-page discard refusal, per-page kernel error context, failed-candidate rollback, and preservation of existing storage |
| [dataset_wiring.test.cpp](../src/controller/shell/tests/dataset_wiring.test.cpp), `mmltk_controller_shell_tests` | Production shell/factory propagation of enabled and disabled diagnostics through the staged compiler path |
| [settings.test.cpp](../src/controller/services/tests/settings.test.cpp), `mmltk_controller_services_tests` | Native defaults, missing/invalid setting repair, default-off recovery for settings missing that field, and recipe/hidden validation/recovery persistence |
| [Dataset component](../src/frontend/iced/src/view/train/dataset.rs), [progress cases](../src/frontend/iced/src/view/train/dataset/progress/tests.rs), and [integration reporting](../src/frontend/iced/src/integration_control/reporting.rs), `browser-app` | Generated selection edits, visibility/active-control policy, exact grouped/IEC quantities, independent transfer/track semantics, native terminal visibility, measured height reservation, and disabled-reporting quietness |

The existing [COCONut cases](../src/backend/data/tests/coconut_dataset.test.cpp)
also cover conservative dropped-mask matching, independent source IDs, surviving
mask subtraction, authoritative boxes, fully carved masks, and recovery-off
behavior. [Bounded source fixtures](../src/backend/data/tests/fixtures/coconut_recovery/README.md)
retain the exact two-dog masks for physical COCO image 2212 and the dog mask for
image 400. They check source support and disjoint couch/boat support after both
Stretch and Letterbox mask projection. They do not compile a production dataset
or rewrite production JPEGs/bins.

Cache cases cover recovery on/off across every validation choice, unchanged
base/physical products, original-identity changes, independently unavailable
original splits, later retry, reordered image provenance, cancellation, and
source-local parser/archive rejection and fatal local I/O/publication failures.
Current counts come from
admitted recovery products, independently of historical failure-report lines.
Dataset-system cases capture the recovery choice with the other settled compile
settings, and later edits leave the admitted operation unchanged.

Pipeline cases hold a specific source, label, mask, or reader boundary and
require independent eligible work to complete before releasing it. Their
causal coverage includes:

| Boundary | Cases in the data suites |
| --- | --- |
| CPU admission | Waiting live-class floors, activation/retirement, fewer-core fairness, blocked-demand bypass/aging, shared Curl/file/external grants, class-aware file dispatch, returned CPU grants while compute callbacks still occupy their workers, and cancellation of queued/active borrowers |
| Image preparation | Dedicated bounded file capacity behind held cache/label output, stable service workers and pinned storage on small CPU plans, stage selection under a hard record bank, retained continuations ahead of later workspace waiters, checked inode preload, and physical cancellation/failure drain before another attempt |
| Memory and descriptors | Fixed pinning across class/lane reassignment, protected completion windows, one exceptional lineage and retained descendants, Arrow/encoded allocation windows, finite loans including zero-byte offers, nested descriptor commitments, low limits, and physical release before reacquisition |
| Filesystem growth | Shared destination-filesystem reservations, occupied range allocation outside source locks, physical output leases, stable pixel mappings, indexed publication and exception cleanup |
| Transport | Contended artifact locks, whole files alongside stored ranges, one-connection resume, rejected validators/coverage, durable out-of-order checkpoints, redirects, fair Curl admission, Open Images retries, and channel cancellation |
| Archives and Parquet | Requested members before unused tails, consumed checksum/truncation errors, raw/ZIP/sparse/gzip continuation, bounded gzip dictionaries/controls, retained Parquet rows/batches, independent groups, forward reader/window reuse through ordinary unrelated contention, bounded metadata readiness inspections, and exceptional reader retirement/replay |
| Immutable products | Mapped indexes/images across path replacement, exact row-admission proof reuse and geometry rejection, same-inode cache publication with independent destinations, independent original split publication/withdrawal, retained native support through repair, rebound view generations through component composition, rejection of stale composed labels, full-backing component dependencies, and cached groups that omit payload projections |
| Readiness and source custody | Per-row physical registrations, release-scoped namespace/generation original subscriptions, already-delivered generations and retired-row withdrawal, EOF descriptor/continuation release, cache preparation reusing a controller/sibling's live source lease, cold/retained late original and shared-physical repair, and fatal recovery settlement while originals/JPEG geometry remain held |
| Final labels | Labels before JPEG arrival and pixels before annotations, per-image geometry admission, canonical ordinal settlement/backpatches, explicit incomplete provenance across cache reuse and later repair, Large-over-XL claim restoration, present-empty masks, and validation progress during held training |
| Healthy subsets | Partially valid labels, true backgrounds, rejected/unlisted physical holes, unreadable annotation artifacts and pixels, bounded repair, contradictory geometry, empty required splits, and preservation of old publication on fatal failure |
| Indexed storage | Dense pixels across 64-image mapping boundaries, checked extents and integer overflow, annotation workspace growth beyond 500,000 bytes, eligible-only maxima including zero, cancellation/fault preservation, bounded read-ahead and gathers, repeated logical draws, and prepared capacities through epoch changes |

Additional compiler cases exercise exact slice exhaustion and non-FIFO
coalescing, alias/alignment custody, usable pinned tails, node-pooled normal
capacity, atomic continuation admission, resource-epoch/selective wake behavior,
and fairness without reclamation. Publication cases hold writes while later
members advance, preserve forward readers across ordinary backpressure, and
drain accepted input custody on cancellation. Archive replay checks bounded
header work across extended tar, GNU names, ZIP, and compressed tar; provenance
settlement checks batch values while preserving masks and identities. Storage
cases require one capacity sample through sibling settlement, independent
filesystem ledgers, and unchanged promises on failure. Indexed storage cases
check stable pixels during label replacement and cancellation before publication.
Diagnostic cases prove disabled and throwing observers cannot change outcomes,
prefix demand crosses adapters before field construction, and selected retirement
retains complete costs without transient snapshots. Readiness cases cover
coalesced arrivals during callback delivery, stale completion handles after
record reuse, finite dispatch reaching a fitting tail, and ordinary waits that
do not enter the exceptional-drain index.

Archive cases require useful byte/descriptor reclamation across multiple victims,
retention under unrelated arena pressure, changed pressure demand delivery, and
bounded read turns while peers progress. Annotation cases cover ready-row
gathering across empty/oversized slices, held-peer cancellation, unchanged staged
native payload proof/lineage, and final-cache reuse beside modern parts or held
original snapshots.

Resampling cases check immutable algorithm selection, poisoned scratch across
mixed geometries, stale-plan rejection, overwrite sizing, every byte transfer
threshold/bucket boundary and adjacent float, exact SIMD final-row output, and
checked AVIR layout/preparation before destination writes. Retained-image cases
preflight actual decoded RGB extents independently of JPEG/PNG workspace.

These fixtures establish overlap, ownership, source identity/order, and the
specified capacity behavior. Benchmark arrival order can change physical slot
order and file bytes. They do not measure production-release throughput,
peak process memory, or live-download duration. Resource targets are described
in [shared compilation execution](compile-execution.md).
Progress cases retain one artifact/release contribution across interleaving,
repair, and preparation replacement, with explicit withdrawals instead of
counting repeated attempts as completed work. Mixed known B and unknown
Large/XL row extents remain unknown while independent pixels advance; component
completion leaves row counts unchanged. Settlement, invalidation, and known
empty extents preserve strict Dataset-system admission and generated unit
formatting.
They also preserve the latest artifact transfer independently of source totals,
clear it on changed activity/completion, and retain the CLI's detailed status.

The `browser-app` fixture group additionally owns
[shared transition cases](../src/frontend/iced/src/view/shared/transition/tests.rs)
for reversal, intrinsic reflow, retained widget identity, redraw quietness,
focus/overlay clipping, mouse/touch cancellation, and composed-scroller input.
Integration-driver/JavaScript cases cover asynchronous array ownership,
request retirement, and replacement-owner isolation. [Suite selection](#native-and-browser-suites)
defines build checks versus fixture execution.

For standalone focused selection outside the Final Validation gate:

```bash
./mmltk --test core --executable mmltk_backend_data_tests -- '[benchmark],[coconut]'
./mmltk --test application-systems --executable mmltk_controller_data_compute_systems_tests -- '[dataset],[benchmark],[progress]'
./mmltk --test application-systems --executable mmltk_controller_shell_tests -- '[dataset]'
```

[Packaged Dataset acceptance](#dataset-presentation-and-lifecycle) separately
proves rendering, input, cancellation/restart, and native caption agreement;
[capacity/download limits](benchmark-datasets.md#cache-formats-and-capacity) bound
these claims. Trace/serialization suites cover timestamps, effect-only delivery
failure, Unicode scalars, and malformed wire-text rejection.

### Compiled Explore opening measurements

Measure the current trusted index open through the read-only diagnostic:

```bash
./mmltk --diagnose-benchmark-image --compiled compiled/train.bin --sample 0 \
  --profile-compiled 8 --cold-compiled
```

Retain recorded counts, worker affinity/NUMA/nice, input identity, and cache
condition. `--cold-compiled` requests eviction only for that file. The timed
open copies/aggregates published metadata; it excludes payload verification,
Explore's later label-summary pass, and rendering. [Compiled loading](datasets.md#loading-a-compiled-file)
defines that boundary. Compare equivalent work and placement; file-local eviction
does not establish cold host/device state.

## Shared fixtures and evidence

Neutral fixtures and the shared Catch runner belong to
[src/test_support](../src/test_support). Domain fixture targets live with
their owning components and publish their own declaration dependencies.

| Fixture | Ownership and use |
| --- | --- |
| [ScopedTestStream](../src/test_support/cuda_test_utils.hpp) | Neutral nonblocking CUDA stream lifetime for media and inference tests |
| [CudaTestGate](../src/test_support/cuda_test_gate.h) | Holds one compute stream until a CPU release while independent DMA remains runnable; destruction releases and joins the held stream |
| [Dataset fixture](../src/backend/data/tests/test_fixture.h) | Synthetic inputs, one canonical compiler configuration, and compilation of existing deliberately modified inputs |
| [NUMA topology support](../src/common/system/tests/numa_topology_test_support.h) | Value-only selection from a caller-captured topology; each scenario retains its own snapshot and worker budget |
| [ClassArtifactFixture](../src/backend/models/rfdetr/core/tests/class_artifact_fixture.h) | RF-DETR artifact/descriptor seeding and independent SHA-256 preservation checks, including absence of staged directories |
| [Encoder training fixture](../src/backend/models/rfdetr/training/tests/encoder_training_fixture.h) | Optional evidence admission with exact integrity of all three originals, bounded compiled datasets, scratch requests and source aliases; shared by training, inference, CLI and Wayland, with no acquisition or controller dependency |
| [Application data support](../src/controller/subsystems/system/tests/application_data_test_support.h) | Data/compute inspection fixtures and their domain facts |

Torch-backed test consumers use
[`mmltk_backend_ml_torch_test_support`](../src/backend/ml/torch/CMakeLists.txt),
whose [catch_support.h](../src/backend/ml/torch/tests/catch_support.h) admits
Torch declarations while preserving Catch2's `CHECK` assertion. Production
Torch usage has no test-support dependency.

The [metrics component cases](../src/frontend/iced/src/view/metrics.rs) drive
ordinary plot shader redraw and drag events, reduce returned messages, and
inspect settled camera/legend observations after remount. They cover loss-scale
changes for every non-loss chart, visible and hidden charts, and independent
live/saved history; repeated selection does not invalidate the view. Separate
cases verify actual loss-axis scaling and autoscale after epoch, history, or
data changes. Those component checks complement the packaged browser's
canvas-pixel and retained-interaction evidence above.

Native fixtures use causal entered receipts and release/stop-before-join
cleanup. Borrowed GPU locks are acquired and released on their owning thread;
contention is probed from another thread. Test-side failure must settle
pending readers before runtime teardown. Physical lifecycle, inventory,
frame identity, patch counts, and rendered samples keep independent assertions.
GPU overlap fixtures prepare first-use kernels and pinned/device slots before
placing deliberate holds. A hold is released on failure before joining its
pending work; the shared CUDA gate needs no further GPU submission to release.
Missing, mismatched, duplicate, or causally invalid evidence is not replaced by
inference from another artifact. Exact draw identities allow valid non-FIFO
completion while final release still requires every encoded reader to settle.
An expired deadline or incomplete final drain cannot count as a passing scenario.

Record the executed target/filter, package/build identity, assertions,
terminal status, and hardware skips in the run's evidence under
`build/validation`. A successful focused ONNX capture/counter invocation does
not establish that the full Upscale raster-oracle executable ran; those cases
also require independent oracle files. Likewise, CPU assertions in a
masked-device run do not verify GPU behavior. Asset-cache metadata validation
must explicitly request ONNX diagnostics and distinguish reuse from export.
Keep command results and reviews separate. Review reports belong only under
ignored `build/validation/`; never add or commit them as documentation.
