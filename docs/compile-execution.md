# Compilation execution and working storage

A Directory compile owns a fixed sequence of numbered samples. A benchmark
compile discovers images and labels independently. Both share CPU admission,
pinned storage and output settlement within a session. The [loader](datasets.md#loading-a-compiled-file)
has a separate reader pool.

```text
 source → inspect header → decode and resize ─┐
                                              ├─ join by identity → seal → publish
 labels → parse and validate → encode ────────┘
             shared CPU slots and pinned storage
```

## Owners and ready work

- [Directory](../src/backend/data/compiler/dataset_compiler.cpp) keeps numbered
  slots. Fix a malformed pair before retrying.
- [Benchmark](benchmark-datasets.md#overlapping-acquisition-labels-and-pixels)
  joins arrivals by source and generation. Check exclusions and repaired
  membership in the manifest.
- [Execution](../src/backend/data/compiler/execution/compile_execution.cpp)
  admits work, resumes dependencies and joins owners on interruption.
  Keep I/O waits outside compute tasks so unrelated work can advance.

### CPU scheduling

The scheduler prefers physical cores. When capacity permits it protects
one lane per live class of work, then shares spare lanes at task boundaries.
Under pressure, ready work can pass a blocked request. The scheduler tracks
aged requests so a stream of small tasks cannot indefinitely displace a
large one.

### Selective readiness and resource pressure

A parked task keeps the inputs and completion state it still needs, releases
its compute lane and resumes on a relevant change. Use the
[trace](logging.md#benchmark-compilation-traces) to identify the blocked resource.

| Symptom | Check first |
| --- | --- |
| Ready queue grows while workers are busy | CPU placement, active classes and duration of individual tasks |
| Most workers idle with work outstanding | Dependencies, available descriptors, pending reads and writes |
| Allocation waits despite free bytes | Largest contiguous eligible region, outstanding aliases and protected completion space |
| Activity pauses at a large image | Decode dimensions, resampling scratch and exceptional storage admission |
| Interruption appears slow | Outstanding borrowers and physical I/O completion |

## Fixed pinned arenas

The [planner](../src/backend/data/compiler/execution/compile_workspace.cpp)
combines shared source windows, reserved completion space and reusable worker
storage. The normal budget scales between 256 MiB and 6 GiB. The planner
accounts for actual image geometry and [sampling method](datasets.md#rgb-resampling-methods).
[NUMA placement](gpu-execution.md#device-and-numa-placement), prefaulting and
pinning must succeed before workers borrow memory.

For a legal request larger than any compatible region, the session drains
unrelated transient work and admits one additional arena. The normal backing
stays pinned. Measure exceptional storage, retained products, library memory,
mappings and filesystem cache separately when diagnosing peak usage.

## File preparation and settlement

The [storage ledger](../src/backend/data/storage/storage_reservation.h)
accounts for promised growth per destination filesystem. Other processes
can still consume free space. Leave room for the old destination, staging,
cache growth and final metadata.

Workers write disjoint pixel ranges. Annotation writes for one slot
serialize and retain their input through completion. The
[split writer](../src/backend/data/storage/compiled_slot_storage.cpp)
drains users, writes the index and header, syncs and checks the staged file.
A full pixel counter can therefore precede publication.

### Filesystem publication

| Output | When it becomes visible |
| --- | --- |
| Directory format 12 CLI | Each sealed split publishes independently |
| Tensor13 | The coordinator commits after immutable shards settle |
| Benchmark or desktop dataset | Both splits settle before directory publication |

Keep staging and destination on the same filesystem. The
[publication owner](../src/common/io/path_publication.cpp) protects a
new occupant and requires overwrite permission to exchange paths. A failed
parent sync triggers rollback. A cleanup warning after a successful commit
leaves the new output valid. Preserve [pending Tensor13 generations](gpu-dma.md#storage-and-tensor-layout)
for recovery.

## Progress delivery

The [observer](../src/backend/data/compiler/execution/detail/compile_progress_delivery.h)
coalesces ordinary changes over 100 ms. Lifecycle and repair updates can
arrive immediately. Producers continue while the UI catches up. Inspect
[all three tracks](benchmark-datasets.md#reading-compilation-progress) and use
the terminal result to decide when to open the artifact. For performance
comparisons, [measure through sync](benchmark-performance.md).
