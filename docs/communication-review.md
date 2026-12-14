# Communication source review

Reviewed on 2026-12-12 against the clones in `sources/`; exact commits are in
`sources.lock.json`. The guide was fetched again and its local HEAD still matched
upstream. The NCCL fork was cloned at release `v2.32.7-vramshare.5`, matching the
downloaded CUDA 13.5 binary, rather than inspecting an unrelated development HEAD.

## What is implemented

| Component | Source location | Meaning for this platform |
|---|---|---|
| Guide's selection | `p2p-guide/tools/which-setup.py` | Re-run locally: Ampere + Ada routes to VRAMShare/NCCL, 3090 on CPU lanes and 4070 behind PCH |
| Full driver peer policy | `p2p-driver/src/nvidia/src/kernel/platform/p2p/p2p_caps.c`, `_p2pIsIntelClientCpu` and `_p2pIsAcrossIntelClientRootPorts` | Includes Alder Lake model 0x97 and rejects cross-root-port generic CUDA peer access because reads may be wrong; not simply an enterprise SKU check |
| DMA-BUF exporter | `vramshare/scripts/boot/peer-vidmem-dmabuf-615.diff` | Small DRM change; the local build adds an explicit PCI-device allowlist and retains stock NVIDIA core/userspace |
| NCCL VRAM transport | `nccl-vramshare/src/transport/vramshare.cc` | Receiver VRAM exports DMA-BUF + opaque handles; sender maps peer memory; descriptors/control metadata may use host memory |
| Copy-engine mode | same file, `copierSubmit` around the `VRAMSHARE_ORDER_READBACK` copy | Payload crosses through Vulkan GPU copy engines; a four-byte read-back orders completion before signaling the receiver |
| Direct mode | same file, `vramshareCudaImport`, `vramshareSendConnect`, `vramshareRecvConnect` | DRM imports the peer DMA-BUF, exports its RM memory handle, CUDA imports it, and NCCL kernels write the receiver's VRAM directly; no copy-engine proxy for the payload |
| Initial pair check | same file, `probeDirection`, `vramsharePair`, `ncclVramshareInitPairs` | Writes a pattern, reads a small tail back across the link, and verifies the destination locally; a failed pair falls back instead of becoming qualified |
| CUDA/NVML adapter | `vramshare/tools/cuda-layer/vscuda.cpp`, `vsnvml.cpp` | Forwards the installed driver API and supplies selected sharing/IPC/copy behavior through Vulkan/RM mappings; framework rebuild not required |
| Collective integrity tool | `vramshare/tools/nccl-bench/ncclmp.cu` | Changing per-rank/per-step inputs and sentinels; checks every element for stale steps and wrong results |

The NCCL patches are a real path around unavailable standard CUDA peer access.
They are not merely tuning variables. The prebuilt library can be substituted for
a single process through `LD_PRELOAD`; vLLM additionally owns a separately chosen
NCCL path. Neither the system loader nor every process needs to be modified.

## The unresolved Intel issue, precisely

Do not infer "writes cannot work" from the generic CUDA peer-read guard. Device
writes into GPU memory are exactly the useful experiment for input capture and
disk reads. Also do not infer "the NCCL patch solves Intel ordering" from its
write-mode name. This release's `probeDirection` unconditionally reads 16 bytes
back across the link before admitting the pair. `ORDER=release` does not bypass
that initial check. The multiprocess path checks writes/read-backs too.

`NCCL_VRAMSHARE_NOREAD` makes a designated receiver **pull** data; it is not a
general no-peer-reads switch. Disabling automatic pull only chooses push; the
default push ordering still reads back four bytes. Direct mode stores payload and
tail into the receiver's allocation and is a distinct candidate, but still passes
through the initial pair check and its own CUDA import check.

Therefore: first determine which directional operations work on this actual
3090 Ti/4070/Z690 route. If peer reads fail, retain the failing evidence. A future
write-only transport needs a separately justified publication/visibility protocol
and a test that validates it at the receiver. Merely disabling pair checking,
forcing the driver's policy result, or ignoring a failed result is not an
implementation of that protocol. No such bypass was applied here.

The CUDA adapter documentation lists RTX 40 and Intel hosts as untested. It is
built for inspection and later qualification, not selected for ordinary runs.
The prepared qualification profile disables pull and custom all-reduce remains
off in the initial vLLM profile. Avoid assuming vLLM's generic peer kernels have
the same traffic pattern as the NCCL transport.

## What was prepared

- Checksum-verified prebuilt NCCL, with its exact release source cloned.
- Two forwarding libraries built against driver 620.73.04: 740 CUDA exports and
  439 NVML exports; no extra dynamic exports.
- `ncclmp` built for both sm_86 and sm_89; no NCCL or framework source build.
- A DRM candidate that defaults to `0000:01:00.0`, with explicit comma-separated
  target support for the scheduled two-GPU diagnostic boot. It is staged and
  pinned by the boot helper; it has not been loaded on the running system.
- `scripts/qualify-communication`: baseline, fork-host, VRAM copy-engine, direct
  and CUDA-layer profiles, with route evidence required for direct tests.

The current kernel contains the earlier capture Oops. The qualification runner's
clean-boot refusal was tested; no communication hardware pass is claimed.

## References

- [P2P guide](https://github.com/Cinderella-Man/how-to-enable-p2p-on-nvidia-gpus)
- [NCCL source](https://github.com/Cinderella-Man/nccl-vramshare/blob/v2.32.7-vramshare.5/src/transport/vramshare.cc)
- [CUDA adapter and limitations](https://github.com/Cinderella-Man/vramshare/blob/main/docs/cuda-layer.md)
- [NCCL ordering settings](https://github.com/Cinderella-Man/vramshare/blob/main/docs/nccl-reference.md)
- [Intel peer-read report and NVIDIA response](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1253)
