# Final Validation focused remediation

The initial full suite is `build/logs/capture-performance-test-all-001.log`, completed with exit 42. Preserve every successful result. The exact initial Wayland invocation followed it and completed with exit 42: `build/logs/capture-performance-test-wayland-001.log` (104 passed, 9 failed, 1 skipped). Rebuild attempt 001 was refused by the active test mutation lock before compilation; attempt 002 found an ambiguous numeric diagnostic array and missing Notification test imports, both corrected. Rebuild 003 passed, runtime `sha256:9ff69230fd4c97812b80c1ebc8d52f24e3f6f45c19468af2a776218aab3c725b`. Focused execution is starting.

## Initial native failures and first corrections

- Annotation unavailable-source recovery: all four generated combinations report image epoch 1 versus expected 2. The case holds the single output read across recovery, so input/document completion cannot overwrite those pixels. Keep exact old metadata while held; after releasing the read, require the newly rendered image with epoch 2. Existing failure counts, history, command settlement, save, and subsequent input checks remain.
- Graphics arena/source record shapes: the withdrawal fixture uses the superseded presentation frontier. Phase 7.2 requires a source session, instance, inclusive source-product cutoff and zero presentation revision. Update the existing valid fixture and retain rejection checks, including rejection of the old presentation frontier.
- Three Presentation source-withdrawal cases: every secondary source constructs a separate FakeImageBackend, but ImageProductBuffer::CopyFromAs rejects a different source/receiver backend. Inject the primary backend into related sources. The unrelated Validation source starts at its own revision 1, not global publication 2; wait for both selected source identity and source revision so the old Explore product cannot satisfy the wait. No production resource checks change.
- Live selection case: ready-before-frame callback order is superseded by the required native wake before control event delivery. Check the admitted model is already installed when the native frame arrives; retain logical revision ordering, eventual control event, exact retained image, generation, catalog and performance checks.
- Four CLI wrapper fixtures (environment logging, explicit logging flags, exec forwarding, GUI tmpfs): fake Docker `run` reports success with empty stdout. The current wrapper requires the new container ID. Return a deterministic ID from the fixture; retain all original argument/environment/mount checks.

These corrections are pending focused execution. No failed case has yet had a remediation-and-validation attempt.

## Required focused invocations after initial Wayland

Use `application-systems` for the failed Annotation, browser, Presentation and Live executables. The revised Presentation wait helper also directly affects diagnostics, unchanged binding retirement, and submitted-observation cases; include these exact cases in that retry. Use `core --executable mmltk_entrypoints_cli_tests` for the four wrapper cases. All changes are test-only and their owning wrapper invocations rebuild them.

Implementation changes require `./mmltk --build` before testing. Do not restart cleanup/tidy or repeat the full `all` or Wayland suites.

## Frontend and tooling first corrections, pending execution

- Preserve the stopped Live image from its paired physical metadata after capture controls advance; keep running capture identity checks.
- Request redraws for a running Live picker before its first image and avoid redraws for static stopped previews.
- Keep a failed Presentation selection settled until explicit recovery, instead of retrying on an unrelated control event.
- On reconnect, stop an inexact suspended viewer request before starting Basic for the newly drawn source/document. Exact suspended requests retain their selected method.
- Existing navigation tests now supply the returned physical publication and draw receipt before expecting an automatic Basic request. Preserve the fixture's metadata before retiring its old physical publication.
- Existing control-disconnect expectations now preserve the foreground and physically drawn preview, as Phase 7 requires. Existing Live Start ordering accounts for the required Presentation selection before Stop.
- Existing Annotation keyboard fixture supplies its native Explore source; independent test iterations reset physical fixture storage rather than installing duplicate metadata.
- Existing Predict fixture supplies a valid content identity. Existing gallery fixture supplies physical metadata matching the complete gallery control state before its exact draw receipt can authorize scrolling.
- Capture-isolation unavailable-stable-route fixture now supplies matching browser/native geometry sessions, retaining diagnostic precedence.
- Existing GPU layout audit fixture now supplies the required two-column wide and single-column narrow precision choices.
- Added opt-in `integration.explore_admission` and `integration.annotation_admission` diagnostics to identify actual rendered acceptance waits. These are diagnostic additions, not a claimed behavior correction.

