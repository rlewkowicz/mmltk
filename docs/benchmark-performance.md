# Benchmark performance

[Wiki index](README.md) · [Profile commands](validation.md#data-compilation-and-resampling-profiles) · [Execution and storage](compile-execution.md) · [Recipes and caches](benchmark-datasets.md)

For GPU measurements, see [RF-DETR Nano on the RTX 3090 Ti](#rf-detr-nano-on-the-rtx-3090-ti).

## Benchmark compiler performance

Use the opt-in `data-profile` runner to measure production owners. Ordinary
suites do not compile a complete benchmark dataset. Commands, options, fixture
bounds, and trace selections belong in the [profile reference](validation.md#data-compilation-and-resampling-profiles).
Raw samples, comparisons, and review reports belong under ignored
`build/validation/`; they are local evidence rather than current product facts.

### Choose the measured boundary

| Mode | Boundary and interpretation |
| --- | --- |
| `Compile` | Directory preparation, STB decode/resize, labels, output, and finalization |
| `Pixels` | Benchmark decode/resize/store into memory; excludes file publication and recipe work |
| `Resample` | Resize/store from retained decoded RGB; excludes decoding from timed work |
| `Pipeline` | Bounded benchmark image/label publication, file services, output, and finalization; Archive input instead isolates archive transport |
| `Coconut` | Complete recipe through publication, with Stock validation and dropped-mask recovery; every warmup/repetition compiles the full population |
| `Loader` | Compilation followed by sequential, shuffled, and overlapped CUDA loading |

Select the smallest boundary containing the suspected cost. Use a complete
Coconut run only for an explicitly requested full-recipe measurement: it can
acquire or repair large source caches and produce large compiled files.
`--num-images` does not limit Coconut. A single complete measurement uses
`--warmup-runs 0 --repetitions 1`.

### Matched comparisons

Retain these facts for both sides:

- Exact source/build identity, command, encoded-input hashes, geometry/order,
  resize policy, worker count, and input/output custody.
- Eligible CPU/core identities, SMT siblings, core types, and frequency policy
  from the [read-only topology diagnostic](gpu-execution.md#read-only-capability-inspection).
  Equal affinity masks spanning different core types do not establish equal
  placement. Record concurrent host work and cache conditions.
- Setup, warmups, every measured sample, production, finalization, and sync;
  keep noisy/slower samples. Reverse execution order for disputed results.
- Exact output/live-payload checks, failure outcomes, trace selection, and
  fixture limits. Pixels/Resample timing relies on independent numerical
  tests for output correctness; a throughput result alone is insufficient.

Measure untraced throughput separately from selected aggregates and full causal
traces. `--trace-file` enables collection; `--trace-prefix` limits demand but
selected aggregates still incur collection/delivery cost. Use the
[log query tool](logging.md) to inspect captures.

### Interpret counters

| Observation | Meaning and limits |
| --- | --- |
| Task body CPU/wall sums, ready waits, callback/lock sums | Overlap across workers and phases; they cannot be added to an elapsed-time budget |
| Task CPU divided by elapsed time | Accounted task core-equivalents, excluding unattributed controller, scheduler, callback, and file-service CPU |
| Worker creation/retirement | Pool lifetime; idle selector wakes are separate scheduling work |
| Allocation requests/bytes | Requests within admitted reusable storage; neither OS allocation count nor peak memory |
| Normal pinned arena bytes | Retained [arena budget](compile-execution.md#fixed-pinned-arenas), excluding exceptional storage, retained products, library controls, file cache, and other process memory |
| Logical output/source bytes | Format extent or memory work; neither physical disk/network traffic nor bandwidth |
| `benchmark.split_sync.completed` | Reports the staged split's logical file length and elapsed data-sync time. The length includes unused extents. |
| Archive replay bytes | Decoder cursor work; not physical disk-read bytes |
| Wrapper range requests versus syscall counters | Different units; compare like with like |
| Completion gaps | Captured image-completion intervals; not UI frame time or proof that shorter stalls never occur |
| Bounded speedup | Applies to the measured inputs, geometry, custody, and boundary; full-recipe speedup needs a full-recipe measurement |

A Btrfs mount compression setting does not prove
that preallocated output extents are compressed. A lower operation count needs
matched elapsed-time evidence before being described as a throughput gain.

### Production constraints

Attribute work to its existing owner before changing execution. Preserve:

- [Source membership, annotations, repair, and provenance](benchmark-datasets.md),
  including healthy partial labels and valid backgrounds.
- [Indexed storage and publication](datasets.md#payload-placement-and-publication),
  including exact geometry and masks, stable pixel addresses, bounded workspace
  and preservation of previously published output on failure or cancellation.
- [CPU admission, event-driven readiness, pinned storage, and physical custody](compile-execution.md).
  CPU compilation stays on the shared CPU execution path; retained state and
  batching cannot add an unaccounted pool or wait for a batch to fill.
- Independent [numerical resampling rules](datasets.md#optional-perceptual-downscaling)
  and [functional compiler coverage](validation.md#benchmark-compilation-evidence).

Current mechanisms include reusable scheduler records, demand-gated diagnostics,
exact-length label writes, exact CPU quantization, useful-custody archive
retention, generation-valid annotation reuse, and bounded ready-row gathering.
Their owning references specify behavior; no historical measurement is a
current throughput, GPU benefit, peak-RSS, or complete-validation guarantee.

## RF-DETR Nano on the RTX 3090 Ti

The [README comparison](../README.md#compute-normalized-comparison) uses the
first completed epoch on a single EVGA GeForce RTX 3090 Ti FTW3 Ultra (24 GB)
with an AMD Ryzen 7 7700X. The host ran Ubuntu 26.04.1, Linux
`7.3.0-rc3-mmltk` and NVIDIA driver 620.73.04 with `gpu_unlock` loaded.
The [container payload](../docker/nvidia-payload.json) supplied CUDA and PyTorch.

### Training and validation

The run fine-tuned RF-DETR Nano at 384 × 384 with [FP16 mixed precision](rfdetr-training.md#execution-precision),
selective compilation, fused AdamW, GPU augmentation and EMA validation.
It used seed 42, 16 workers, a batch of 32 and one batch per optimizer step.
The compiled COCO 2017 dataset with COCONut annotations contained 118,200
training images. Each epoch used 3,693 full batches (118,176 images), dropped the
incomplete batch of 24 and validated on all 5,000 images. The saved transfer
setting was Auto. The run did not record which
[storage path](gpu-dma.md#startup-selection) supplied the batches.

| Epoch | Total elapsed | Validation included | Training images/s |
|---:|---:|---:|---:|
| 1 | 1,025.98 s | 6.63 s | 115.18 |
| 2 | 1,210.69 s | 8.18 s | 97.61 |
| 3 | 1,050.95 s | 6.81 s | 112.45 |

In the [saved history](rfdetr-workflows.md#saved-history-and-plots), use the
model's `EpochComplete` records with validation results. Divide
`completed_images` by `elapsed_seconds` for the rate. The last `Validate`
record gives the validation portion of each total. The median epoch took
**17m 31s**. The history contains no per-epoch clock trace or hardware FLOP count.

### How the comparison works

The README ranks runs by **epochs per hour per 100 stock TFLOPS**, highest
first. Each GPU uses NVIDIA’s dense FP16/BF16 Tensor Core rating with FP32
accumulation, counting a multiply-add as two operations and excluding sparsity.

| GPU | Stock TFLOPS | NVIDIA specification |
|---|---:|---|
| GeForce RTX 3090 Ti | 80.0 | [Ada, table 2](https://images.nvidia.com/aem-dam/Solutions/Data-Center/l4/nvidia-ada-gpu-architecture-whitepaper-V2.02.pdf#page=30) |
| NVIDIA L4 | 121.0 | [Ada, table 5](https://images.nvidia.com/aem-dam/Solutions/Data-Center/l4/nvidia-ada-gpu-architecture-whitepaper-V2.02.pdf#page=40) |
| RTX PRO 6000 Blackwell | 503.8 | [RTX PRO Blackwell, appendix A](https://www.nvidia.com/content/dam/en-zz/Solutions/design-visualization/quadro-product-literature/NVIDIA-RTX-Blackwell-PRO-GPU-Architecture-v1.0.pdf#page=46) |

The Blackwell timing identifies a 96 GB card without specifying its power
profile. The table assumes the Workstation Edition rating.

For an epoch of `t` seconds on a GPU rated at `P` TFLOPS, calculate each
column before rounding.

| Column | Calculation | First mmltk epoch |
|---|---|---:|
| Peak × time (PFLOP) | `P × t / 1,000` | 82.1 |
| Epochs/h per 100 TFLOPS | `(3,600 / t) × (100 / P)` | 4.39 |
| mmltk ÷ row | mmltk’s normalized rate divided by the row’s normalized rate | 1.00× |

For example, compiled RF-DETR on Blackwell took about 432 seconds per epoch.
That gives `(3,600 / 432) × (100 / 503.8) ≈ 1.65` epochs/h per 100 TFLOPS.
The mmltk rate is **2.65×** that value using stock ratings. These ratios
describe performance relative to published capacity. The timings alone
cannot establish executed FLOPs, energy use or the framework’s contribution.

The [RF-DETR version comparison](https://aiadvances.org/busy-is-not-the-same-as-productive-rf-detr-now-trains-9-faster-on-the-same-gpu-07c720cc54c0)
supplies the 1.9.0 and 1.11.0 times. [Roboflow’s COCO cookbook](https://rfdetr.roboflow.com/latest/cookbooks/train-coco2017/)
reports rounded BF16 `torch.compile` times after warm-up, averaging epochs
1–2 on Blackwell and using epoch 1 on the L4, with zero-based indexing.
The L4 used batch 32 and Blackwell used 128. Both sources used standard
COCO annotations. The different batches, labels and timing windows limit
comparisons across systems.

### RTX 3090 Ti training profile

The 17m 06s run used extended Tensor Core throughput with a 1,830 MHz
ceiling and a 300 W power cap. CUDA reported 84 streaming multiprocessors
(SMs). The estimate uses the full GA102 rate of 1,024 FLOPs per SM per cycle,
consistent with [NVIDIA’s GA102 table 3](https://www.nvidia.com/content/PDF/nvidia-ampere-ga-102-gpu-architecture-whitepaper-v2.pdf#page=15).

At that ceiling, `84 × 1,024 × 1.830 GHz = 157.40928 TFLOPS`. Using this
estimate in place of the stock rating gives **161.5 PFLOP** of theoretical
capacity and **2.23 epochs/h per 100 TFLOPS** for the same 1,025.98 seconds.
Both calculations use the same measured time on the modified card. A stock
3090 Ti would need a separate training run to measure the effect of the modification.

### Measured matrix throughput at 295 W

The later profile requests 1,680 MHz, giving a theoretical ceiling of
144.5 TFLOPS. A separate dense matrix multiplication test measured the
following rates on the same GPU.

| Input | Median TFLOPS | Range (TFLOPS) | Sampled SM clock |
|---|---:|---:|---:|
| FP16 | **89.6** | 83.9–98.3 | 1,050–1,230 MHz |
| BF16 | **97.7** | 91.4–106.9 | 1,140–1,335 MHz |

The standalone CUDA diagnostic used [cuBLAS](https://docs.nvidia.com/cuda/cublas/)
`cublasGemmEx` for dense 8,192 × 8,192 matrices (`AᵀB`), FP32 accumulation
and FP32 output. It disabled reduced-precision reductions.
After 10 warm-up calls per precision, CUDA events timed 21
groups of 32 multiplies each. Each group’s TFLOPS equal
`2 × 8192³ × 32 / (elapsed seconds × 10¹²)`. Input preparation and result
checks ran outside the timed interval.

NVML reported the [software power cap](https://docs.nvidia.com/deploy/nvml-api/latest/api/group__nvmlClocksEventReasons.html)
at all 42 group boundaries. The GPU reduced its clock to stay within 295 W.
These rates describe dense matrix multiplication only. RF-DETR also spends
time on data movement, augmentation, matching, optimizer updates and validation.
