# Measure benchmark performance

## Benchmark compiler performance

Start with `./mmltk --test data-profile -- --help`. Choose the smallest
[profile](validation.md#data-compilation-and-resampling-profiles) that includes
the suspected bottleneck. Keep measurements under `build/validation/`.

| What to measure | Profile |
| --- | --- |
| Directory preparation through publication | `Compile` |
| Decode, resize and memory stores | `Pixels` |
| Resize and store already decoded RGB | `Resample` |
| Bounded image and label writes through finalization | `Pipeline` |
| Full COCONut with stock validation and mask recovery | `Coconut` |
| Compile followed by sequential, shuffled and overlapped CUDA reads | `Loader` |

**Every Coconut warmup and repetition compiles the full population.**
`--num-images` cannot limit it. Check [capacity](benchmark-datasets.md#cache-formats-and-capacity)
first. For one full pass use `--warmup-runs 0 --repetitions 1`.

### Compare like workloads

1. Match the source, order, geometry, sampling method, worker count, CPU
   placement, transfer route, storage and cache state. Record the build
   and [device facts](gpu-execution.md#read-only-capability-inspection).
2. Check [numerical results](validation.md#benchmark-compilation-evidence).
   Time with tracing off. Record setup, warmups, every repetition and
   [final sync](compile-execution.md#file-preparation-and-settlement).
3. Reverse the run order to expose cache or temperature effects.
   Collect [diagnostics](logging.md#benchmark-compilation-traces) separately.
   `--trace-prefix` narrows collection and still incurs overhead.

Worker times overlap. Divide summed task CPU time by elapsed time to estimate
busy cores. Measure operating-system allocations, physical traffic and peak
memory separately from arena requests, logical extents and archive replay
bytes. Confirm a full recipe speedup with a full recipe run.

## RF-DETR Nano on the RTX 3090 Ti

To reproduce the [README comparison](../README.md#compute-normalized-comparison),
use 384 × 384 Nano, FP16 mixed precision, selective compilation, fused
AdamW, GPU augmentation and EMA validation. Use seed 42, 16 workers, batch
32 and one batch per step. COCO 2017 with COCONut annotations gives 3,693
full training batches and 5,000 validation images. Check the actual storage
route separately because the Auto preference alone cannot identify it.

Read completed images and total epoch seconds from
[saved history](rfdetr-workflows.md#saved-history-and-plots). Include validation.
For duration `t` in seconds and dense FP16/BF16 rating `P` in TFLOPS with
FP32 accumulation, compute the following before rounding.

| Quantity | Calculation |
| --- | --- |
| Training images per second | completed training images ÷ `t` |
| Peak capacity over the epoch in PFLOP | `P × t / 1000` |
| Epochs per hour per 100 TFLOPS | `(3600 / t) × (100 / P)` |

Use NVIDIA's [GeForce and L4 ratings](https://images.nvidia.com/aem-dam/Solutions/Data-Center/l4/nvidia-ada-gpu-architecture-whitepaper-V2.02.pdf#page=30)
and [Blackwell workstation rating](https://www.nvidia.com/content/dam/en-zz/Solutions/design-visualization/quadro-product-literature/NVIDIA-RTX-Blackwell-PRO-GPU-Architecture-v1.0.pdf#page=46)
for stock comparisons. The README's extended 3090 Ti estimate uses 84 SMs
at a 1.830 GHz ceiling and [1,024 operations per SM per cycle](https://www.nvidia.com/content/PDF/nvidia-ampere-ga-102-gpu-architecture-whitepaper-v2.pdf#page=15).
The same epoch time yields a different normalized rate under that assumption.

[Version comparisons](https://aiadvances.org/busy-is-not-the-same-as-productive-rf-detr-now-trains-9-faster-on-the-same-gpu-07c720cc54c0)
and the [COCO cookbook](https://rfdetr.roboflow.com/latest/cookbooks/train-coco2017/)
use different annotations, batch sizes or timing windows. A peak-normalized
rate cannot establish executed FLOPs, energy consumption or the effect
of a hardware setting. Benchmark matrix throughput separately under a
declared power cap and record actual clocks during the timed region.