Initial browser results: JavaScript 201 passed; iced_plot 56 passed; main Rust 771 passed and 16 failed. iced_aw and doctests remain unexecuted after Cargo stopped at the main Rust failure; run them separately. Cleanup/declaration fixtures passed (40/40, 21/21, 15/15, 14/14), native/log-query individual cases passed, headless compositor fixtures passed 21/21, capture-isolation fixtures passed 5/6. Explicit hardware/upstream skips remain unverified and do not constitute performance evidence.

## Initial Wayland failure inventory

- GPU layout audit fixture: corrected wide/narrow column geometry.
- Retained (both routes), Sparse, DPI, probe recovery (all four injected boundaries), Terminal (both modes): AwaitExploreReady. Other scenarios within these cases remain unexecuted after the first assertion.
- Quiet: blocked section passed; quiet and recover stopped at AwaitPointer(2), without the requested edit appearing in native document state.
- Performance: SHM, DMA 60000/1001 and DMA 120/1 reached the wheel-input check, then Settings scroll remained zero.
- Workflows: primary workflows reported an empty native WebSocket message; keypoints stopped at RetainedLive(0); live-screen SHM stopped at TimingReload; live-screen DMA reached finish but its page-owned withheld observer had already been destroyed by a deliberate reload. Other workflow sections reached no failing assertion; scratch explicitly skipped without its opt-in encoder evidence.
- GDR explicitly skipped because its hardware route is unavailable.

The screen observer now finishes and validates its physical evidence before deliberate reload, retains that settled state, and does not query the destroyed page later. This is pending focused rendered validation. The empty WebSocket message is consistent with the opt-in observer retaining a borrowed Wasm byte view across deferred sends; its existing ownership case now grows the Wasm memory while a send is held, pending reproduction before correction.

The focused existing observer test reproduced lost queued bytes in both finish and reset cases (`capture-performance-js-withheld-001.log`, exit 1): after Wasm growth, the deferred byte was undefined instead of 2. Setup-failure restoration still passed. This proves the observer needs owned bytes for delayed sends; ordinary synchronous WebSocket delivery already copies them.

Focused Rust attempt 001 selected the sixteen failures and the directly affected presentation/viewer/Live modules, not the complete suite (`capture-performance-rust-focused-001.log`): 94 passed, 2 failed, exit 101. Preserve the 94 successes. Remaining fixtures: the writable-failure half still expected Train after disconnect, and the gallery physical extent did not match its integer tile dimensions. Corrected the second route expectation and used the existing canonical gallery-image fixture for its atlas dimensions. These are pending retry 002.

The focused capture fixture command was rejected before execution (`capture-performance-capture-fixture-001.log`): the headless fixture returned status 1 for an unknown selector, while the wrapper requires status 2 to continue searching the capture-isolation fixture owner. Corrected that status; existing selectors and suite names remain unchanged. This is not a capture-case remediation attempt.

Build 004 passed: runtime `sha256:208f4b154e3be6cc833a2e37fba1d80aee6956c31d11f926de7648aab27a0aac`. It includes owned deferred WebSocket bytes, the observer settlement before page reload, the two Rust fixture followups, and the selector-routing correction. The production Rust behavior changes passed all selected checks in focused attempt 001.

## Retained focused results after build 004

| Check | Transcript in build/logs | Result |
| --- | --- | --- |
| Annotation unavailable-source recovery | capture-performance-native-annotation-001.log | Passed: 186 assertions, one case |
| Presentation failed/affected helpers | capture-performance-native-presentation-001.log | Passed: 282 assertions, eight cases |
| CLI wrapper four failed cases | capture-performance-native-cli-001.log | Passed: 139 assertions, four cases |
| Last two Rust fixtures | capture-performance-rust-focused-002.log | Passed: two cases; together with focused 001, all sixteen initial failures and all 96 selected cases pass |
| Deferred observer storage/lifetime | capture-performance-js-withheld-002.log | Passed: all three selected cases, including both previously failing memory-growth paths |
| Previously unexecuted iced_aw | capture-performance-iced-aw-001.log | Passed: 134 tests |
| Previously unexecuted app binary tests | capture-performance-app-bins-001.log | Passed |
| Previously unexecuted app doctests | capture-performance-app-doc-001.log | Passed: no doctests present |
| Previously unexecuted plot doctests | capture-performance-plot-doc-001.log | Passed: two tests, one upstream ignored example |

