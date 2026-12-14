Cross-GPU readback review — checked 2026-12-13 UTC

The current failure is consistent with an Intel client-platform peer-read limitation. Both directions are now established. Keep the VRAMShare `vram` and `direct` tests failed until their unchanged checks pass. Successful storage/capture DMA and a different communication transport do not satisfy those tests.

Update 22:28 UTC: boot `f5899ba8-edb7-4dfe-95c2-e3f0e5b79e89` verified reversed CUDA mapping, with device 0 = 4070 SUPER and device 1 = 3090 Ti. The reverse check again reported every word landed, but 16-byte readback was `0xffffffff`. See `state/communication-vram-reverse-20261213T222005Z/{result.json,01.log}`. No host fallback is counted. The unchanged normal-direction checks also failed. This closes the directionality question; the original planned reverse command below is retained as historical procedure. A single Intel IOMMU identity-domain comparison is next, with the same checks. Kernel configuration confirms Intel IOMMU is not enabled by default, and current GPU/xHCI/NVMe devices have no IOMMU groups.

Evidence from diagnostic boot `2b7218dc-13ca-45ee-bd4e-495dbe86a768`:

- [VRAM case log](../state/communication-vram-20261213T193046Z/01.log): logical CUDA device 0 / `01:00.0` / RTX 3090 Ti writes 4 MiB into logical device 1 / `09:00.0` / RTX 4070 SUPER. The destination checks every word successfully; the sender's 16-byte peer readback returns `0xffffffff`.
- [Direct-mode log](../state/communication-direct-20261213T193048Z/01.log): the same preliminary pair check fails before direct-mode qualification.
- [Exact fork source](../sources/nccl-vramshare/src/transport/vramshare.cc), `probeDirection` at line 824 and `vramsharePair` at line 1348: the reverse direction runs only if the first direction passes. The warning's suffix about two cards behind one chipset is selected from the error string, not a topology diagnosis. It does not describe this machine.
- [Boot kernel log](../state/boot-tests/2b7218dc-13ca-45ee-bd4e-495dbe86a768/kernel.log): the 3090 is below CPU port `00:01.0` at Gen4 x8; the 4070 is below PCH port `00:1c.4` at Gen3 x4. Each peer transaction crosses separate root-port paths. The four successful NVMe-to-3090 tests establish device writes into GPU memory, not peer reads from it.

