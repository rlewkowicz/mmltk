# AGENTS.md

## Navigation

Start with [docs/CONTRACT.md](docs/CONTRACT.md) for architecture and the
[technical wiki](docs/README.md) for source ownership.

| Task | References |
| --- | --- |
| Wrapper and evidence | [Commands](docs/commands.md), [validation](docs/validation.md), [logging](docs/logging.md) |
| Bootstrap, standalone modules, generated artifacts and caches | [Build](docs/build.md) |
| Test progress, receipts and focused retries | [Native test execution](docs/validation.md#native-test-execution), [selectors](docs/validation.md#selection-environment-deadlines-and-debugging), [opt-in timing benchmarks](docs/validation.md#timing-benchmarks) |
| Test authoring and teardown | [Shared fixtures](docs/validation.md#shared-fixtures-and-evidence), [asynchronous work](docs/validation.md#asynchronous-fixture-lifetime), [tool fixtures](docs/validation.md#native-tool-fixtures) |
| Host DMA operations | [Kernel package](docs/gpu-dma.md#package-selection), [enrollment replacement](docs/gpu-dma.md#replacing-an-enrollment), [storage grants](docs/validation.md#device-and-storage-selection) |
| GUI work | [Interaction and presentation](docs/gui-interaction.md), [measured control trees](docs/layout.md). Use the [GUI debugging skill](.agents/skills/mmltk-gui-debug/SKILL.md) for inspection, input, screenshots and focused diagnostics. |
| Studio changes | [Layouts and templates](docs/studio.md), [styles and layout](docs/studio-css.md), [packaged comparisons](docs/validation.md#studio-parity) |
| Model and capability inspection, export and calibration | [GPU execution](docs/gpu-execution.md), [RF-DETR deployment](docs/rfdetr-workflows.md#deployment-precision), [opt-in deployment oracle](docs/validation.md#deployment-conformance) |
| Schema syntax, raw CPD and formatting | [Reflected declarations](docs/reflection.md), [declaration tooling](docs/validation.md#raw-cpd-and-declaration-formatting) |

## Sub Agents

Use subagents only on explicit user request or while executing a specific
`actionplan.md`. [Batch implementation and review](#executing-an-action-plan)
by default. Wait for returns without polling. The main agent coordinates
dependencies, integration and plan updates, and checks remediation plans for
scope and architecture without repeating implementation audits.
[Final Validation](#final-validation-workflow) belongs to the main agent.

After more than three reviewer returns for the same phase, pause that work.
The main agent audits `docs/CONTRACT.md`, phase requirements and affected code in
depth. Resolve needless complexity, incohesive boundaries and duplicated
vocabulary, consider C++26 reflection, then consolidate and complete the phase.

## Optimization

Minimize loops, CPU/GPU transfers, memory churn, blocking and allocations.
Maximize useful parallelism. Prefer appropriate pinned memory and practical
O(1) algorithms. Use compact, well-defined types and task-sized buffers.
Allocate long-lived buffers once and reuse them.

## Platform

Linux only. Spend no effort on macOS or Windows compatibility.

## third_party

You may modify `third_party`. Keep application logic in the application layer.
Preserve vendored build and language policies unless explicitly tasked to
change them. Core toolchain changes do not migrate dependencies. Firefox
retains its cached Clang toolchain and bootstrap sysroot.

## Containerization

Use containers for all builds and execution. Only cleanup may use local
toolchains. Route builds, tests, sanitizers, debuggers, profilers and
containerized diagnostics through `./mmltk`. Add and use missing wrapper
capabilities. Never invoke Docker directly or assume host-relative paths.

## Documentation

After Final Validation and all preceding commits in `actionplan.md` execution,
spawn exactly one fresh astra max subagent. It updates the complete documentation
set against current code, edits only documentation, verifies commands, paths,
formats, behavior, ownership and cross-links against source and tooling, then
reports results. The main agent reviews accuracy, scope and organization and
commits the diff. Do not reopen implementation review, cleanup, builds, tests
or acceptance.

- `README.md` introduces the repository, entry points, quick starts, caveats,
  developer commentary and high-level overviews. Preserve everything above
  the first `## Build` heading verbatim, including spelling, formatting, links
  and technical claims, even in documentation passes. From `## Build` onward,
  correct spelling and formatting while retaining the developer's voice,
  humor and interjections. Link to the handbook and API reference for detail.
- `docs/CONTRACT.md` owns high-level architecture, major application responsibilities,
  cross-repository flow, constraints and critical handoffs. Follow the
  [contract rules](#governing-contract-and-system-architecture).
- `AGENTS.md` covers agent navigation, critical tooling, logging, optimization,
  repository organization, code direction, workflows and gotchas. Describe
  repository, tool and command outcomes. Exclude system-specific implementation
  outcomes and architecture.
- `docs/` explains how to operate and change the codebase, how systems work
  together and why their boundaries matter. Prefer short procedures, small
  diagrams and tables of decisions. Omit historical accounts, past runs,
  migration diaries, code listings and inventories of symbols. Retain the
  commands and file formats a reader needs. Maintain [the index](docs/README.md) by reader task across
  getting started and reference, architecture and frameworks, data and backend
  systems, and engineering processes, validation and operations.
- Document what a type, member or function does at its original declaration.
  Give units, limits, lifetimes and failure behavior where they affect callers.
  Generate the API reference with `./mmltk --docs build`. Link to the source
  owner from a guide. Reuse its contract across forward declarations, generated
  bindings and re-exports. Follow [coverage checks](docs/validation.md#documentation-coverage)
  before publishing. Keep enum lists, signatures and member tables out of the handbook.
- `docs/layout.md` maps measured screens to owners and interaction flows. Distinguish
  observations from conditional behavior. Keep raw screenshots, inspection
  data and review reports under ignored `build/validation/`. Never add or
  commit review reports. Preserve operational caches when removing old docs.

Keep pages terse, readable, current and self-contained. Preserve meaning,
remove run histories and use the smallest coherent hierarchy. Give each fact
one authoritative home and link to it. Link pin and configuration files
instead of embedding Git hashes. Verify facts, names, links and examples
against source, generated artifacts or wrapper help. Never infer architecture
or behavior from old prose.

## Building

First-party C++ uses GCC 16.2 and C++26 reflection. CUDA uses NVCC 13.5,
CUDA C++23, and GCC 16.2 as its host compiler with the unsupported-host
override. GCC 14 only bootstraps GCC 16.2. Explicit ONNX, simdjson, and cppcheck
source builds use GCC 16.2 while retaining their dependency language policies.

Development and runtime own independent Ubuntu 24.04 base stages.
`docker/nvidia-payload.json` is authoritative for both branches' selected
pinned-NGC binary payload, normalized locations, dependencies, and notices.

Bootstrap a missing wrapper using the [build reference](docs/build.md#native-tools-and-checkout-bootstrap).
Use `./mmltk --build` for product builds, `./mmltk --build-tools` for standalone
tools and `./mmltk --tidy-tools` for their analysis. Full builds and tidy
include tools.

In action plans, defer full product builds and tests to Final Validation.
Only narrowly targeted `./mmltk` generation to materialize or inspect
cross-language artifacts may build earlier. Never hand-edit generated Rust
or move it out of the build directory. Fix declarations, generation or build
wiring and regenerate through `./mmltk`.

## Crashes, Logging, and Debugging

Use `./mmltk --logs --help`. Explicit build, test and tidy invocations retain
[wrapper transcripts](docs/logging.md#wrapper-build-test-and-tidy-transcripts).

- Provide granular opt-in JSONL with maximum useful troubleshooting detail.
  Gate nonfatal prints and logs. Disabled diagnostics collect and format
  nothing. Keep normal execution quiet.
- Always report crashes and fatal operation or process failures once on stderr,
  even with diagnostics disabled. Include the component and available error
  or exit status concisely without enabling traces, probes or routine logs.
  Fatal signal reports must be async-signal-safe.
- Prove bugs with tests or gated logging before changing behavior. Crash-dump
  symbols alone are insufficient.
- Query logs with the log tool before raw searches. If diagnosis or proof
  requires raw searches, assign the tooling gap to an astra max subagent or
  update the existing logging-tool agent. During Final Validation the main
  agent fixes it directly. Queries should efficiently highlight matches,
  identities, frames and end-to-end paths in as few calls as practical.
- If the same test failure persists after four evidence-driven fix and
  validation attempts during Final Validation, the main agent diagnoses the
  failure in depth before editing again. Inspect requirements, the full diff,
  attempted directions, focused `./mmltk` evidence, ordinary APIs, system
  boundaries, RAII safety, concurrency and failure propagation. No additional
  executor, diagnostic subagent or reviewer is authorized.

## actionplan.md

Write an executable phased plan for another agent. Confirm paths and line
numbers first. Include a problem statement or goal, Summary, Scope,
Architecture, concrete phases, important files, every expected changed file,
exact actions and locations, risks and post-cleanup concerns. Exclude
user-facing notes, answers, commentary, reminders, repeated `AGENTS.md` rules,
vague directives and inaccessible conversation context.

### Writing an action plan

- Identify dependencies, shared files and handoffs so independent work can
  proceed in parallel. Intermediate states need not compile until Final Validation.
- Omit commit sections and phases. Follow [Git](#git).
- In plan mode, save the final plan as `actionplan.md` before execution.

### Executing an action plan

1. Group phases by shared owners, dependencies and complete cutovers. Keep
   phase IDs and acceptance requirements distinct within each batch. Run
   independent batches concurrently. Aim for ten active subagents when
   capacity and useful work permit. Keep long-running astra xhigh executors
   and give each another ready batch as slots open. Prioritize reviews of
   finished work. Sequence only work that needs a preceding result or cannot
   be edited safely in parallel.
2. Give each batch one executor, an explicit base, file ownership and handoffs.
   Use isolated worktrees for concurrent edits or clearly disjoint paths.
   Coordinate shared declarations before updating consumers. Preserve all
   outcomes, failures and integrations unless explicitly superseded. Trace
   callers, callees, persisted forms and tests before replacement or deletion.
   Preserve compatibility only when explicitly required. Make complete cutovers.
3. Send each finished batch directly to one fresh independent astra xhigh
   reviewer. Supply every phase and the complete diff against its base,
   including new files and relevant changes in adjacent batches. Review all
   phases and their interactions together. Run independent reviews in
   parallel with other reviews and implementation. Reviewers leave
   `actionplan.md` to the main agent and the designated framework auditor.
4. Wait for the full report before returning blockers to the executor.
   Resolve medium through critical blockers. Optional improvements do not
   block closure. Reuse the same executor and reviewer for corrections and
   re-review. The main agent may handle small evidence-driven fixes. Require
   `COMPLETE` for the entire batch, including any changed integration logic.
5. Integrate approved batches in dependency order. Verify the applied diff
   against the reviewed changes. Return substantive conflict resolutions to
   the reviewer. Serialize writes to the authoritative plan and commits.
   Immediately remove all completed phases in the batch in one atomic plan
   update, then [commit the batch](#git). Preserve Goal and Summary, Scope,
   Architecture and scope clarification. Update materially affected remaining
   steps, anchors and handoffs. Replace references to removed phases with
   implemented APIs, owners, artifacts or invariants. Keep only actionable
   detours. Refresh affected executors' instructions when dependencies change.
6. Run the [batched framework audit](#batched-framework-audit). Independent
   work can proceed during the audit. Finish all implementation, review,
   integration and audit follow-ups before entering Final Validation.

Review the implementation against all applicable requirements.

- Compare `actionplan.md`, `docs/CONTRACT.md` and `AGENTS.md` for end-to-end
  continuity, ambiguity, contradictions, vocabulary drift, missing handoffs
  and incompatible requirements.
- Block unrequested behavior loss. For substantial deletions or interface
  replacements, reconstruct the complete prior behavior from implementation,
  callers, callees, persisted forms and tests. Verify each outcome is retained
  or explicitly superseded. Prefer cohesive reuse over partial reimplementation.
- Check runtime behavior and developer-facing boundaries. Extend one cohesive
  system or local component through canonical reflected types. Avoid mirrored
  vocabulary, monolithic owners and passthrough coordination layers.
- For Rust/Iced, verify component ownership and interaction against
  `docs/CONTRACT.md`, relevant docs and source.
- When similar findings recur, stop patching symptoms. Re-read the entire
  system API, reflected vocabulary, concurrency, lifetime, failure and
  integration paths. Require a cohesive correction before closure.

### Batched framework audit

Group related reviewed commits for one independent audit. Cover every main
phase exactly once, including one committed alongside subphases. Audit before
dependent work relies on the resulting framework. Subphase-only commits,
Final Validation and its checkpoints do not trigger audits.

Count distinct changed files and map each phase number and title to its
commit. Spawn one fresh astra max auditor per group without inherited context.
Give it exclusive write access to `actionplan.md` during the audit. It may
edit only that file and must not build, test or commit. The main agent checks
scope and architecture, then batches inserted subphases through the same
execution, review and commit workflow. Recheck affected dependencies, anchors
and handoffs before continuing dependent work.

Use this prompt verbatim, substituting the repository, exact commit list or
range and phase map. Leave the example subphase numbering in the prompt.

> Work as a fresh standalone architecture and action-plan reviewer in
> `<REPOSITORY>`. Do not rely on or request prior conversation context. Read
> `AGENTS.md`, `docs/CONTRACT.md`, and `actionplan.md` completely before acting.
> Audit each complete commit and the combined diff of `<COMMITS>` for
> `<PHASE MAP>`. Check the handoffs between phases. Inspect every changed
> artifact and relevant unchanged caller, callee, dependency, configuration,
> build rule, generated boundary, test, and persisted form. Confirm and report
> the exact changed-file count per commit and across the group.
>
> Find repeated concepts, cross-file change patterns, misplaced ownership,
> hidden coupling, duplicated vocabulary, and boundaries whose blast radius is
> larger than their product responsibility. Treat each affected C++ boundary as
> if it needed C++20-module-quality dependency hygiene, but do not introduce
> modules. Inspect the include, link, schema, generation, and concept
> dependencies as a directed acyclic graph. Identify cycles, reverse
> dependencies, transitive-include reliance, include-order requirements,
> incomplete ordinary headers, implementation leakage, and declarations that
> would not survive isolated compilation.
>
> Propose focused ordinary classes, sealed owners, factories, helpers, reusable
> templates, or canonical C++26-reflected declarations only where they
> consolidate a real shared concept, repeated behavior, or authoritative fact.
> Prefer compile-time structural projection with no runtime lookup or storage
> cost. Keep resource ownership, control flow, and product policy in ordinary
> systems with direct APIs. Reduce future cross-file edits and make ownership
> boundaries enforceable. Do not add facades, passthrough coordinators,
> one-method wrappers, speculative abstractions, parallel registries,
> reflection over resource or execution state, preprocessor-heavy mirrored
> schemas, hidden control flow, or indirection without a measurable
> deduplication, ownership, safety, or blast-radius benefit.
>
> Audit the C++ to generated-Rust boundary for one canonical native vocabulary,
> exhaustive reflected projection and dispatch, stable field identity, schema
> validation, and removal of handwritten member-wise or string-keyed mirrors.
> Keep genuinely visual copy, component state, layout, styling, theme,
> navigation, and interaction behavior owned by Rust and Iced. Treat
> observability, tracing, logging, and correlation as effect-only diagnostics
> unless the audited phase demonstrates a product requirement. Diagnostic
> identities never become ordering, cache-validity, acknowledgement, or
> resource-lifetime state.
>
> Preserve every observable behavior, failure path, integration outcome,
> persisted format, resource-lifetime guarantee, concurrency property, test
> case, widget identity, styling fact, and user-facing function in the audited
> commits. Reconstruct substantial moved, deleted, or replaced behavior through
> its callers, callees, tests, and persisted forms. Reject any simplification
> that silently loses capability.
>
> Edit only `actionplan.md`. Preserve its Goal and Summary, Scope, and
> Architecture verbatim. If the audit demonstrates valuable framework work,
> insert the minimum cohesive executable subphases under the owning main
> phase number (for example, `2.1`, `2.2`) before dependent work or Final
> Validation, even when the main phase has been removed. For each subphase give
> concrete goals, confirmed paths and line anchors, exact actions and
> locations, dependencies, required cases and evidence, risks and handoffs,
> and every expected file. Arrange complete cutovers without compatibility
> layers. Update later phases only where the proposed work materially changes
> their dependencies, anchors, files, actions, or handoffs. If no meaningful
> subphase survives this audit, do not manufacture one; leave the plan
> unchanged and explain why.
>
> Re-read the complete modified plan for internal consistency. Return the
> changed-file count, a concise dependency and ownership assessment, every
> inserted or updated phase, rejected abstractions with reasons, and any
> demonstrated concern that remains represented in the plan.

### Final Validation workflow

Use this workflow only for `actionplan.md` execution. Otherwise run focused
checks for changed behavior and affected boundaries. Full tests, tidy, cleanup
and Wayland acceptance are optional outside plans. [GUI changes](#web-gui)
still require a build and focused rendered validation.

The main agent alone runs commands, diagnoses failures and edits application
code, tests, build wiring, diagnostics, tools, cleanup and tidy. Regardless of
fix size or retry count, never delegate troubleshooting or fixes, create
implementation phases or start or reopen per-fix, phase, cleanup or framework
reviews.

Follow these stages in order.

1. Run `./mmltk --tidy`. Resolve every genuine finding with focused retries.
   After remediation, require a clean complete configured tidy pass. Run the
   initial `./mmltk --build`. Immediately commit outstanding tracked changes
   with the exact message `pre cleanup`.
2. Obtain fresh full reports from every applicable cleanup profile regardless
   of earlier commits or changed files. Resolve all genuine hits. Run a final
   full pass of every profile. Use [inline suppressions](#deduplication-rules)
   only for proven false positives.
3. After clean profiles, run a second full `./mmltk --tidy`. Resolve findings
   with focused retries. If remediation changes code, repeat cleanup. After
   remediation, require a final clean complete configured tidy pass. Commit
   outstanding tracked cleanup and tidy changes with the exact message
   `post cleanup`.
4. From `post cleanup` run the final `./mmltk --build`. Only after success
   run exactly `./mmltk --test all` followed by
   `./mmltk --test workspace-wayland --headless-compositor`. Required feature
   coverage belongs in these suites. Never return to cleanup or tidy after
   the final build.
5. Diagnose and fix failures directly. Rebuild changed product code with
   `./mmltk --build` before testing. Resume only failed tests, directly
   affected checks and unexecuted checks. Broaden coverage only for a proven
   affected boundary or an explicit user request.
6. Validation ends when the final build succeeds and every required test and
   acceptance check has passed, including results retained across retries.
   Commit remaining tracked changes, then complete and commit the
   [documentation pass](#documentation). Do not add a whole-plan review,
   post-validation audit or further validation stage.

Keep focused retries in the failing stage. Resume interrupted sessions from
recorded failures and completed stages. Preserve passing checks, including
individual cases in a failing suite, and finish interrupted work. Use owning
suite executable/case filters and tidy `--file` or `--start-at`. Group targeted
cleanup or tidy paths in one invocation where practical. Never restart full
suites after each fix or rerun `all` or Wayland for final confirmation.
Focused retries cannot replace either required full tidy pass.

## remediationplan.md

The reviewer writes this executable plan for the batch executor. Keep concurrent
remediation plans in their respective worktrees. After the main agent reviews
scope and architecture, the same astra xhigh executor completes and updates
the plan until no phases remain. Only then resume that batch's review.

### Writing a remediation plan

Include a problem statement or goal, Summary, Scope, Architecture,
authoritative review set, findings, concrete phases, important files, every
expected changed file, exact actions and locations, architectural constraints
and post-cleanup concerns. Exclude user-facing notes and repeated `AGENTS.md`
rules. Leave validation and commits to `actionplan.md` and the main agent.
Order dependencies to avoid back-and-forth edits. Compilation occurs in
Final Validation.

### Executing a remediation plan

- Pull work forward for a cohesive cutover. Apply the [action-plan rules](#executing-an-action-plan)
  for behavior preservation, complete cutovers and compatibility, including
  substantial deletions or replacements outside the immediate finding.
- Immediately remove each completed phase atomically. Change only that phase.
  Preserve Summary, Scope, Architecture and scope clarification. Leave only
  actionable steps. Never force-commit `remediationplan.md`.

## Code Churn

Accept churn for performance, cohesive design, class and template structure,
modularity, reuse and smaller change impact. Remove legacy code. Consolidate
repetition in shared helpers, classes, functions, templates, factories or
reflected declarations. Use C++26 reflection for canonical schema derivation
and exhaustive dispatch.

## Code Deduplication

Remove all genuine duplication in scope across files. Give repeated behavior
or data one reusable implementation or canonical declaration. Never install
system dependencies to bypass cleanup or evade either detector through line
compression, respelling, one-method wrappers or passthrough indirection.

- Prefer deleting unused variants over abstracting them. Before extraction,
  search callers for an existing registry, reflected dispatch, factory,
  system or utility.
  Before deleting or replacing artifacts, search the whole repository and
  migrate every caller in one cutover.
- Derive shared member-wise operations through C++26 static reflection from
  one declaration. Member changes propagate without handwritten inventories.
  Prefer compile-time generation without runtime lookup or storage. Dynamic
  reflection, macro registries and runtime type tables require a product need
  for runtime discovery.
- Limit reflection to reusable structural projection. Ordinary classes retain
  clear public contracts, private state, sealed ownership and direct functions.
- For handwritten Rust cleanup run both C++ and frontend profiles. Resolve
  duplication in the owning component. See [cleanup commands and reports](docs/validation.md#deduplication-reports).

### Deduplication rules

- Replace string-keyed dispatch with the canonical typed enum or reflected
  intent. Do not consolidate comparisons into a parallel string table.
- Derive wire, event, and client payload projections from canonical reflected
  native types. Perform one conversion for a genuinely distinct external
  format.
- Reflection-bearing declarations and ordinary systems belong in
  system-colocated self-contained ordinary headers with ordinary sources for
  runtime definitions. Ordinary headers include their complete dependencies
  and contain no module declaration or `import`.
- A target may register one declaration-free, import-free, acyclic ordinary
  surface header for a cohesive family used by at least three independent
  consumers. Narrow consumers include direct declaration headers.
- Materialize reflection through the ordinary header containing the canonical
  type or schema. Publish ordinary types, functions, constants, or genuinely
  reusable template specializations so consumers do not re-reflect types or
  depend on include order.
- Retain a named module for a stable, isolated, cohesive non-reflection boundary
  whose declarations have no ordinary-header duplicate. Delete pure aggregators
  and replaced module routes.
- CMake source registration defines target membership, source and header sets,
  retained modules, includes, compile requirements, and links. Avoid parallel
  declaration inventories and scanners.
- When cleanup changes a module interface, partition, import, exported template,
  or shared test fixture, validate the affected module and directly changed
  importers together.
- Inline suppressions apply only to inspected false positives. Use one
  `// CLEANUP-IGNORE: <reason>` for a single occurrence or the narrowest
  `// CLEANUP-OFF: <reason>` through `// CLEANUP-ON` range. Suppression
  registries, baselines, separate files, file-wide ranges, and macro-wide
  markers are invalid. Never suppress genuine duplication in either profile.

## Git

Sign every new commit with the configured SSH signer. Use Ryan Lewkowicz
<17415445+rlewkowicz@users.noreply.github.com> as sole author and committer.
Verify both identities and the signature before pushing. Stop on signing
failure. Omit AI attribution, generated stamps and co-author or sign-off
trailers. Preserve existing authors when handling other people’s history.

Unless the user explicitly overrides, commit only in `actionplan.md` execution
after each reviewed implementation batch, at the required cleanup checkpoints,
after Final Validation and after the documentation pass. Include all outstanding
tracked changes, even unrelated ones, except unfinished work in parallel
batches. Keep that work isolated until its own review and commit. Leave
non-plan work uncommitted. Never add or commit `actionplan.md` or
`remediationplan.md`.

## Tests

Test `actionplan.md` and `docs/CONTRACT.md` outcomes. Fix implementation. Never fork
production logic, retain test-only fallbacks or weaken required behavior to
pass. Update stale expectations only when requirements supersede them.
Do not add regression tests. Standard tests may cover required behavior,
boundaries, failure handling, resource safety and integration.

- Follow [Final Validation](#final-validation-workflow) for plan execution.
  Otherwise select focused tests for changed behavior and affected boundaries.
- Require `--with-upstream` for external upstream tensor references and
  historical-session preparation. Never generate them in ordinary suites.
  Reuse explicit evidence paths, preserve completed results and remove tensor
  payloads after the last required consumer. See [upstream validation](docs/validation.md#independent-upstream-diagnostic).
- A new `--test all`, even filtered, replaces earlier test runs owned by this
  checkout. [Focused suite names preserve them](docs/validation.md#replacing-an-active-test-run).
- Never add to or run Firefox's suites. Exercise Firefox indirectly through
  first-party suites and packaged application acceptance.
- For hardware failures, narrowly correct the proven cause. Roll back only if
  that failure persists or the test stays stuck at the same point. If a new
  blocker appears, keep the correction and log every boundary needed to
  diagnose it. Use proven facts or captured logs. Never infer a cause from
  unrelated later timeouts.

## Display

The application is Wayland-only. Do not use CPU display or X11 fallbacks.

## Web GUI

Before editing, read `docs/CONTRACT.md`, the relevant GUI docs and owning components.
The GUI uses Rust/Iced and the compiled Studio site.
Keep native facts in canonical C++26 declarations projected into generated
typed Rust. Studio and Rust/Iced own presentation and interaction. Never
duplicate native facts.

- Edit templates and styles in `src/frontend/iced/site/`. Arrange and style
  existing slots with [layout documents](docs/studio.md#add-a-workspace-layout).
  Use typed templates for new controls and actions. Update the [language guides](docs/studio.md)
  for syntax or behavior changes.
- Follow [build timing](#building) in action plans. Otherwise run
  `./mmltk --build` then validate rendered behavior against requirements.
  UI construction alone is insufficient. Use the [unattended Wayland monitor fixture](docs/validation.md#live-screen-capture)
  for routine screen acceptance. [Desktop monitor consent](docs/headless-wayland.md#live-monitor-consent)
  is opt-in.

## Polling and Events

Prefer event-driven execution, callbacks, stop tokens, and blocking waits local
to system-owned workers. Avoid heavy mutexing, polling, arbitrary delays, and
unnecessary blocking.

## Tidy

Follow [Final Validation](#final-validation-workflow) during plan execution.
Otherwise use focused formatting and analysis.

Full tidy includes standalone tools. It formats first-party C/C++/CUDA and
the Rust packages for Iced, Studio and Phone, runs clang-tidy on supported
native translation units and validates reflection and module units through
GCC compiler objects. Native `--file` targets stay within their owning graphs.
Cppcheck is gated off because its parser lacks C++26 reflection support.

For retries, audit the entire prior tidy log. Group failures by cause, fix
the known batch including blocked downstream importers and rerun flagged
files together where practical. Never run `--third_party`.

## Governing Contract and System Architecture

Keep `AGENTS.md` within its [documentation scope](#documentation). Omit
code-specific names and examples except exact operational prompts and log
references. Consult `docs/CONTRACT.md`, relevant docs and owning source for product
structure and integration boundaries.

`docs/CONTRACT.md` is authoritative. Implementation and plans converge toward it.
Change it only for user-intended architecture or product outcome changes.

- State positive desired outcomes concisely with diagrams and a current
  ownership matrix. Cover architecture, browser, UI, GPU, performance,
  failure and shutdown. Keep historical negatives and migration details in
  plans.
- Exclude implementation symbols, call sequences, detailed mechanics,
  per-system algorithms, method and protocol-record inventories, library
  choices, fixed private budgets, temporary migration state, test fixtures,
  callback plumbing, diagnostic layouts and class-private state.

@docs/CONTRACT.md

For desktop presentation, use [@docs/design.md](docs/design.md) and
[@.agents/skills/mmltk-gui-debug/SKILL.md](.agents/skills/mmltk-gui-debug/SKILL.md).
