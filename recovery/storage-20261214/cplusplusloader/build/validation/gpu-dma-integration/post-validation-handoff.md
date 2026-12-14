## Post-validation plan replacement

The next authorized implementation is prepared in
`build/validation/gpu-dma-integration/next-actionplan.md`: a mandatory seekable
uncompressed tensor format with read-optimized metadata, configurable drive
sharding, strict file/raw-region and capture DMA, and all eligible consumers.
The first phase reviews one high-water source allocation with crop/channel
views, source-relative detections, asynchronous preimage snapshots and one
final fused in-place composition shared with Vulkan/Firefox. Disk targets are
approximately 1.5 GB/s useful tensors per drive and 6 GB/s across four drives.
Preserve task data, Explore seeking, legacy modes and the protected dataset;
legacy metadata structure need not survive. The user accepts approximately
1.975 TB total usable capacity, including object metadata/alignment. Current
ext4 volumes are verified; application DMA and raw-target admission remain
unimplemented. The queued training phases extend the existing custom SUM
reducer for unequal batches (for example 10/10/5/5), joint memory/compute
balancing and hierarchical write-only P2P. Default to single-device-equivalent
loss/optimizer updates and global SyncBatchNorm for applicable trainable BN;
preserve LayerNorm. Alternating per-card/global epochs remain an opt-in quality
experiment. Require numerical/state parity and measured quality before claiming
end-to-end speedup. Do not multiply existing logical lanes by process count.

Keep the current Final Validation active until its required build, test,
acceptance and performance results pass and its final tracked-changes commit
and required documentation pass/commit are complete. A completed hardware
campaign, successful command exit, skipped case or partial comparison does not
replace any current requirement. Preserve the queued DMA plan and its status
guide during the current documentation pass; do not describe future DMA
application paths as implemented.

After that workflow finishes, archive the completed root `actionplan.md` and
its final evidence/commit references in this ignored handoff directory. Resolve
only queued-plan anchors affected by the final implementation and document any
materially changed dependency in the queued plan. This prepares the next task;
it does not reopen the completed validation or introduce a post-validation
audit. Verify `source-manifest.json` against the bundled inputs.

Replace root `actionplan.md` atomically with the queued plan using a temporary
file in the repository root and rename, preserving permissions. Refuse to
overwrite a concurrently changed plan: compare the current file to the
completed snapshot immediately before replacement. Do not concatenate the new
phases onto the old validation, and do not use the unrelated historical prompt
in `tools/maintenance/run_codex_actionplan.cpp` to perform this handoff.

Then continue Phase 1 of the new plan under the existing authorization and the
repository's normal action-plan workflow. Do not add or force-add either plan
or the ignored source/evidence bundle to Git. A storage-capacity, active-input
or physical-DMA blocker must remain explicit in the new plan and results.

Storage maintenance context: `build/validation/gpu-dma-integration/storage-maintenance.md` records the authorized removal of old compiled artifacts. Preserve `dataset`; retain pending validation requirements and use dedicated fixtures where needed. Provisioning status is in `platform/gpu-dma/storage-layout.json`.
