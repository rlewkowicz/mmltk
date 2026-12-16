#!/usr/bin/python3
"""Exclude unqualified optional unlock from this exact unbooted candidate."""
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import re
import subprocess
import tempfile

import orjson

review = Path(__file__).resolve().parent
record = orjson.loads((review / 'package-build-verification.json').read_bytes())
release = record['release']
assert os.geteuid() == 0 and os.uname().release == '7.3.9-200.fc44.x86_64'
assert re.fullmatch(r'7\.3\.9-200\.fc44\.mmltk\.[0-9a-f]{8}\.x86_64', release)
assert record['enrolled'] is False and record['trial_armed'] is False
assert not Path('/sys/module/gpu_unlock').exists()
directory = Path('/etc/dkms')
target = directory / f'gpu-unlock-2.0.0-{release}.conf'
for name in (f'gpu-unlock-2.0.0-{release}-x86_64.conf',
             f'gpu-unlock--{release}.conf', f'gpu-unlock--{release}-x86_64.conf'):
    assert not (directory / name).exists(), 'Later DKMS override needs review: ' + name
payload = (
    '# Exact candidate only; supplied NVIDIA/producer modules require package qualification.\n'
    '# Optional gpu_unlock is not qualified and this candidate has no kernel-devel tree.\n'
    '# Preserve stock-kernel autoinstall. Preparation does not enroll or arm this candidate.\n'
    '# Review: /optimize-drivers/docs/postboot-20261216-stock.md\n'
    'AUTOINSTALL="no"\n'
).encode()
created = False
if target.exists():
    assert not target.is_symlink() and target.read_bytes() == payload, 'Existing override differs'
else:
    with tempfile.NamedTemporaryFile(dir=directory, prefix='.candidate-dkms-', delete=False) as stream:
        temporary = Path(stream.name)
        stream.write(payload)
        stream.flush()
        os.fsync(stream.fileno())
    try:
        subprocess.run(['bash', '-n', str(temporary)], check=True, timeout=10)
        temporary.chmod(0o644)
        os.link(temporary, target)
        created = True
    finally:
        temporary.unlink()
subprocess.run(['restorecon', str(target)], check=True, timeout=10)
assert target.stat().st_uid == 0 and target.stat().st_mode & 0o777 == 0o644
assert target.read_bytes() == payload
descriptor = os.open(directory, os.O_DIRECTORY)
try:
    os.fsync(descriptor)
finally:
    os.close(descriptor)
receipt = {
    'utc': datetime.now(timezone.utc).isoformat(), 'candidate': record['manifest_sha256'],
    'release': release, 'path': str(target), 'sha256': hashlib.sha256(payload).hexdigest(),
    'created': created, 'syntax': 'passed', 'later_specific_overrides': 'none',
    'effective_rule': 'AUTOINSTALL=no for optional gpu-unlock/2.0.0 on this exact release',
    'boot_validation': 'pending; candidate not installed or booted',
    'service_restarted': False,
}
raw = orjson.dumps(receipt, option=orjson.OPT_INDENT_2) + b'\n'
with (review / 'candidate-dkms.json').open('wb') as stream:
    stream.write(raw)
    stream.flush()
    os.fsync(stream.fileno())
print(raw.decode(), end='')
