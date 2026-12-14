# Vulkan copy-engine publication discriminator

Prepared 13 December 2026. The parent campaign subsequently ran the guarded
negative and positive controls: **both directions passed**, with cleanup proven.
This standalone experiment does not pass or replace an NCCL stage.

Hardware evidence:
[result.json](../state/publication-ce-probe-20261213T231019.447267Z/result.json),
started23:10:19 UTC and finished23:10:22 UTC on boot
`ca8c6a7a-6696-4e84-89cd-3022740f8846`. Each positive direction completed32
generations and checked33,554,432 payload words with zero wrong words, guard
errors, timeouts, or sequence errors. Each negative direction detected all
1,048,576 deliberately stale words, then verified the late payload and guards.
Queue family1 reported flags12 (transfer+sparse, without graphics/compute).
Source and destination owner memory flags were1 (device-local, non-host-visible).
Both cases reported complete cleanup. No native collective has been qualified by
this result.

The probe asks whether payload and publication tail copied by one Vulkan
transfer-only queue into one destination VRAM allocation become visible in the
required order to a CUDA kernel on the destination GPU. It complements the
successful SM-store publication probe without repeating its peer-store method.

## Implemented path

- Each direction allocates source and destination VRAM through Vulkan using only
  `DMA_BUF` export. Both owners require `DEVICE_LOCAL` and reject `HOST_VISIBLE`.
  Export/import compatibility and dedicated-allocation requirements are checked
  before submitting initialization work.
- Each GPU imports only its **own** allocation into CUDA through the reviewed
  local DRM/RM sequence. Object identification must return local NVKMS. The
  source GPU never receives a CUDA pointer to the destination allocation.
- A source-local CUDA kernel generates every payload word from index,
  generation, and direction, plus the eight-byte tail. Vulkan imports the
  destination DMA-BUF and copies source-local payload and tail with
  `vkCmdCopyBuffer`. No payload or tail bytes are generated/staged by the host.
- The queue must advertise `TRANSFER` with neither `GRAPHICS` nor `COMPUTE`.
  Its family and flags are recorded. This identifies a Vulkan transfer-only
  queue; it is not a hardware trace of NVIDIA's internal engine assignment.
- The positive command buffer acquires the local source from `EXTERNAL` and
  peer destination from `FOREIGN`, copies payload, applies a transfer-write to
  transfer-write execution/memory dependency over the destination buffer, copies
  the tail, and releases both resources. Both writes use the same queue and
  destination allocation. No copy reads the imported destination.
- A receiver-local CUDA CTA first verifies poison, zero tail, and both guards.
  It then polls the owner-local tail with volatile loads and verifies every
  payload word and both guards before releasing one host-metadata acknowledgment.
  There is one outstanding generation. Defaults are 4 MiB, 32 generations,
  both `01:00.0 → 09:00.0` and `09:00.0 → 01:00.0`.

The deterministic negative control copies only tail1, withholding destination
payload writes until the receiver acknowledges its stale-data check. Every
payload word must still be poison. It then copies the correct payload and tail2;
the receiver must independently verify the late payload and guards before
cleanup. A negative-control exit0 means the deliberately bad publication was
detected, never a qualification pass.

## Bounds and cleanup

Receiver waits default to1 second, cannot exceed2 seconds, and share an8-second
GPU timer budget. Source generation is finite fixed-size work; its host stream
query loop has a2-second cap. Active direction completion and cleanup share a
12-second host deadline. Each Vulkan fence wait is capped at2 seconds and further
limited by the active deadline. No device/queue/stream synchronize or idle-wait
helper is called.

Unknown submission/completion, a driver error while work is active, or deadline
expiry emits `COPY_ENGINE_PUBLICATION_UNSAFE`, exits4, and does not explicitly
free allocations underneath unknown work. Only confirmed CUDA completion and
Vulkan fence completion allow cleanup. Foreign Vulkan imports are destroyed
before their owner allocations. Reacquisition during cleanup is itself bounded.
Individual driver entry points can still hang; the campaign's external watchdog,
quarantine, kernel-health checks, and stock recovery remain necessary.

The result uses the existing `PUBLICATION_RESULT` fields and adds
`transport=vulkan_copy_engine`, `sender_mapping=vulkan_dma_buf`, source memory
flags, queue family/flags, and explicit same-queue/allocation fields. Successful
positive completion emits `COPY_ENGINE_PUBLICATION_PASS`; the deliberate
negative case emits `NEGATIVE_CONTROL_DETECTED`. Results are emitted only after
cleanup. The parent wrapper additionally validates both directed pairs, complete
word/guard counts, late-negative completion, and the selected transport.

## What the APIs establish

Documentation was checked online and through Context7 on13 December2026 against
the installed Vulkan1.4.341 headers and CUDA13.5 toolchain. Vulkan requires
explicit execution/memory dependencies and external ownership transfers.
`EXTERNAL` denotes the same underlying device/driver; `FOREIGN` can represent a
different device. These are the barriers used here.
[Khronos synchronization specification](https://docs.vulkan.org/spec/latest/chapters/synchronization.html),
[foreign queue-family extension](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_queue_family_foreign.html).

**There is no portable external-memory correctness claim.** The published
`VkImportMemoryFdInfoKHR` contract includes a same-physical-device requirement;
the foreign VRAM mapping here depends on the campaign's patched driver.
Concurrent receiver-local CUDA polling while another GPU's Vulkan queue writes
the allocation also does not establish the standard exclusive-ownership and
external-semaphore handoff protocol. Queue barriers cannot turn that experiment
into a formally synchronized cross-API protocol. A physical pass establishes
only the observed bounded pattern for this hardware/driver configuration.
[Vulkan fd-import contract](https://docs.vulkan.org/refpages/latest/refpages/source/VkImportMemoryFdInfoKHR.html),
[NVIDIA external-resource interoperability](https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/graphics-interop.html).

An importer memory-type flag may describe a remote aperture; it is recorded and
does not permit host mapping or replacement allocation. The actual source and
destination owner allocations remain strictly device-local and non-host-visible.
No host-payload fallback exists. No result proves peer reads, all-to-all transport
correctness, or the remaining campaign stages.

## Build and offline checks

Source files:
[probe](../probes/copy_engine_publication.cu),
[Vulkan helpers](../probes/copy_engine_publication_vulkan.h),
[isolated builder](../scripts/build-copy-engine-publication-probe).

Final candidate at handoff:
`build/copy-engine-publication-dc2c2f25410dc35f21ac`, exposed through
`build/copy-engine-publication-candidate`. The builder records input hashes,
toolchain, command, compiler log, ELF dependencies, and SASS. It builds sm86 and
sm89 with CUDA13.5.37/GCC16.2.1. It does not execute the binary or change active
NCCL libraries/build candidates.

Completed offline checks: `bash -n`, ShellCheck, warning-free dual-architecture
compilation, ELF/SASS inspection, input/artifact hash verification, and parsing
the46-field emitted JSON format against the wrapper's required keys. Source
inspection confirmed no host payload copy/map, CUDA foreign mapping or sender
kernel, peer-buffer copy source, or unbounded synchronization helper. The source
generator's SASS contains local stores and a system fence; receiver SASS contains
strong/volatile local loads. These offline checks are separate from the
subsequent parent-run hardware controls recorded above.
