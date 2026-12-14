## Post-validation plan replacement

The next authorized implementation is prepared in
`build/validation/gpu-dma-integration/next-actionplan.md`: a mandatory new
seekable tensor format, configurable compile splitting across drives, strict
file/raw-region DMA, capture DMA, all eligible consumers and installation.
The first phase reviews one physical payload shared through DMA, CUDA and
Vulkan/Firefox. Disk acceptance targets approximately 1.5 GB/s of useful tensors
per drive and 6 GB/s across four concurrent drives. Preserve current metadata
semantics, Explore seeking, legacy modes and the protected dataset. Current
ext4 volumes are verified; raw-target admission and application DMA remain
unimplemented. The original 2-TB payload exceeds the measured 1.975-TB capacity.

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
