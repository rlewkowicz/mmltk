#!/usr/bin/python3
"""Publish this completed host review without changing boot or firmware."""
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import subprocess

import orjson

out = Path(__file__).resolve().parent
app = Path('/home/ryan/Repos/win/cplusplusloader')
config_path = Path('/etc/optimize-drivers/review-session.json')
candidate = orjson.loads((out / 'package-build-verification.json').read_bytes())
report_path = out / 'review.json'
report = orjson.loads(report_path.read_bytes())
configuration = orjson.loads(config_path.read_bytes())
assert configuration['session_id'] == '01a270b0-5b4b-7771-a093-3d60616bab95'
assert configuration['directory'] == '/optimize-drivers'
assert configuration['launch_mode'] == 'direct-root'
assert candidate['enrolled'] is False and candidate['trial_armed'] is False
for name, expected in report['app_plan_hashes'].items():
    assert hashlib.sha256((app / name).read_bytes()).hexdigest() == expected, 'Preserved plan/layout changed: ' + name
before = (out / 'sources.lock.before-pci-update.json').read_bytes()
current = (app / 'platform/gpu-dma/sources.lock.json').read_bytes()
assert before.count(b'0000:09:00.0') == 1
assert before.replace(b'0000:09:00.0', b'0000:08:00.0') == current


def command(*args):
    return subprocess.check_output(args, text=True, timeout=60).strip()


def save(path, raw, mode=0o644):
    temporary = path.with_name(path.name + '.next')
    with temporary.open('wb') as stream:
        stream.write(raw)
        stream.flush()
        os.fsync(stream.fileno())
    temporary.chmod(mode)
    temporary.replace(path)
    descriptor = os.open(path.parent, os.O_DIRECTORY)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


assert os.uname().release == '7.3.9-200.fc44.x86_64'
assert command('systemctl', 'is-active', 'gdm', 'graphical.target', 'dkms') == 'active\nactive\nactive'
failed = command('systemctl', '--failed', '--no-pager', '--no-legend')
assert not failed, failed
assert command('virsh', 'domstate', 'atum-bastion', '--reason') == 'running (restored)'
selection = dict(line.split('=', 1) for line in command('grub2-editenv', 'list').splitlines())
assert selection == candidate['grub'], 'Boot selection changed'
assert not command('nvidia-smi', '--query-compute-apps=pid,process_name', '--format=csv,noheader')
assert int(Path('/proc/sys/kernel/tainted').read_text()) & ((1 << 7) | (1 << 9)) == 0

configuration['prompt'] = (
    'Continue this exact conversation in /optimize-drivers. Read state/SESSION-RESUME.md, '
    'state/storage-reclaim-current and docs/postboot-20261216-stock.md first. '
    'Stock recovery boot 5dfd0920-6177-44e5-b56d-d0d9eb39f580 verified the complete BIOS '
    'bifurcation transaction f091fe05a3f646848479ed74d9b67536; NEVER reapply or roll it back. '
    'Auto persisted but the 3090 Ti remains PCIe4 x8 under load; physical slot/riser information '
    'is pending. The 4070 SUPER moved by UUID from 09:00.0 to 08:00.0; 09:00.0 is now NVMe. '
    'The corrected source package build completed and all 5196 file hashes passed: kernel '
    + candidate['release'] + ', manifest ' + candidate['manifest_sha256'] + '. '
    'Read package-build-verification.json and candidate-dkms.json in that boot review. '
    'Do not repeat the completed build without a justified source change. The candidate is NOT '
    'installed/enrolled/booted/qualified. The installed old package still pins 09:00.0: do not arm it. '
    'Current changed-package upgrade also installs/prunes stock packages and selects a persistent '
    'trial default. Owning pending validation needs a supported stock-preserving replacement '
    'with prior receipts archived, live UUID/BDF verification and wrapper one-shot arming. '
    'Do not call internal upgrade functions, delete ownership receipts, use kernel --reboot '
    'or legacy selectors pinned to removed kernels. Retain stock saved_entry. Review the '
    'recorded compiler/objtool warnings; no mitigation disabling or objtool bypass. '
    'Verify desktop/direct-root resume, UUID mounts, current health and atum-bastion restored state. '
    'Storage resizing, four ext4 data volumes and reviewed cleanup are complete: never repeat them. '
    'Preserve dataset and all source/WIP in /home/ryan/Repos/win/cplusplusloader. '
    'Application Final Validation remains pending; maintain build/validation/gpu-dma-execution/'
    'host-review-20261216.md without replacing the active actionplan. Retain seekable uncompressed '
    'tensors and GPU numeric targets, configurable splits, strict disk/capture DMA, accepted '
    '1.975-TB complete-object budget, explicit 1.5 GB/s useful tensors per drive, persistent '
    'source/crop/channel views, ordered async edits, unequal-batch single-device math, write-only '
    'P2P, default applicable global SyncBatchNorm, preserved LayerNorm and quality-gated optional '
    'alternating normalization. No application DMA/DDP acceptance is established. Defer CPU power tuning.'
)
save(out / 'review-session-before-finish.json', config_path.read_bytes(), 0o600)
save(config_path, orjson.dumps(configuration, option=orjson.OPT_INDENT_2) + b'\n', 0o600)
resume_check = command('/usr/libexec/optimize-drivers-resume-review', '--check')
report['status'] = 'stock-recovery-verified; corrected candidate built, installed package still stale'
report['build_review_utc'] = datetime.now(timezone.utc).isoformat()
report['candidate'] = candidate
report['candidate_dkms'] = orjson.loads((out / 'candidate-dkms.json').read_bytes())
report['final_host_check'] = {'failed_units': [], 'vm': 'running (restored)', 'grub': selection,
                            'gpu_compute_processes': [], 'root_resume': resume_check}
save(report_path, orjson.dumps(report, option=orjson.OPT_INDENT_2) + b'\n')
save(out / 'SESSION-RESUME-next.md', Path('/optimize-drivers/state/SESSION-RESUME.md').read_bytes())
print('Published final stock review and exact-conversation resume prompt; no boot selection changed.')
print(resume_check)
