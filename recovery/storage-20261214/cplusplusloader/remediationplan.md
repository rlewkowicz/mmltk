# Enforce the distinct-forward inventory limits in the comparison

## Goal and summary

Prevent a selector experiment from qualifying an impossible exact population when the current report contradicts the physical analysis mapping’s limits. Preserve the independent availability of historical ages and readable clock origins.

## Scope

Change only the lightweight analysis coverage declaration, the analysis window’s capacity relationship, the standalone comparison and its existing one- and three-crop cases. The required paths are `src/backend/media/live/analysis_duration.h`, `src/backend/media/live/live_analysis_measurement.h`, `tools/runtime/capture_comparison.cpp` and `tools/tests/test_capture_isolation.cpp`.

## Architecture

The isolated analysis extension owns the fixed provider and display inventory bound. Its lightweight declaration can expose this compile-time fact to standalone tools without measurement storage, model or GPU dependencies. The comparison owns report qualification and the status-2 unavailable outcome. The v2 base, all mapped bytes and the producer and report algorithms stay unchanged.

## Authoritative review set and finding

Use `actionplan.md` Phase 10.2, `CONTRACT.md`, `AGENTS.md`, `build/validation/capture-performance-execution/phase10_2-preparation.md` items 2, 3, 6 and 7, `phase10_2-main-preparation.md` and `phase10_2-review-return1.md` in that directory. The review compares the full working diff with `45927e31d1856c0f9e3202dcda678c74ed05d829`.

The writer at `src/backend/media/live/live_measurement.cpp:78–111` can store 2,048 providers and presentations. The reader at `src/acceptance/tests/wayland/performance_audit.cpp:1011–1020` invalidates the join when either limit is exceeded and reports overflowed distinct counts as a lower bound. The wrapper accepts an exact display count of 2,049 or provider count of 2,049 with a false overflow bit. It also accepts contradictory exact and lower-bound claims together.

## Risks and post-cleanup concerns

The provider and presentation populations can differ. Never cap distinct observations by the number of providers, or by either v2 quality count. Keep the origin subset and missing-source arithmetic safe and preserve the wrapper’s first diagnostic for combined crop faults. Do not change physical feedback, ownership, acquisition, UI proof or persisted layouts. The existing wrapper and mapped-report cases remain in Final Validation.
