# Capture and query diagnostics

[Handbook](README.md) · [Commands](commands.md) · [Validation](validation.md)

Start with `./mmltk --logs --help`. Query existing evidence before collecting
more. Use the matching [wrapper transcript](#wrapper-build-test-and-tidy-transcripts)
for command outcomes and the [application trace](#capture-one-reproduction)
for a specific interaction.

## Activation and quiet execution

| Need | Enable |
| --- | --- |
| Native messages | `MMLTK_LOG_LEVEL` and optionally `MMLTK_LOG_FILE` or `MMLTK_LOG_DIR` |
| Application events | `MMLTK_GUI_TRACE_FILE` |
| Pixel samples | `MMLTK_GUI_PIXEL_TRACE=1` with the GUI trace |
| Separate Firefox stdout and stderr | `MMLTK_FIREFOX_LOG_FILE` |

The desktop reads the environment. CLI flags override the matching settings.
For example, `./mmltk rfdetr info --onnx ./model.onnx --log-level info`
enables model metadata. Native level `off` disables native logging even with
a destination. Explicit GUI tracing, fatal stderr and [saved training history](rfdetr-workflows.md#saved-history-and-plots)
are independent.

## Capture one reproduction

Choose fresh paths in a writable directory. **GUI tracing truncates its
file. A new GUI replaces the previous runtime session.**

```bash
mkdir -p .mmltk-data/logs
MMLTK_GUI_TRACE_FILE=.mmltk-data/logs/gui-trace.jsonl \
MMLTK_FIREFOX_LOG_FILE=.mmltk-data/logs/firefox.log \
./mmltk --gui
```

Repeat the smallest failing interaction once. Record the selected workflow,
source and device. Add pixel sampling only for a rendering question. Keep
an uninstrumented control for timing. Treat traces and screenshots as private.

## Start with a bounded investigation

```bash
./mmltk --logs .mmltk-data/logs --triage
./mmltk --logs --family latest-wayland-test --triage
./mmltk --logs --family latest-wayland-test --errors --format timeline --limit 40
```

1. For a visible error, paste its exact title and detail into `--error 'TEXT'`.
   Check whether the match used a phrase or fallback words.
2. Use `--triage` for ranked failures, terminals and incomplete work.
   Check which sibling files the tool discovered.
3. Select the correct run and locate the first failing owner. Use
   `--where` to constrain the whole investigation and `-q` to select starting
   records. Compare the terminal status and expected outcome.
4. If progress stops, take a [process snapshot](commands.md#process-snapshots).

## Select captures and histories

```bash
./mmltk --logs --family latest-wayland-test --history --list-runs
./mmltk --logs --family latest-wayland-test --run current --errors
./mmltk --logs --family latest-wayland-test --run ARCHIVE_ID --triage
```

Replace `ARCHIVE_ID` with a listed ID. **Latest means one logged browser
lifetime.** A successful case can rotate the failure into history. Check
test name, physical source and terminal. For [grouped runs](headless-wayland.md#parallel-sessions)
start in the selected group's evidence directory.

Without paths the tool reads `build/validation/`. Use explicit paths for
other files, quoted globs for a set, `--recursive` for nested captures or
`--family STEM` for siblings. Keep one reproduction together. Counters
can repeat across restarts and inferred rotation groups need corroboration.

## Query expressions

```bash
./mmltk --logs -q 'onnx OR "CUDA error"' --context 2
./mmltk --logs -q '@event:shutdown AND NOT @event:started' --format timeline
./mmltk --logs -q 'duration_ns>=1000000' --fields @event,duration_ns,trace_id
./mmltk --logs --where '@file:"latest-wayland-test"' --group-by @event
```

Quote expressions for the shell. Use `:` for case-insensitive substrings,
`=` for typed equality and `~` for a regular expression. Adjacent terms
imply AND. Group alternatives with parentheses. Missing values fail
comparisons, even `!=`. Use `has(field)` to distinguish absence from zero
or null. [Query help](../tools/logging/log_query_internal.cpp) owns the grammar.

## Fields and correlation

```bash
./mmltk --logs -q 'trace_id=42' --correlate trace_id --format timeline
./mmltk --logs -q 'source_session=42' --correlate source_session+source_instance
```

Use dotted paths for nested JSON. Include `@file`, `@line`, `@event` and
`@run` when sharing findings. Check `@context_copy` before counting a Catch
excerpt. Use `--correlate` for direct matches, `+` for a composite identity
and repeated options for alternatives. Join `@intent_request` only within
one peer lifetime. Distinguish producer `@workspace_source` from sample
arena `@surface`.

## Automatic timeline context

Timeline queries with `-q` or `--errors` can add nearby publication, frame
and lifecycle records. Use `--no-auto-correlate` for just the selected
evidence or `--auto-correlate` to request it in summary or JSONL output.
Check shared identities. A nearby timestamp or reused slot cannot establish
which image a consumer read.

## Triage conventions and limits

Check for missing terminals, parse warnings and truncation. Narrow by
run or owner before increasing `--limit`. For a noisy validation layer
use `--group-by validation_id --representatives` separately from triage.
Use `--strict` to require intact input. It does not verify the scenario.

## Time, output, and exit status

| Question | Selection |
| --- | --- |
| What happened last? | `--tail --limit 20` retains the last matches in ascending order |
| How can I inspect an active file? | `--last-lines 1000` restricts all evidence, counts and joins to that suffix |
| Which stage dominates? | `--group-by kind,split --stats duration_ns` measures exact matches independently of displayed rows |
| How does the rate change? | `--bucket-ms 1000` uses separate clock domains and full-width buckets |
| How do I export data? | `--format jsonl` sends records to stdout and statistics to stderr |

File order, capture modification times and event clocks answer different
questions. Preserve `@clock` and flag estimated proximity. Exit 0 means
output, 1 means no matches and 2 means an invalid query, input failure
or strict parsing failure. Query a settled copy for multipass analysis.

## Wrapper build, test, and tidy transcripts

The [wrapper](../tools/mmltk.cpp) prints a path under `build/logs/` for
explicit builds, tests and tidy. Test listing and help skip capture.
Override with `MMLTK_BUILD_LOG_FILE`, `MMLTK_TEST_LOG_FILE` or
`MMLTK_TIDY_LOG_FILE`. Relative paths start at the invocation directory
and append, so choose a fresh file.

```bash
MMLTK_TEST_LOG_FILE=build/logs/test-investigation.log ./mmltk --test core
./mmltk --logs build/logs/test-investigation.log --errors --format timeline
./mmltk --logs build/logs/test-investigation.log \
  -q '@event=process.terminal' --fields @event,@exit_code,@terminal
```

Merged stdout and stderr order is approximate. Verify the terminal status
and any [batch receipt](validation.md#native-test-execution). End of file
alone cannot prove success. A [replacement run](validation.md#replacing-an-active-test-run)
can explain cancellation.

## Catch selection and terminal evidence

Check requested names, execution counts and the first assertion's source
location. `No test cases matched` or `No tests ran` means the requested
coverage is absent. Use a [comma-separated union](validation.md#selection-environment-deadlines-and-debugging)
to select alternatives. Check `@test` on delayed stderr.

### JavaScript and Rust outcomes

Query a browser-app transcript with `--errors --format timeline`. Compare
TAP and Rust summaries with the named test's assertion or panic. Keep
skipped, cancelled and passing cases distinct.

## Fatal stderr reports

A crash or fatal operation failure reports its component, cause and
available status even when routine diagnostics are off. Preserve the
original stderr. A Status notice can summarize an earlier failure.
Separate requested shutdown and inspector command failure from application
termination.

### Firefox fatal causes and process identity

Within the selected run, query
`-q '@event=fatal.report OR @owner=firefox_process'`. Match the executable,
root process, parent and process group. A signalled child alone cannot
establish why the root exited.

### Firefox SIGSEGV recovery

```bash
./mmltk --logs .mmltk-data/firefox-crash.jsonl -q '@event=firefox.crash' --format jsonl
```

Preserve this file before the next crash replaces it. Check the faulting
process and mapping completeness. Resolve addresses against the
[matching binary and debug sidecar](validation.md#native-symbol-and-link-diagnostics).
The [desktop](../src/entrypoints/desktop/browser_runtime_entry.cpp) can
replace Firefox once after safe graphics retirement. Native jobs and
committed state continue. Unsent drafts can reset. Unsafe retirement or
a second crash stops recovery.

## Local training failures

```bash
./mmltk --logs output/train/RUN/metrics.jsonl --triage
./mmltk --logs output/train/RUN/metrics.jsonl \
  -q '@model=2 AND (@phase=Merge OR @role=Terminal)' --format timeline
```

Replace `RUN` and the model ID. Check preparation and progress files if
metrics have yet to start. Match session, model, rank, phase and first
cause. Compare acquisition, device admission, worker startup and the
last settled checkpoint before retrying. Distinguish job failure from
failure to persist history or remember the selected session.

### Training session comparison

For [continuation checks](validation.md#training-mathematics-and-compilation-evidence)
add `--env MMLTK_TEST_SESSION_CONTINUATION_TRACE=1`. Locate the first
`test.training_session_difference` and compare tensor error with the
family's bound.

## Training-session evaluation profiles

Use `rfdetr train --validation-profile`. Read `validation_profile.jsonl`
in the pass directory. Compare stage waits and matching costs with
`phases.total_wall_seconds`. Worker intervals overlap.

## Native selective compilation

Enable native `debug` and query `-q '"rfdetr compilation"'`. Compare region,
signature and preparation reason. A recorded graph and execution reuse are
different observations. See [compilation policy](rfdetr-training.md#native-selective-compilation).

## ONNX session release

Enable native `trace`. Match `onnx.runtime.release` before and after session
retirement on the same stream. Use the [backend's](../src/backend/ml/runtime/onnx/backend_onnx.cpp)
returned close status for the outcome.

## Upstream numerical comparisons

Read the [comparison evidence](validation.md#independent-upstream-diagnostic)
with `-q 'first_difference=true'`. Check case, input identity, tensor name,
boundary and precision before comparing downstream errors.

## Benchmark compilation traces

```bash
./mmltk --logs .mmltk-data/logs/gui-trace.jsonl \
  -q '@event=artifact.compile.failed OR @event=benchmark.compile.paths' --format jsonl
./mmltk --logs .mmltk-data/logs/gui-trace.jsonl \
  -q '@event=benchmark.cost.completed' --group-by kind,split --stats duration_ns
```

Trace one [recipe](benchmark-datasets.md) and split through cache selection,
download, verification, normalization, image and label production, then
publication. Check resource waits against active workers and available
memory. An idle downstream stage can be waiting on its source. Verify
omissions and published output separately from progress.

## Gallery drawing

Compare requested viewport and columns with visible slot identities.
Use pixel probes only after matching the dataset and frame. Compare clean
image, semantic overlay and drawn output separately.

## Compiled Explore opening

Query `-q '@event:explore.dataset OR @event:shutdown.explore_join'`.
Separate index opening from first ready preview, drawing and retirement.

## Compiled batch reads

With native `debug`, query `-q '@event:compiled.stream'`. Match source,
stream, active image count and slot through read, transfer and last consumer.
Check the short tail separately from full batches.

## Delivery and acceptance ownership

[Runtime diagnostics](../src/controller/services/diagnostics/runtime_diagnostics.cpp)
can drop events under contention. Explicit logged acceptance requires
complete delivery and a clean drain. Follow production, encoding, retention
and delivery separately. A missing diagnostic alone cannot prove a missing
product event.

## Live measurement records

The [performance harness](../src/acceptance/tests/wayland/performance/performance_audit.cpp)
owns temporary measurement files. The [Live process](../src/backend/media/live/timing/live_measurement.cpp)
attaches once per type. An unavailable base disables the group. A rejected
companion can leave gaps in otherwise useful results.

Read [packaged reports](validation.md#packaged-performance-comparisons).
Match offers, replacements, acquisition, analysis, GPU retirement and
physical presentation by exact identity. Missing records or overflow
preclude complete timing. For USB, first observed completion leaves any
earlier arrival unmeasured.

## Capture supervisor custody

On [supervision](commands.md#supervised-camera-capture) failure preserve stderr
and surviving `.cache/locks/capture-*.lease` files. The [run owner](../tools/runtime/capture_run.cpp)
coordinates cancellation and restoration through one locked inode. Investigate
IRQ ownership, device identity and external changes before retrying.
Verify host restoration independently of worker success.

## Vulkan diagnostics and descriptor provenance

```bash
./mmltk --logs --family latest-wayland-test -q '@event=vulkan.validation' \
  --group-by validation_id --representatives --format timeline
```

Narrow to one run and allocation. Use `--descriptor-lineage` with a seed
query to follow export and import. Match device, process and allocation
before relating handles or reuse signals.

## Physical presentation evidence

```text
Source → GPU publication → browser sample → canvas submission
  → compositor feedback → confirmed physical display
```

Compare `presentation.frame.edge`, `iced.surface.draw_submitted` and
`acceptance.physical_inventory`. Require matching source and publication,
completion and qualified display feedback. Keep [virtual estimates](headless-wayland.md)
separate. Missing feedback leaves physical timing unknown.

### Graphics metadata evidence

Match `iced.frame.metadata_receive` to `iced.frame.metadata_decode`
for the same publication. Check delivery, decoding and view selection
before attributing incorrect overlays to the renderer.

## Live pipeline timing evidence

Enable native `trace` and query `-q '@event:live.performance'`.
Compare source cadence, accepted work, provider calls, completed analysis
and display age. Keep intentional pacing separate from processing time
and [capture loss](gpu-execution.md#live-timing) separate from replacement.

## Wayland publication timing

For a focused diagnostic add `--env MMLTK_WAYLAND_TRACE_PUBLICATIONS=1`
before the [Wayland case selector](validation.md#focused-wayland-sections).
Inspect the report's browser publication trace, checking overflow and
adjacent windows for events from the same publication. Page timestamps
include delivery delay. Keep an untraced comparison.

## Live screen capture evidence

```bash
./mmltk --logs --family latest-wayland-test --history \
  -q '@event=acceptance.screen.session OR @event=acceptance.screen.capability'
```

Choose the archive and check authorization, negotiated transport, source
geometry, frame identity and closure on Stop. Separate [fixture consent](headless-wayland.md#live-monitor-consent)
from a user-approved desktop session.

## Workflow GPU evidence

Match `workflow.gpu_execution` to the admitted operation. Compare requested
device, actual GPU, worker placement and retirement. The graphics device
can differ from the [compute device](gpu-execution.md#workflow-device-selection).

## Rendered UI acceptance evidence

Pair [inspection](gui-inspection.md) with [session evidence](headless-wayland.md#parallel-sessions)
and a timeline filtered by case. Verify the input reached its target, the
owning system settled and the expected state was drawn. Check visible content and
focus separately from the operation tree.

### Canvas allocation and recovery

Query `-q '@event:firefox.canvas.allocation OR @event:integration.graphics.recovery'`.
Compare allocation pressure and last draw with recovery, browser replacement
and the next completed frame.

### Prediction media acceptance

Follow one input through decode, prediction, display and saved output.
Check source timing, annotations and playable interrupted media against
[workflow expectations](rfdetr-workflows.md#incremental-prediction).

### Dataset presentation evidence

Query `-q '@event:integration.dataset_ OR @event:integration.compile_'`.
Match source selection and progress to the retained result and published
files. Check cancellation, resizing and ownership through the final reader.
