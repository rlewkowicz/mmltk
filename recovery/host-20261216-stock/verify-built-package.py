#!/usr/bin/python3
"""Read-only candidate inspection; publishes only this review's receipt."""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import re
import subprocess

import ijson
import orjson


REVIEW = Path(__file__).resolve().parent
APP = Path('/home/ryan/Repos/win/cplusplusloader')
ACTION = Path('/optimize-drivers/state/actions/20261216T134044.187427Z-build-dma-current-topology')
OLD_MANIFEST = '8c04f9a3b68f1d2764036d7faaa207712f949a976f1ec645c6083d23f1b9fbcd'
EXPECTED_GPUS = {
    'GPU-53a65b68-218f-c423-e51f-8f070ceb8312': '0000:01:00.0',
    'GPU-04b3c307-36b3-2b33-1680-d756bd4d9726': '0000:08:00.0',
}


def read_record(path):
    with path.open('rb') as stream:
        return next(ijson.items(stream, ''))


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def command(*args):
    return subprocess.check_output(args, text=True, timeout=60).strip()


result = read_record(ACTION / 'result.json')
assert result['status'] == 'passed', 'Build has not completed successfully'
cache = APP / 'build/gpu-dma'
directory = (cache / 'current').read_text().strip()
assert re.fullmatch('[0-9a-f]{64}', directory), directory
candidate = cache / directory
assert candidate.is_dir() and not candidate.is_symlink()
record = read_record(candidate / 'manifest.json')
manifest = digest(candidate / 'manifest.json')
assert manifest != OLD_MANIFEST, 'Current still points to the stale package'
assert record['driver']['pci'] == list(EXPECTED_GPUS.values())
assert record['driver']['version'] == '620.85.02'
assert record['stock']['kernel']['release'] == '7.3.9-200.fc44.x86_64'
assert record['release'] == '7.3.9-200.fc44.mmltk.' + record['binary_selection'][:8] + '.x86_64'
assert record['sources']['sources.lock.json'] == digest(APP / 'platform/gpu-dma/sources.lock.json')
for name, expected in record['sources'].items():
    if name not in ('development', 'builder', 'stock'):
        assert digest(APP / 'platform/gpu-dma' / name) == expected, 'Source changed: ' + name
for metadata in (*record['modules'].values(), *record['producers'].values()):
    assert metadata['vermagic'].split()[0] == record['release']
    assert metadata['signer'], 'Missing recorded module signer'

inventory = record['files']
actual = set()
for path in candidate.rglob('*'):
    assert not path.is_symlink(), 'Unexpected package symlink: ' + str(path)
    if path.is_file() and path != candidate / 'manifest.json':
        actual.add(str(path.relative_to(candidate)))
assert actual == set(inventory), 'Package inventory differs from manifest'


def verify_file(item):
    name, expected = item
    path = candidate / name
    assert path.is_relative_to(candidate) and '..' not in path.parts
    assert digest(path) == expected, 'File checksum differs: ' + name
    return path.stat().st_size


total = 0
with ThreadPoolExecutor(max_workers=max(1, (os.cpu_count() or 2) - 2)) as pool:
    for count, size in enumerate(pool.map(verify_file, inventory.items()), 1):
        total += size
        if count % 256 == 0 or count == len(inventory):
            print(f'Verified {count}/{len(inventory)} candidate files', flush=True)

live = {}
for line in command('nvidia-smi', '--query-gpu=uuid,pci.bus_id', '--format=csv,noheader').splitlines():
    uuid, pci = (part.strip() for part in line.split(','))
    domain, bus, function = pci.lower().split(':')
    live[uuid] = f'{int(domain, 16):04x}:{bus}:{function}'
assert live == EXPECTED_GPUS, 'GPU identities changed during build'
for pci in live.values():
    assert (Path('/sys/bus/pci/devices') / pci / 'class').read_text().strip() == '0x030000'
assert digest(Path('/usr/local/lib/mmltk-dma/manifest.json')) == OLD_MANIFEST
selection = dict(line.split('=', 1) for line in command('grub2-editenv', 'list').splitlines())
assert selection['saved_entry'] == 'd102889e083e4ceeb76f1cc2d62d97a2-7.3.9-200.fc44.x86_64'
assert not selection.get('next_entry'), 'Unexpected next boot selection'
assert os.uname().release == '7.3.9-200.fc44.x86_64'

receipt = {
    'utc': datetime.now(timezone.utc).isoformat(),
    'boot_id': Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
    'status': 'candidate-built-and-file-identities-verified; not enrolled or runtime-qualified',
    'build_action': str(ACTION), 'directory': str(candidate), 'manifest_sha256': manifest,
    'release': record['release'], 'binary_selection': record['binary_selection'],
    'driver': record['driver'], 'live_gpu_identities': live,
    'verified_files': len(inventory), 'verified_bytes': total,
    'old_enrolled_manifest_unchanged': OLD_MANIFEST, 'grub': selection,
    'enrolled': False, 'trial_armed': False, 'physical_dma_qualified': False,
    'application_final_validation': 'pending',
}
payload = orjson.dumps(receipt, option=orjson.OPT_INDENT_2) + b'\n'
target = REVIEW / 'package-build-verification.json'
temporary = target.with_suffix('.new')
with temporary.open('wb') as stream:
    stream.write(payload)
    stream.flush()
    os.fsync(stream.fileno())
temporary.replace(target)
print(payload.decode(), end='')
