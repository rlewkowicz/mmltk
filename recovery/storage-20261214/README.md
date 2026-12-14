# Storage maintenance recovery checkpoint

Both source repositories are preserved on separate backup branches of
`git@github.com:rlewkowicz/mmltk.git`. The main application validation is still
pending. These files preserve its ignored plans and stage summaries, the
complete tested native communication source, pin identities and original GPT
layouts. `manifest.json` lists hashes and exclusions. This is not a backup of
all user data. Do not restore an old GPT over a newly populated layout: first
verify filesystem sizes, partition starts, identities and the maintenance log.

The current compiled dataset and abandoned compile may be deleted under the
user's authorization. Source datasets and trained outputs remain outside the
initial cleanup list. The proposed four-volume layout is not provisioned until
its configuration and independent filesystem/partition readbacks say so.
