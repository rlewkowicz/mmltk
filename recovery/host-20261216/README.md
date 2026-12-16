# Recovery checkpoint, 2026-12-16

This is evidence and a source backup, not a setup script collection to replay.
The BIOS transaction already wrote its variable once. Verify it after reboot;
never repeat its apply. Disk provisioning and cleanup are complete.

`manifest.json` hashes the original 83 captured files. The Markdown and Git
attribute notes added alongside that manifest describe the archive rather
than changing its captured bytes. Unified patches and the kernel journal
retain their original whitespace intentionally.

`application-checkpoint` records HEAD and the pre-existing worktree patch,
new maintenance source files, actionplans and the host-validation handoff.
It does not commit or approve those application changes. The application
source and active Final Validation remain in cplusplusloader.

For the active recovery sequence read `docs/postboot-20261216.md` from the
repository root and `state/SESSION-RESUME.md`. Mutable current state remains
under `/var/lib/mmltk-dma` and `/var/lib/optimize-drivers/firmware-plans`.
The root-only scripts captured here belong to their exact recorded boot;
do not bypass their identity or repeat-operation checks.
