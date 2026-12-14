# Consumer GPU data platform

The goal is an image-learning workstation with dependable ingestion, tensor
movement, training, detection and model serving. The desired fast paths keep
payloads out of host RAM where the complete producer, driver and consumer path
can support it. Small command descriptors, indices and completion metadata may
remain on the CPU. A successful allocation, advertised capability or fast GEMM
is not evidence that a payload bypassed host RAM.

This is the implementation and qualification plan for this machine. Experimental
routes below are **prepared, not qualified**. A one-time diagnostic boot is now
scheduled at the user's request: bounded checks run before automatic graphical
login. No reboot or new driver load has happened yet. Drives remain attached.
See [the boot procedure and recovery](docs/boot-test.md).

## One platform, separate responsibilities

```mermaid
flowchart LR
    D[Compiled image datasets / model weights] --> S[Storage reader]
    C[Elgato 4K X] --> U[USB DMA importer]
    S --> V[3090 Ti VRAM and buffer leases]
    U --> V
    V --> P[GPU preprocessing]
    P --> T[Native RF-DETR training / detection]
    V <--> N[Qualified NCCL or CUDA adapter]
    N <--> G[4070 SUPER: optional worker]
    W[Model artifacts] --> I[vLLM / Ollama / TensorRT]
    T --> W
    H[Explicit host-staged fallback] --> V
```

The arrows describe the target architecture, not a claim that direct storage or
capture DMA already works. The 3090 Ti is the main worker; the 4070 remains the
desktop GPU and is an optional separate worker or communication peer. The two
VRAM capacities do not automatically become one 36 GB allocation. Per-rank model,
activation and KV-cache capacity still matters.

## What each layer supplies

| Layer | Reused binaries / minimal changes | Current evidence and next gate |
|---|---|---|
| GPU compute | Fedora NVIDIA core driver; NGC CUDA, cuDNN, cuBLAS, TensorRT, PyTorch | Native/container FP16 and BF16 checks passed on both cards; tensor firmware unlock awaits first boot and comparison |
| VRAM export/import | Rebuild only `nvidia-drm` against exact installed core modules | Built and symbol/hash checked; scheduled diagnostic boot explicitly enables both exporters; standalone capture loading defaults to 3090 only |
| NCCL communication | Downloaded `nccl-vramshare` library; ordinary frameworks remain prebuilt | Matching source now cloned and inspected; small upstream test compiled; route and correctness tests await clean boot |
| General CUDA interoperability | Two small VRAMShare CUDA/NVML forwarding libraries | Built against the installed driver exports; not enabled; Intel/Ada compatibility remains experimental |
| USB capture into VRAM | Small USB importer plus Vulkan receiver | Built; no host payload buffer in the proposed bulk-IN path; actual writes, ordering and complete-frame assembly unverified |
| Dataset loading today | Existing native compiled dataset index, reusable buffers and asynchronous upload | Working host-staged baseline; current GDRCopy path is a CPU copy from page-cache memory, not disk DMA |
| Disk into VRAM | Small read-only NVMe importer reusing the installed driver; DMA-BUF Vulkan receiver | Built for current kernel; two 4 KiB reads/drive scheduled; hardware unverified and Btrfs file path still missing |
| Model serving | Independent digest-pinned vLLM and Ollama images | Latest releases resolved; launch plans prepared; these images have not been fetched or model-qualified |

## Communication: use the patches for their actual purpose

The guide's own `which-setup.py` selects VRAMShare for this Ampere + Ada pair.
Its full NVIDIA kernel-module P2P fork is not the selected route. The relevant
stack is the small DRM exporter plus **either** patched NCCL or the CUDA adapter.
The [source review](docs/communication-review.md) records the implementation,
ordering constraints and exact source locations.

NCCL is a central component, not an optional speed tweak: it can carry gradients,
activations and collectives directly through imported VRAM while leaving PyTorch
and vLLM binaries unchanged. It does not make a storage controller or capture
driver accept GPU memory. Those producers need their own importer.

Prepared commands, from this directory:

```sh
./scripts/build-communication
./scripts/qualify-communication baseline --plan
./scripts/qualify-communication fork-host --plan
./scripts/qualify-communication vram --plan
./scripts/qualify-communication direct --plan
./scripts/qualify-communication cuda-layer --plan
```