The February 2022, revised V6 [ASUS exact-board manual E19937](https://dlcdnets.asus.com/pub/ASUS/mb/LGA1700/ROG_STRIX_Z690-A_GAMING_WIFI_D4/E19937_ROG_STRIX_Z690-A_GAMING_WIFI_D4_UM_V6_WEB.pdf), specification page vii, assigns the upper x16 slot to the processor and the lower long slot to Z690, normally x4. M.2_1 is CPU-attached; M.2_2–4 are PCH-attached. The lower slot cannot become a CPU slot through a BIOS setting. A passive bifurcation adapter creates separate CPU ports; it is not a PCIe switch that routes peer traffic locally.

Relevant sources, their dates, and applicability:

| Source | Date | What it establishes and its limit |
|---|---|---|
| [Intel 12th-generation Core datasheet, volume 2, ID 767626, v1.3](https://edc.intel.com/content/www/us/en/design/publications/12th-generation-core-processor-datasheet-volume-2-of-2/Chapter-2/) | 2023-07-13 | The DMI/PCIe decode sections describe peer-read restrictions and explicitly identify capture-card writes from DMI into PEG as a supported use. Applicable CPU generation; not a trace of this machine. Some stated PEG-to-DMI write restrictions do not match our observed writes, so do not extrapolate the text into an exhaustive verdict for every address/path. |
| [Intel Community: Alder Lake/Z690 P2P investigation](https://community.intel.com/t/p2p-capabilities-of-the-alder-lake-z690-platform/107907) | 2022-06-28 through 2022-08-04 | A 12700K/ASRock Z690 investigator reported PCIe-analyzer evidence: CPU/PCH peer writes worked, reads received Unsupported Request from the root. Different board; forum hint only. Intel's replies did not resolve the technical question. |
| [NVIDIA open-kernel-module issue 1253](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1253) | 2026-07-21 member response | NVIDIA repository member `drossetti` states that Intel client CPUs support peer writes only and suggests a shared PCIe switch for reads. The reported system is Z890, with Z690 prior art linked. Strong supporting evidence, not an ASUS-specific qualification or a tested purchase recommendation. |
| [Linux P2PDMA documentation](https://docs.kernel.org/driver-api/pci/p2pdma.html) | Rolling documentation, checked 2026-12-13 | Routing across host bridges is not generally guaranteed; the kernel permits known-good cases. This does not certify VRAMShare's custom exporter or our topology. |
| [NCCL fork source, pinned `ddf53fbb`](https://github.com/Cinderella-Man/nccl-vramshare/blob/ddf53fbbd75e6db644efbca80c26e5b58dabbec5/src/transport/vramshare.cc) | Commit 2026-12-08 | Matches the tested fork. Pair checking precedes selection of transport ordering. |
| [VRAMShare ordering reference, pinned `b9886573`](https://github.com/Cinderella-Man/vramshare/blob/b9886573f529a01a6a1b2f4b6290c9b5261c5f99/docs/nccl-reference.md) | Checkout commit 2026-12-12 | Describes readback and the separate release-ordering option. Publication date of each paragraph is not inferred from the checkout date. |

Changing `NCCL_VRAMSHARE_ORDER=release` alone cannot fix this preliminary failure: the pair check still reads back. `NOREAD`, `ONE_QUEUE`, and `PULL_QUEUE` do not remove that check either. `CHECK=0` removes required evidence and must not be used to make the campaign pass. Keep `AUTO_PULL=0`: the fork's path-depth heuristic can classify a directly exposed Intel PCH root port as a CPU port.

BIOS 1504 contains routing-related controls, but their presence is not proof that firmware can enable unsupported peer reads. The [exact extracted IFR](../state/firmware-review/setup1504/body.bin.0.0.en-US.uefi.ifr.txt) and [saved variables from 2026-12-13 19:12 UTC](../state/firmware-settings/20261213T191209.070002Z-18172/report.json) show:

| Stored policy | Saved value | Scope/caveat |
|---|---|---|
| Setup `0xcb8`, PCIe bandwidth bifurcation | 1 = X8/X8 | Consistent with the upper GPU's x8 link. Does not reroute the lower PCH slot. |
| Setup `0xd1a`, lower-slot mode | 1 = PCIEX16(G3) | Ordinary x4 slot mode, rather than the two-SSD M.2-card mode. |
| SaSetup `0x3e4`, `0x3e5`, `0x3e6`, P2P Support | All 0 = Disabled | CPU root-port forms 1–3. Form 2 also names PCIEX16(G5), making `0x3e5` a likely PEG policy. Its register effects, callbacks, and ability to change peer-read behavior are not established. |
| SaSetup `0x33f`–`0x341`, ACS | All 1 = Enabled | Stored policy; not an observation of effective ACS redirect bits. |
| Setup `0xc7e`, `0xc80` | Relaxed Ordering and No Snoop both 1 | Global policy, not proven effective device control registers. |
| Setup `0xc81`, `0xc82` | Both 55 = Auto | Maximum payload / maximum read request. No evidence that changing either repairs this failure. |

Offsets are payload-relative, after the four-byte efivarfs attribute header. Setup GUID is `ec87d643-eba4-4bb5-a1e5-3f3e36b20da9` (3355-byte payload); SaSetup GUID is `72c5e28c-7783-43a1-8767-fad73fccafa4` (1177-byte payload). These are historical snapshots, not new live readings. Do not add these hidden policies to the writable allowlist based on this review. The user has deferred BIOS/power changes until the current tests pass.

The next experiment is one reverse-order diagnostic on a clean trial boot, with unchanged pair and payload checks. Run the following stage command through the existing hash, GPU identity, kernel-health, timeout, quarantine, and stock-recovery gates. Its process environment must come from `clean_environment(native_environment('/optimize-drivers/prefixes/26.11-py3-05b191bec454d429'))`, as in `scripts/qualify-communication`; the command is not a substitute for those gates. Use a 15-second process budget and the existing 3-second cancellation grace.

```sh
/usr/bin/env \
  CUDA_DEVICE_ORDER=PCI_BUS_ID CUDA_VISIBLE_DEVICES=1,0 \
  NCCL_DEBUG=INFO NCCL_DEBUG_SUBSYS=INIT,GRAPH,P2P,SHM \
  VK_DRIVER_FILES=/usr/share/vulkan/icd.d/nvidia_icd.x86_64.json \
  LD_PRELOAD=/optimize-drivers/cache/nccl-vramshare/nccl-vramshare-2.32.7-ddf53fb-cuda13.5-x86_64/lib/libnccl.so.2 \
  NCCL_VRAMSHARE_TRANSPORT=1 NCCL_VRAMSHARE_AUTO_PULL=0 \
  NCCL_VRAMSHARE_CHECK=1 NCCL_VRAMSHARE_ORDER=readback \
  NCCL_SHM_DISABLE=1 NCCL_NET_DISABLE_INTRA=1 \
  /optimize-drivers/build/communication-2ea3ed59bf62230c1129/ncclmp \
  -S -g 0,1 -t f32 -c allreduce stale 1024 16777216 20
```

Confirm the log maps logical CUDA 0 to `09:00.0` and logical CUDA 1 to `01:00.0`. Merely changing `-g` to `1,0` does not reverse the first check: the library sorts CUDA device ordinals. The qualifier strips inherited `CUDA_VISIBLE_DEVICES`; its new explicit `--reverse-pair-probe` option sets the reverse order after sanitization and checks the logged GPU identities. It runs one case and labels it diagnostic-only. `arm-test-boot --reverse-pair-probe` adds the pinned stage before capture. Its plan and argument checks passed; hardware evidence is pending. Stop on timeout, surviving process, Xid/AER/Oops, or unhealthy cleanup. Even a successful reverse case is only directional evidence, not completion of the five-collective suite.

If both directions reproduce the same readback failure, an explicitly selected `intel_iommu=on iommu=pt` trial can distinguish mapping policy from the current boot configuration before considering hardware changes. The saved kernel prints the generic default domain as Translated, but shows interrupt-remapping initialization without proving either GPU actually has a translated DMA domain. Verify effective per-device domains during that trial; a command-line string alone is insufficient. Keep BIOS, driver, exporter, and checks fixed for that comparison.

A legitimate separate alternative already has evidence: [CUDA-layer result](../state/communication-cuda-layer-20261213T193049Z/result.json) is `passed-quick` for all five collective cases, with the route/payload checker accepting `payload_host_bypass=true`. It used `VRAMSHARE_CUDA_PULL=0`; [the layer source](../sources/vramshare/tools/cuda-layer/vscuda.cpp) makes that setting prohibit its pull-copy path. This is a write-oriented alternative to qualify further, not proof of general peer-read capability, application accuracy, or soak stability. Keep its pass separate from the failed `vram`/`direct` modes. Host-memory NCCL remains a separate functional fallback. A shared, suitable PCIe switch is a potential hardware route for actual peer reads; neither a passive splitter nor a hidden BIOS bit is established as an equivalent remedy.
