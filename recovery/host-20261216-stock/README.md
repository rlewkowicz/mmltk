# Verified stock recovery checkpoint

Boot 5dfd0920 verified full BIOS persistence, stock desktop/root resume,
managed-save VM restoration and current storage health. The firmware write
is complete; never replay it. The 3090 Ti remains PCIe4 x8 under load.

The source-only PCI update changes the live 4070 SUPER exporter target from
09:00.0 to 08:00.0. Previous source WIP is captured, not committed or approved
as application implementation. Active Final Validation remains pending.

`manifest.json` hashes captured evidence. Its build status describes the
checkpoint time; the timestamped action's result and any later package receipt
are authoritative. Do not infer build completion from a partial log.
Git attributes preserve exact unified-diff and journal whitespace.

Read `docs/postboot-20261216-stock.md` and `state/SESSION-RESUME.md` at the
repository root for the active continuation. Do not run archived scripts as
a setup sequence or use old GPU PCI addresses for a new trial.