Without `--plan`, the runner refuses a kernel that has recorded an Oops. It
never loads a module. Experimental modes also require both GPU exporters already
enabled in a controlled driver trial. The automatic diagnostic boot enables both;
the capture runner reuses that pinned module. Its standalone loading default is
only the 3090 and would not suffice for two-GPU qualification.

The full matrix checks five collectives, both FP32/BF16, one process and one
process per GPU, and every output element at sizes 1 KiB through 16 MiB over
repeated changing inputs. It saves the command, library inputs, inventory, boot
identity, kernel log, route and result. The default pair check stays enabled.
`via SHM`, network fallback, missing rank/size evidence, wrong values and kernel
errors fail a direct-transfer qualification. `--quick` is explicitly partial.
These checks still need application numerics, throughput, cancellation and soak
tests before a transport becomes a production default.

## Storage: two separate targets

**Dataset and weight loading now:** use the application's compiled immutable
records, coalesced extents, bounded prefetch and reusable pinned upload slots.
Measure cold and warm loads separately. Keep preprocessing on the GPU where it
helps, but account for any CPU decode or host-resident compressed input. DALI's
mixed JPEG decoder is useful GPU preprocessing; it is not itself proof of
storage-to-VRAM DMA. vLLM's asynchronous/streaming weight loaders similarly need
their underlying transport measured.

**Actual NVMe-to-VRAM:** upstream 7.4-rc6 supplies a block-device DMA-BUF path;
the cloned experimental branch also supplies iomap and ext4/XFS file paths.
Neither supplies a complete Btrfs importer. Our four NVMe devices form the mounted
multi-device Btrfs filesystem. We cannot treat it as supported or assign any of
those drives to a guest. A loopback ext4 image on Btrfs is useful for API and
ownership tests, but does not establish direct physical NVMe-to-VRAM DMA.

A smaller first hardware test is now implemented for the installed 7.3.6 kernel:
one restricted NVMe module and a Vulkan receiver, using the existing controller
queues. It needs neither the newer io_uring ABI nor a complete kernel build.
Two 4 KiB reads per drive are scheduled for the diagnostic boot; no physical
result is claimed yet. See [implementation and evidence rules](docs/storage.md).

The storage work package is:

1. The source inspection is complete: current 7.3.6 lacks the registration
   interface, upstream 7.4-rc6 has no Btrfs registration operation, and the cloned
   patched 7.3 branch adds ext4/XFS but not Btrfs. Our data profile is SINGLE;
   aligned checksummed and NOCOW host-I/O fixtures both passed. The remaining
   registration, per-NVMe mapping and lifetime work is in [docs/btrfs.md](docs/btrfs.md).
2. Prototype ownership, registration, alignment, fixed-buffer lifetime and
   cancellation in a VM or scratch-file harness. Emulated storage is a software
   test only. Never write raw mounted devices.
3. Implement or obtain an exporter + Btrfs importer combination, or qualify a
   separately available supported filesystem target. No such target exists on
   the current four-drive layout. No repartitioning is planned.
4. Validate **disk read into GPU** and **GPU write to disk** independently: the
   former asks the controller to write GPU memory, the latter to read it. The
   Intel peer-read limitation must not be generalized into an unmeasured verdict
   for the other direction.
5. Prove byte integrity, payload residency, no compatibility fallback, I/O trace
   and errors, then measure throughput and CPU cost against normal loading.

The official cuFile/GDS support matrix places these GeForce cards in compatibility
mode, matching the current local diagnostic. That describes the packaged path;
it does not settle what a separately patched importer can do.