Native browser retry 001 stopped at a missing namespace qualification in the revised fixture; fixed with the direct canonical header and qualified source/session names. Native Live retry 001 stopped on a shadowed local variable in the revised callback; renamed it. These did not execute their cases. Both retries 002 are running, followed by capture-fixture diagnostic 003, focused Sparse/GPU-audit acceptance and a diagnostics-enabled quiet section.

Capture fixture 002 now reaches its owner but reports an expected rejection that did not occur. Its helper previously attributed every failure to its own line. It now carries the calling source location so attempt 003 identifies the exact failing input. No qualification assertion was removed or weakened.

## Continued focused validation

- Browser native retry 002 passed: 62 assertions, one case. Live retry 003 passed both selected cases; retry 002 had stopped at a second shadowed callback variable before running cases. All ten initial native failed cases now have passing focused results.
- GPU layout audit passed in `capture-performance-wayland-explore-001.log`; Sparse still stopped at AwaitExploreReady. Quiet with opt-in diagnostics (`capture-performance-wayland-quiet-diagnostic-001.log`) still stopped at AwaitPointer(2); this is diagnostic evidence, not quiet-mode acceptance.
- Tools build 001 passed. Capture retry 004 identifies line 1168: the same object was passed as baseline and candidate, and pointer identity incorrectly gave both roles the historical native-observation exemption. The comparison now carries explicit role identity; no requirement or assertion changed.
- Sparse archived capture `68-682285125734724`: native placeholder inventory is complete and physical draw reaches the browser, but `integration.explore_slot` was emitted with frame revision zero before the physical offer. Logical control revision stays unchanged after the offer, so the reporter never updates the evidence. Reporting now observes physical image identity independently and uses that image's paired metadata/revision. Pointer/final-grid evidence uses the same physical observation domain.
- Added opt-in Annotation mouse diagnostics and a failure snapshot for the Settings wheel check. No Annotation or Settings behavior change is inferred before these records establish the cause.
- Build 005 stopped at a diagnostic tuple type mismatch (source instance is u32) and a mistaken fixture-reset function name. Both were corrected; build 006 is running. No rendered retry has yet exercised the physical reporting correction.

Build 006 passed; runtime `sha256:95884db150b9d411433f76721281fdc0fbb5da86719ba7fcbc5e0e9095a70b68`. Capture fixture retry 005 passed 1/1 after the explicit-role fix. Rust reporting selection 001 was rejected by Cargo because the multiple filters needed its own `--` separator; no tests ran. The existing reporting test now explicitly exercises a control revision followed by a later physical offer with unchanged control state and requires separate records, preserving the output identity. Focused Sparse, quiet diagnostics and SHM performance diagnostics are running.

- Sparse retry 002 passed: 155 assertions. Its held lane released after the paired physical report; retain this success.
- Quiet diagnostic 002 proves the gesture was scheduled at 3971 ms, before the first Annotation draw at 4006 ms and the requested frame's draw at 4028 ms. Zero Annotation mouse records were admitted; the six pressure records were the earlier Explore click. The acceptance driver now requires the ordinary renderer's exact Annotation draw match before dispatching its gesture, including with logging disabled. Product input admission is unchanged.
- SHM performance diagnostic 001 retained `build/validation/capture-performance/settings-wheel-failure.{png,layout.json,html}`. The PNG shows clipped Settings content and its scrollbar. The burst sent wheel coordinates while the pointer still belonged to the Settings header button. The ordinary inspector scroll path already positions the pointer first; the acceptance burst now uses the existing `inspect_pointer` helper before arming its eight-wheel measurement. All eight wheel events still share one measured tick.

Build 007 passed with runtime `sha256:514edfc1f6444b8a53ba5a13ae16abb645b1fe8519147b7d74e486d710a89457`. Quiet 003 and performance 002 stopped before execution on explicit integer-to-double conversions in the test pointer helper; those conversions are now supplied. The multiple Catch `-c` arguments describe nested sections, so quiet and recover must use separate focused invocations.

Rust reporting 002 passed 13 affected cases and failed one fixture at atlas validation. Its complete-slot gallery now uses the shared layout/image fixture and matching physical dimensions; the later Detail publication uses its own dimensions. Retry only this failed case.

