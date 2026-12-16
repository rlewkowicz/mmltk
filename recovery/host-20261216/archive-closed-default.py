#!/usr/bin/python3
"""Retire only the exact, restored persistent trial; never create admission evidence."""
import fcntl
import hashlib
import os
from pathlib import Path
import subprocess
import orjson

base = Path('/var/lib/mmltk-dma')
boot = 'e497d344-05c4-4023-b3cc-66d443f1c964'
nonce = '8a0205cf-3a3c-4e30-90c0-fa99140c4403'
package = '8c04f9a3b68f1d2764036d7faaa207712f949a976f1ec645c6083d23f1b9fbcd'

def require(condition, message):
    if not condition:
        raise RuntimeError(message)

def read(name):
    return orjson.loads((base / (name + '.json')).read_bytes())

require(os.geteuid() == 0, 'root required')
require(Path('/proc/sys/kernel/random/boot_id').read_text().strip() == boot, 'review boot changed')
require((base / 'enrolled').read_text().strip() == package, 'package changed')
with (base / 'setup.lock').open('a') as lock:
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    require(not any((base / name).exists() for name in
                    ('arming.json', 'checking.json', 'default-pending.json', 'pending-usb.json', 'pending-desktop.json')),
            'incomplete operation; keep recovery state')
    default = read('default')
    closed = read('closed')
    restored = read('restore')
    require(default['nonce'] == closed['nonce'] == read('trial-pending')['nonce'] == read('trial')['nonce'] == nonce,
            'trial identities changed')
    require(closed['boot'] == restored['boot'] == boot and restored['stock'] == default['recovery'] == default['stock'],
            'restore was not completed on this boot')
    require(restored['active_module_unloaded'] is False and restored['qualified'] is False,
            'unexpected restore outcome')
    expected = default['recovery']
    for filename, digest in expected['files'].items():
        with Path(filename).open('rb') as stream:
            require(hashlib.file_digest(stream, 'sha256').hexdigest() == digest, 'recovery artifact changed: ' + filename)
    env = dict(line.split('=', 1) for line in subprocess.check_output(
        ['grub2-editenv', '-', 'list'], text=True, timeout=10).splitlines() if '=' in line)
    require(env.get('saved_entry') == expected['entry'] and not env.get('next_entry') and not env.get('prev_saved_entry'),
            'stock is not the sole next/default selection')
    history = base / 'history' / ('closed-default-' + boot)
    history.mkdir(mode=0o700)
    for name in ('default', 'closed', 'restore', 'trial-pending', 'trial'):
        with (history / (name + '.json')).open('xb') as stream:
            stream.write((base / (name + '.json')).read_bytes())
            stream.flush()
            os.fsync(stream.fileno())
    # An archive keeps all prior bytes and the closed nonce. Removing only the
    # current default marker lets a later stock-origin one-shot remain one-shot.
    (base / 'default.json').rename(history / 'retired-default.json')
    for directory in (history, history.parent, base):
        fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    print(orjson.dumps({'boot': boot, 'trial': nonce, 'archive': str(history),
                        'stock': expected['entry'], 'qualified': False,
                        'operation': 'archive-restored-closed-default-only'}).decode())
