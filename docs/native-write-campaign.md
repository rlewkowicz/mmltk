# Native write-only campaign completed — December 13, 2026

All eleven required stages passed on clean boot
`d4ca19a3-88fe-498b-bea0-9f7f3d47e820`, from 23:27:03 to 23:27:59 UTC.
Independent postboot review verified the underlying results, 86 pinned artifact
hashes, complete cleanup, desktop login and exact-conversation direct-root resume.
No stage was skipped; experimental DMA paths used no host payload fallback.
Stock remains selected with no one-shot entry. The campaign is now
`enabled=false, phase=tests-passed`.

The audit is in
`state/postboot-review/d4ca19a3-88fe-498b-bea0-9f7f3d47e820/review.json`;
the original suite results are in the corresponding `state/boot-tests/` directory.
Capture transferred 512 KiB into GPU VRAM with zero guard errors; all four NVMe
drives passed two read-only 4 KiB transfers each with full payload/guard checks.
Both native communication modes, the CUDA adapter and the intentional host baseline
each passed all five collectives. No new firmware write was needed.

The following records the preparation and on-demand evidence preceding that boot.

Both native paths passed the five bounded collective checks on the installed
hardware: ASUS ROG STRIX Z690-A GAMING WIFI D4, BIOS 1504, i9-12900K,
3090 Ti at 01:00.0 and 4070 SUPER at 09:00.0, Fedora kernel 7.3.6 and NVIDIA
620.73.04. Peer reads still return invalid data across the CPU/PCH path. These
changes use independently verified peer writes; they do not unlock peer reads.

The frozen combined package is
`build/write-communication-85b16e6a6ca337bbd173`. Its NCCL library SHA256 is
`822be0ab7cf3e1dcfaaaf9a0b59c86e0520d31cf68f350ae724ba5ffc8cd8eea`.
The package preserves the source, patch, build log, tools and artifact hashes.
The original communication package remains available for baseline/CUDA-adapter
checks and comparisons.

| Evidence | Result |
| --- | --- |
| `state/publication-probe-20261213T230005.786395Z/result.json` | CUDA writes payload and tail to receiver VRAM; both directions, 4 MiB x32, full word/guard checks and deterministic early-tail negative control passed |
| `state/publication-ce-probe-20261213T231019.447267Z/result.json` | Vulkan transfer-only queue copies payload and tail to receiver VRAM; same positive and negative coverage passed |
| `state/write-native-vram-trial-20261213T232110.036043Z/result.json` | Combined native copy-engine profile: all five collectives passed, 150 rank/size checks, zero wrong values, 10.270 seconds |
| `state/write-native-direct-trial-20261213T232127.124705Z/result.json` | Combined native direct regression: all five collectives passed, 150 rank/size checks, zero wrong values, 9.269 seconds |

Each collective checks f32 sizes 1 KiB through 16 MiB for 20 stale-data iterations,
using two GPUs in one process and the Simple protocol. The new capability checks
are separate from the original read-based eligibility cache. CHECK remains enabled;
SHM, intra-host NET fallback, pull mode, one-shot and INT8 compression are disabled.
The direct profile uses native NCCL CUDA stores. The copy-engine profile copies
payload with Vulkan, publishes an eight-byte tail in the same destination VRAM,
and waits for both fence completion and receiver acknowledgment before reusing a
slot. Host memory carries control metadata only. Copy-engine proxy progress makes
no CUDA calls. Its outstanding-operation bounds are 2 and 12 seconds; uncertain
completion retains quarantine and stock recovery.

No kernel faults, surviving test processes or incomplete cleanup were observed
in these runs. All 71 offline tests passed, along with 35 Python, five embedded
Python, 16 Bash/ShellCheck and six systemd syntax checks. The combined incremental
native build emitted no warnings. Earlier baseline compiler warnings remain
preserved and reviewed in the direct-transport report.

At 23:22 UTC the ordinary capture preflight initially timed out with the reset
640x480 YUYV default. Restoring the already tested 2560x1440 BGR3 at 60 fps produced
four frames immediately. The boot capture script already performs that explicit
negotiation. This was an ordinary host-frame check, not a new VRAM DMA test.

The preceding boot's original result remains nine of eleven passes. On-demand
results did not complete it. The successful next boot used the combined package only
for `nccl-vram` and `nccl-direct`; the other nine required stages retain their
reviewed implementations. It omits the unchanged, already-failed optional reverse
peer-read experiment. All eleven passed together on the clean boot recorded above.

No new firmware, PCI register or SPI write was performed. The
[exact firmware investigation](firmware-p2p-investigation.md) traced the hidden
P2P policy but found no verified read-enable fix. Its guarded one-byte plan remains
unapplied. The previously verified Fast Boot change must not be repeated.

This qualifies bounded correctness on this pair, not multiprocess operation,
LL/LL128 protocols, sustained throughput, application accuracy or generic
Vulkan/CUDA cross-device synchronization. Stock boot stays selected during review;
one diagnostic entry is selected only immediately before an authorized restart.
