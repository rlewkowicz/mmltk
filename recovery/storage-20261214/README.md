# Storage maintenance recovery checkpoint

Both source repositories are preserved on separate backup branches of
`git@github.com:rlewkowicz/mmltk.git`. The main application validation is still
pending. These files preserve its ignored plans and stage summaries, the
complete tested native communication source, pin identities and original GPT
layouts. `manifest.json` lists hashes and exclusions. This is not a backup of
all user data. Do not restore an old GPT over a newly populated layout: first
verify filesystem sizes, partition starts, identities and the maintenance log.

The old compiled dataset and abandoned compile were removed under the user's
authorization. Source datasets, trained outputs and pending validation are
preserved. After user-performed offline recovery, four new ext4 data volumes
were provisioned and verified while keeping every existing partition intact.
The `recovered-layout` evidence supersedes the original resize proposal; never
replay that proposal. The current profile records UUIDs and approximately
1.975 TB available, accepted by the user as the total object capacity including
metadata and padding. Admission still reserves per-volume working headroom.
New application DMA, the tensor format, shared source views and balanced
four-worker DDP remain queued implementation work. The plan defaults to exact
global gradient/optimizer semantics and applicable global SyncBatchNorm;
alternating normalization requires separate quality evidence.
