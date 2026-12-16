#!/usr/bin/python3
"""Read-only postboot evidence; writes only this review's report and logs."""
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import re
import subprocess
import orjson

root = Path('/optimize-drivers')
app = Path('/home/ryan/Repos/win/cplusplusloader')
out = Path(__file__).parent
boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
assert out.name == boot, 'this collector belongs to a different boot'

def command(*args):
    return subprocess.check_output(args, text=True, stderr=subprocess.STDOUT, timeout=30).strip()

def save(path, data):
    with path.open('wb') as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())

config = orjson.loads((app / 'platform/gpu-dma/storage-layout.json').read_bytes())
state = Path((root / 'state/storage-reclaim-current').read_text().strip())
baseline = orjson.loads((state / 'health-ready.json').read_bytes())['device_stats_by_partuuid']
stats = {}
for line in command('btrfs', 'device', 'stats', '/').splitlines():
    match = re.fullmatch(r'\[(.+)\]\.([a-z_]+)\s+(\d+)', line)
    assert match, line
    stats.setdefault(str(Path(match[1]).resolve()), {})[match[2]] = int(match[3])

def drive(device):
    slot = device['slot']
    disk = Path(device['disk_by_id']).resolve(strict=True)
    data = (Path('/dev/disk/by-uuid') / device['filesystem_uuid']).resolve(strict=True)
    retained = (Path('/dev/disk/by-partuuid') / device['existing_btrfs_partuuid']).resolve(strict=True)
    for part, start, sectors in ((data, device['proposed_data_start_sector'], device['proposed_data_size_sectors']),
                                 (retained, device['existing_start_sector'], device['proposed_btrfs_size_sectors'])):
        sys = Path('/sys/class/block') / part.name
        assert sys.resolve().parent.name == disk.name, 'partition on unexpected drive'
        assert int((sys / 'start').read_text()) == start
        assert int((sys / 'size').read_text()) == sectors
    assert command('blkid', '-s', 'PARTUUID', '-o', 'value', str(data)) == device['data_partition_uuid']
    mounted = command('findmnt', '-nro', 'UUID,FSTYPE,OPTIONS', '--mountpoint', device['proposed_mount']).split()
    assert mounted[:2] == [device['filesystem_uuid'], 'ext4'] and 'rw' in mounted[2].split(',')
    counters = stats[str(retained)]
    assert counters == baseline[device['existing_btrfs_partuuid']], 'Btrfs error counters changed'
    smart = orjson.loads(command('smartctl', '-a', '-j', str(disk)))
    health = smart['nvme_smart_health_information_log']
    assert health['critical_warning'] == health['media_errors'] == health['num_err_log_entries'] == 0
    assert device['disk_by_id'].endswith(smart['serial_number'])
    fs = os.statvfs(device['proposed_mount'])
    print(f'drive{slot}: UUID, geometry, unchanged counters and SMART checked', flush=True)
    return {'slot': slot, 'disk': str(disk), 'data': str(data), 'retained': str(retained),
            'uuid': device['filesystem_uuid'], 'serial': smart['serial_number'], 'mount': device['proposed_mount'],
            'available_bytes': fs.f_bavail * fs.f_frsize, 'device_stats': counters,
            'smart': {key: health[key] for key in ('critical_warning', 'media_errors', 'num_err_log_entries', 'temperature')}}

with ThreadPoolExecutor(max_workers=4) as pool:
    drives = list(pool.map(drive, config['devices']))
for path in Path('/sys/fs/btrfs').glob('*/exclusive_operation'):
    assert path.read_text().strip() == 'none', 'storage maintenance active'
for unit in ('display-manager', 'graphical.target', 'dkms.service'):
    assert command('systemctl', 'is-active', unit) == 'active'
taint = int(Path('/proc/sys/kernel/tainted').read_text())
assert not taint & (128 | 512), 'Oops/warning taint'
assert not Path('/run/optimize-drivers-dma-quarantine').exists()
assert (app / 'dataset').is_dir()
restore = orjson.loads(Path('/var/lib/mmltk-dma/restore.json').read_bytes())
assert restore['boot'] == 'e497d344-05c4-4023-b3cc-66d443f1c964'
assert os.uname().release == restore['stock']['release']
for filename, expected in restore['stock']['files'].items():
    with Path(filename).open('rb') as stream:
        assert hashlib.file_digest(stream, 'sha256').hexdigest() == expected