Native metadata profile 001 passed 599 assertions. All 12 products have ten warmed pairs with byte-identical output and zero streamed encoder allocations. Raw projected rows, per-product medians, maxima, paired deltas and unavailable p95/p99 are retained in `native-metadata-profile.json`. This is an encoder microbenchmark; frame-age benefit is not established by these results.

## Build 007 focused continuation

- Rust reporting 003 passed its remaining fixture. Quiet 004 passed 259 assertions; recover 001 passed 573 assertions, including the injected Firefox crash. Performance 003 passed 1,362 assertions across SHM, DMA 60000/1001 and DMA 120/1. Both terminal modes passed in dpi-terminal-probe 001. Preserve these results.
- Saved-selector 001 passed 32 assertions, including both saved checkpoint resolutions and exact one/three-region placements. Native metadata 001 passed 599 assertions.
- DPI and all four probe boundaries progressed to ViewerReconnect, then attempted an automatic viewer intent while the transport was connected but application bootstrap was incomplete. Viewer dispatch now requires the model's Connected state; its existing bootstrap case exercises a draw notification before bootstrap.
- Direct retained 002 reached AwaitExploreNumeric index 1 step 4. The native filter request for the first digit made the numeric widget unavailable, dropping the remaining digits. Filter editing now remains available during its own pending request and the existing desired-filter path queues the latest draft; other native settings changes still block it. Its existing intent-producer test checks repeated edits and the separate Settings block.
- Copy retained 002 still waits for pending-candidate reconstruction. Added gated reconstruction-unavailable reasons and exact Explore detail admission diagnostics; no renderer behavior change is inferred yet.
- Workflows 001 passed 57,702 assertions before a synchronous withheld-callback replay exceeded the WebSocket receiver's 64-record capacity. Existing observer cases extended to 71 queued receives reproduce the burst in js-withheld 003 (two failures). Replay now preserves outgoing FIFO and delivers incoming records through a microtask chain, allowing the existing receiver to drain; js-withheld 004 passes all three selected cases.
- Keypoints 001 progressed past its original retained-frame failure. After crop Undo, the logical state had advanced but physical metadata still described width 321; the next offer, immediately after the failure, had the required width 640. The acceptance driver now waits for matching paired capture identity/region, then still requires the exact image extent and unchanged camera identity.
- Live-screen 001 exposed that both intentional timing-preference remounts happen before capture. Finishing the physical observer at the first remount necessarily had zero frames. Arm its page-owned observer after the second remount and retain its ordinary final validation; no physical assertion is removed.

The product fixes and gated diagnostics above require build 008 before their rendered retries. No cleanup/tidy stage is reopened.

Build 008 stopped on the crop fixture's field name (`LiveFrameGeometry.sampled`, not the logical control's `committed`); corrected against the canonical declaration. Build 009 completed its Rust test compilation but was interrupted by the user-side disconnection (status 143). No queued focused retries started. Resume with build 010, then the two admission cases and remaining rendered failures; retain every earlier pass.

Read-only device inspection after reconnect still finds Elgato 4K X 0fd9:009b at port 2-4 and 10,000 Mb/s. Its current idle delivery setting is now 30/1 FPS; do not reuse the plan's earlier negotiated 240 FPS as a present measurement. Kernel reports 7.3.6-200.fc44.x86_64, RT budget 1000000/1000000 us, and unavailable PREEMPT_RT/isolation/IOMMU markers. Preserve `device-after-reconnect.log` and recheck immediately before each camera comparison. `runtime-environment.log` retains the independent software/GPU-library inventory.

`packaged-metadata-sample.json` retains lossless native-to-browser identity joins from two partial diagnostic captures: 19 complete publication/receive/decode/acquisition matches, all matching payload counts and fingerprints, including successive publications sharing one source allocation. One further native offer has preparation evidence but no received/acquired record before failure. Browser timings are mostly resolution-limited zeros; these samples are not a warmed matched performance comparison.

Build 010 passed. Current immutable runtime: `sha256:5d5213fca18ee89743fd1e14259f6b2320cdaeef36c8ea66ebfd5947d17d9882`. Focused Rust admission tests and rendered retained/DPI/probe/workflow/keypoints/Live-screen retries are queued sequentially.