Storage source entry point:
[experimental Linux DMA-BUF I/O stack](https://knlp.io/io-uring-dmabuf-linux.html).
Its pinned LMCache/NIXL/vLLM integrations are follow-on consumers; their existence
does not imply that the current filesystem or exporter has passed qualification.

## Capture: complete the producer-to-consumer path

The prepared harness tests only Elgato bulk-IN writes into the 3090's BAR1-backed
allocation, without moving the USB controller or any drives. A successful raw
transfer is the first gate, not a completed capture backend.

After that gate: validate UVC headers and payload boundaries, assemble complete
frames on GPU, retain timestamps and error flags, and import the same allocation
into CUDA. Establish visibility before CUDA reads it. Keep the buffer lease until
both USB completion and the last CUDA consumer have retired. Test cancellation,
USB errors, short frames and unplug/restart before connecting it to Live.

Acceptance is complete-frame correctness and capture-to-inference p50/p95/p99
latency under load, with no lost leases, unintended host staging or corruption.
The existing staged UVC path remains the measured comparison. The current boot's
capture fault must be cleared before either path is tested again.

## Native application ownership

`cplusplusloader` remains the owner of its data catalog, compiled record format,
RF-DETR implementation, training, inference, export and live frame lifetimes.
This platform supplies qualified drivers, binaries and transports. It does not
replace the custom RF-DETR pipeline with upstream Python training.

Integration should add a provider behind the existing prepared-batch and live
input ownership boundaries. Each allocation/lease needs a GPU UUID, producer,
format and stride, payload residency, ready event/fence, consumer-retirement
event, cancellation state and actual transport. The admission result must say
when a requested direct path is unavailable. Explicit fallback is acceptable;
mislabeling it as direct DMA is not.

Keep annotation/index parsing on its existing coordinator and distribute record
IDs to workers. Do not replicate the dataset catalog or create a second owner of
frame buffers. Use the app's `./mmltk` for every app build/test. Its candidate NGC
manifest is prepared separately; moving its LibTorch ABI requires rebuilding
the application's own targets, not PyTorch or CUDA.

## Serving, preprocessing and updates

Native NGC libraries are already available through `./gpu-stack native`.
vLLM/Ollama get independent prebuilt runtime versions rather than overwriting the
native app's Torch/CUDA dependencies. Initial serving uses one explicitly chosen
GPU; multi-GPU serving follows communication and model validation.

```sh
./ml-platform discover
./ml-platform status
./ml-platform fetch vllm
./ml-platform plan vllm --model /absolute/path/to/local/model
./ml-platform plan ollama
# After clean-boot/runtime/model qualification, 'run' executes the same plan.
```

`plan` does not start a server. Prepared listeners bind localhost and cache model
assets in this repository's ignored state directory. No model was downloaded.
The current versions and immutable image digests are in `state/serving-candidate.json`.
For native vLLM, use its matching prebuilt wheel environment separately; injecting
an arbitrary newer NGC Torch into it is not a supported ABI shortcut.

The update unit currently automates the **NGC core only**. It discovers, downloads,
extracts, checks native/container execution, and atomically changes the active
prefix. A failed candidate leaves the old prefix. The serving candidates need
separate model qualification; discovery does not promote or restart them.

| Change | What must be rebuilt or requalified |
|---|---|
| NGC userspace update | Reuse/extract binaries; core checks; app ABI rebuild when its pin changes; invalidate application/transport performance evidence |
| NVIDIA driver update | Matching packaged driver family; small DRM module; CUDA/NVML adapters against exact new exports; rerun all enabled route checks |
| Linux kernel update | Packaged kernel/modules; small DRM/USB/NVMe modules; review private NVMe contract and importer ABI; repeat DMA tests before enablement |
| NCCL fork update | Download/checksum binary; relink tiny probe if its API requires it; repeat integrity, ordering, graph and application tests |
| Experimental storage ABI | Coordinated kernel/importer/consumer build; potentially one kernel build; no framework rebuild unless that consumer requires an extension |

Production promotion requires stable application accuracy, known transport,
bounded memory, timeout/cancellation recovery, long-running concurrent workload
tests and a retained rollback version. Compile success and a short benchmark are
preparation evidence, not an enterprise-reliability claim.

## Execution order after a clean boot

1. The scheduled boot pins matching drivers and runs native compute, tensor
   unlock, Btrfs host-I/O, capture, raw NVMe-to-VRAM and short NCCL checks before graphical login.
   It has an eight-minute service limit plus bounded cleanup. Timeouts or kernel
   errors stop further GPU checks; ordinary failures are recorded.
2. Review the evidence after the desktop starts. Short boot tests do not replace
   the full communication matrix, application numerics, sustained capture or
   real storage qualification. Later boots return to the normal graphical entry.
3. Prove complete-frame capture and run full communication qualification for any
   mode whose first checks passed. Record the app's actual staged baseline too.
4. Add the qualified capture/communication providers to the native app; benchmark
   model accuracy and latency before selecting defaults.
5. Review the raw NVMe hardware result, advance storage through the Btrfs
   integration work package, and connect a qualified file reader to the same
   batch interface.
6. Add model serving, quantization, KV-cache movement or offload only when the
   selected model benefits. Measure end-to-end, not just PCIe transfer rate.

No reboot, new driver load or disk handoff was performed during this pass.
The root-owned boot service is installed but gated to the diagnostic command-line
flag. No experimental transport has been promoted into the native app's defaults.