env = dict(line.split('=', 1) for line in command('grub2-editenv', '-', 'list').splitlines() if '=' in line)
assert env['saved_entry'] == restore['stock']['entry'] and not env.get('next_entry')
assert not env.get('prev_saved_entry')
versions = {name: command('modinfo', '-k', restore['stock']['release'], '-F', 'version', name)
            for name in ('nvidia', 'nvidia_modeset', 'nvidia_uvm', 'nvidia_drm')}
assert set(versions.values()) == {'620.85.02'}
initrd = command('lsinitrd', '/boot/initramfs-' + restore['stock']['release'] + '.img')
for name in ('nvidia', 'nvidia-modeset', 'nvidia-uvm', 'nvidia-drm', 'nvme', 'nvme-core'):
    assert re.search(r'/' + re.escape(name) + r'\.ko(?:\.\w+)?$', initrd, re.MULTILINE), name
assert 'CONFIG_BTRFS_FS=y' in Path('/boot/config-' + restore['stock']['release']).read_text()
assert not re.search(r'/gpu_unlock\.ko', initrd)
save(out / 'stock-initramfs.txt', initrd.encode())
save(out / 'kernel-current.txt', command('journalctl', '-k', '-b', '--no-pager').encode())
plan_path = Path('/var/lib/optimize-drivers/firmware-plans/f091fe05a3f646848479ed74d9b67536/plan.json')
plan = orjson.loads(plan_path.read_bytes())
live = (Path('/sys/firmware/efi/efivars') / plan['spec']['filename']).read_bytes()
assert hashlib.sha256(live).hexdigest() == plan['after_sha256'], 'firmware differs from candidate'
firmware_verification = orjson.loads((plan_path.parent / 'verification.json').read_bytes())
assert firmware_verification['boot_id'] == boot and firmware_verification['status'] == 'persisted-after-reboot'
assert not (plan_path.parent.parent / 'active.json').exists()
app_files = ('actionplan.md', 'build/validation/gpu-dma-integration/next-actionplan.md',
             'platform/gpu-dma/storage-layout.json')
report = {'utc': datetime.now(timezone.utc).isoformat(), 'boot_id': boot, 'kernel': os.uname().release,
          'status': 'stock-recovery-verified; DMA package stale after PCI renumbering', 'kernel_taint': taint,
          'storage': drives, 'storage_operations': 'none', 'dataset': 'exists; no new inventory or payload hash performed',
          'stock': restore['stock'], 'grub': env, 'stock_driver_versions': versions,
          'desktop': 'active', 'direct_root_resume': 'passed; exact conversation PID 5828',
          'firmware': {'plan': str(plan_path), 'status': 'persisted-after-reboot; do not reapply',
                       'before_sha256': plan['before_sha256'], 'after_sha256': plan['after_sha256']},
          'gpu_links': command('nvidia-smi', '--query-gpu=uuid,pci.bus_id,pcie.link.width.current,pcie.link.width.max', '--format=csv,noheader'),
          'app_head': command('git', '-C', str(app), 'rev-parse', 'HEAD'),
          'app_worktree': command('git', '-C', str(app), 'status', '--short'),
          'app_plan_hashes': {name: hashlib.sha256((app / name).read_bytes()).hexdigest() for name in app_files},
          'old_eleven_stage_campaign': 'completed on earlier kernel/boots; disabled; not run on this boot',
          'application_dma_qualified': False, 'physical_dma_tests_this_boot': False,
          'vm': command('virsh', 'domstate', 'atum-bastion', '--reason'),
          'link_load_test': {'3090_Ti': '5 seconds PCIe4 x8; 12.9869 GB/s pinned H2D', '4070_SUPER': '5 seconds PCIe3 x4; 3.32229 GB/s pinned H2D', 'roundtrip': '64 MiB full-pattern pass each', 'disk_capture_DMA': False},
          'limits': ['Watchdog reset not demonstrated', 'Early firmware/kernel hang may require local power cycle',
                     'Local journal cannot promise final lockup messages', 'Desktop service is not a visual screenshot']}
save(out / 'review.json', orjson.dumps(report, option=orjson.OPT_INDENT_2) + b'\n')
print('Saved', out / 'review.json')
