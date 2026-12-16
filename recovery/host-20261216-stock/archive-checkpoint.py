#!/usr/bin/python3
"""Freeze current host evidence and source WIP; never copy dataset payloads."""
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import shutil
import subprocess

import orjson

root = Path('/optimize-drivers')
review = Path(__file__).resolve().parent
app = Path('/home/ryan/Repos/win/cplusplusloader')
archive = root / 'recovery/host-20261216-stock'
application = archive / 'application-checkpoint'
boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
candidate = orjson.loads((review / 'package-build-verification.json').read_bytes())
assert boot == '5dfd0920-6177-44e5-b56d-d0d9eb39f580'
assert candidate['enrolled'] is False and candidate['trial_armed'] is False


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def copy(source, destination):
    assert source.is_file() and not source.is_symlink(), str(source)
    destination.parent.mkdir(parents=True, exist_ok=True)
    expected = digest(source)
    shutil.copy2(source, destination)
    assert digest(destination) == expected, str(destination)


for source in review.iterdir():
    if source.is_file() and not source.name.startswith('review-session'):
        copy(source, archive / source.name)
for relative in ('actionplan.md', 'platform/gpu-dma/sources.lock.json',
                 'platform/gpu-dma/Dockerfile.stock', 'platform/gpu-dma/host/upgrade',
                 'platform/gpu-dma/patches/linux-stock-dmabuf.patch',
                 'platform/gpu-dma/prepare-stock',
                 'build/validation/gpu-dma-execution/host-review-20261216.md',
                 'build/validation/gpu-dma-execution/host-topology-build-20261216-warnings.jsonl'):
    copy(app / relative, application / relative)
for filename, arguments in (
    ('existing-worktree.patch', ['diff', '--binary', 'HEAD']),
    ('HEAD.txt', ['rev-parse', 'HEAD']),
    ('status.txt', ['status', '--short']),
):
    (application / filename).write_bytes(subprocess.check_output(['git', '-C', str(app), *arguments]))
copy(Path(candidate['directory']) / 'manifest.json', archive / 'candidate-manifest.json')
dkms = orjson.loads((review / 'candidate-dkms.json').read_bytes())
copy(Path(dkms['path']), archive / Path(dkms['path']).name)
for action in sorted((root / 'state/actions').glob('20261216T*')):
    result = action / 'result.json'
    if not result.is_file():
        continue
    record = orjson.loads(result.read_bytes())
    if record.get('boot_id') != boot or record.get('status') == 'running':
        continue
    for source in action.iterdir():
        if source.is_file():
            copy(source, archive / 'actions' / action.name / source.name)
files = {}
for path in sorted(archive.rglob('*')):
    assert not path.is_symlink(), str(path)
    if path.is_file() and path != archive / 'manifest.json':
        files[str(path.relative_to(archive))] = {'bytes': path.stat().st_size, 'sha256': digest(path)}
manifest = {
    'utc': datetime.now(timezone.utc).isoformat(), 'boot_id': boot,
    'build_status': 'passed; candidate files verified; not enrolled, booted or runtime-qualified',
    'candidate_manifest_sha256': candidate['manifest_sha256'],
    'firmware_status': 'full post-reboot persistence verified; do not reapply',
    'application_final_validation': 'pending', 'files': files,
}
with (archive / 'manifest.json').open('wb') as stream:
    stream.write(orjson.dumps(manifest, option=orjson.OPT_INDENT_2) + b'\n')
    stream.flush()
    os.fsync(stream.fileno())
subprocess.run(['sync', '-f', str(archive)], check=True, timeout=60)
for name, expected in files.items():
    assert digest(archive / name) == expected['sha256'], name
print(f'Frozen and rechecked {len(files)} recovery files ({sum(item["bytes"] for item in files.values())} bytes)')
print('No application plan was promoted or committed; existing source WIP is a recovery snapshot.')
