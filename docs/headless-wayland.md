# Headless Wayland hardware validation

[Handbook](README.md) · [Acceptance checks](validation.md#packaged-wayland-acceptance) · [Diagnostics](logging.md)

Build the runtime and exercise packaged Firefox on a private NVIDIA Weston
display. The application still uses Wayland and hardware graphics.

```sh
./mmltk --build
./mmltk --test workspace-wayland --headless-compositor
```

Append `-- --list-tests` to enumerate cases without starting Weston.
Use [section retries](validation.md#focused-wayland-sections) for failures.
Omit `--headless-compositor` for the active Wayland desktop. Weston estimates
presentation. Use the desktop for [physical scanout](logging.md#physical-presentation-evidence),
monitor timing and host focus.

## Parallel sessions

The default command and single-section retries run Catch2 on one private
display. Check the command's exit status and the application evidence in
`build/validation/`. Direct runs have no batch receipt.

Set [`MMLTK_TEST_JOBS`](validation.md#native-test-execution) above one to
let the [scheduler](../tools/driver/native_test_batch.cpp) split an unfiltered
run into four groups. Each has its own display and Catch2 process. Up to
four groups can share the GPU at once. Selecting only
`workspace_wayland_workflows` runs the Screen and Workflows groups.

| Group | Coverage |
| --- | --- |
| Retained | `workspace_wayland_retained` |
| Screen | Workflow sections starting with `live-screen` |
| Workflows | Application, clipboard, allocation failure, keypoints and optional [Scratch](validation.md#encoder-pretraining-evidence) |
| Remaining | Other visible cases |

A fixed camera, port, log or trace destination can serialize a run.
[Comma-separated workflow retries](validation.md#focused-wayland-sections)
start one session per section even with one worker, which runs them in order.

Grouped runs, including those retries, print the [receipt](validation.md#native-test-execution)
path `build/validation/wayland-<pid>-<start>.tsv`. Look under `<receipt>.logs/`
for `completed.tsv`, `<group>.log` and the application's `<group>/` directory.
Each [supervisor](#output-readiness-and-shutdown) records its own evidence separately.

## Live monitor consent

[Routine checks](validation.md#live-screen-capture) use a private portal and
patterned PipeWire monitor on either display. The fixture supplies consent.
Use this opt-in case on an active Wayland desktop with a session bus to
test the actual prompt. Select one monitor.

```sh
./mmltk --test workspace-wayland -- workspace_wayland_screen_portal
```

The [harness](../src/acceptance/tests/wayland/session.cpp) checks preview,
crop editing, inference and portal closure on Stop. Review the
[draw identities](logging.md#live-screen-capture-evidence). This case leaves
desktop pixels out of the evidence.

## Preflight and supervisor fixtures

```sh
./mmltk --test headless-compositor -- /usr/bin/wayland-info
./mmltk --test headless-compositor-tool
```

The first command checks NVIDIA EGL/GL, DMA-BUF import, the Wayland
roundtrip and input capabilities in the [validation image](../docker/Dockerfile.wayland-validation).
The second checks supervisor ownership, timeouts, signals and rollback
without a GPU or camera. Only application acceptance exercises the full
[graphics handoff](gpu-execution.md#shared-workspace-interoperability).

## Output, readiness, and shutdown

```text
Private runtime and socket → Weston + seat → ready → protocol probe
  → selected command → terminate process groups → verify retirement
```

The [supervisor](../tools/wayland/headless_compositor.cpp) opens a 1920×1080
output at scale one. It allows 30 seconds for readiness and 10 seconds
for the probe. Checks own their command deadlines. On exit it sends TERM,
waits five seconds and escalates to KILL if necessary. Compositor loss
or incomplete retirement fails the run.

Query the printed `build/validation/headless-compositor-*` directory with
`./mmltk --logs PATH`. Compare supervisor events with Weston stderr and
the protocol report. The wrapper limits core dumps inside the container.

## Validation input seat

The [seat module](../tools/wayland/headless_weston_seat.cpp) supplies
pointer and keyboard capabilities before Firefox starts. Weston owns
their lifetime after installation. On upgrades, keep builder and runtime
Weston packages aligned and recheck the private ABI and teardown. See
[plugin isolation](build.md#isolated-process-and-plugin-owners).
