#!/usr/bin/python3
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import shutil
import orjson

out = Path(__file__).parent
root = Path('/optimize-drivers')
boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
assert boot == out.name
plan = Path('/var/lib/optimize-drivers/firmware-plans/f091fe05a3f646848479ed74d9b67536')
transaction = orjson.loads((plan / 'transaction.json').read_bytes())
assert transaction['boot_id'] == boot and transaction['status'] == 'runtime-readback-matched-awaiting-reboot'
assert transaction['immutable_restored']

def publish(path, data, mode=0o600):
    temp = path.with_name(path.name + '.handoff.tmp')
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    with os.fdopen(fd, 'wb') as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())
    os.replace(temp, path)
    fd = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)

session = root / 'state/SESSION-RESUME.md'
shutil.copy2(session, out / 'SESSION-RESUME-before.md')
publish(session, (out / 'SESSION-RESUME-next.md').read_bytes())
config_path = Path('/etc/optimize-drivers/review-session.json')
shutil.copy2(config_path, out / 'review-session-before.json')
config = orjson.loads(config_path.read_bytes())
assert config['session_id'] == '01a270b0-5b4b-7771-a093-3d60616bab95' and config['directory'] == str(root)
config['prompt'] = (
    'Reboot completed. Continue this exact conversation in /optimize-drivers. '
    'Read state/SESSION-RESUME.md and state/storage-reclaim-current first, then docs/postboot-20261216.md. '
    'The PCIe X8/X8 to Auto/full-x16 BIOS transaction f091fe05a3f646848479ed74d9b67536 was APPLIED ONCE '
    'on boot e497d344-05c4-4023-b3cc-66d443f1c964 with exact runtime readback; VERIFY ONLY after reboot, never reapply. '
    'This restart selected stock 7.3.9-200.fc44.x86_64 to complete recovery and check firmware persistence, GPU link widths '
    'and any PCI address changes. Verify the desktop/direct-root resume, pending transaction, UUID mounts, current health '
    'and atum-bastion managed-save resume. Rediscover GPUs by UUID before any DMA trial: enrolled package pins old BDFs '
    '01:00.0 and 09:00.0. Preserve stock saved_entry; fresh planned DMA trials must use the wrapper one-shot from stock '
    'only after current identities and cleanup are verified. Do not use legacy selectors pinned to removed kernels. '
    'Storage resizing, four ext4 volumes and reviewed cleanup are complete; never repeat them. Preserve '
    '/home/ryan/Repos/win/cplusplusloader/dataset and existing source/WIP. Application Final Validation is pending; '
    'maintain its host-review-20261216.md handoff without replacing the active plan or claiming application DMA/DDP success. '
    'Retain seekable uncompressed tensors, configurable splits, strict disk/capture DMA, accepted approximately 1.975-TB '
    'complete-object capacity, explicit 1.5 GB/s useful-tensor target per drive, persistent source/crop/channel views '
    'and ordered asynchronous edits, unequal-batch single-device math, write-only P2P, default applicable global '
    'SyncBatchNorm, preserved LayerNorm and quality-gated optional alternating normalization. Defer CPU power tuning.'
)
publish(config_path, orjson.dumps(config, option=orjson.OPT_INDENT_2) + b'\n')
report_path = out / 'review.json'
report = orjson.loads(report_path.read_bytes())
report['firmware']['status'] = 'runtime-readback-matched-awaiting-reboot; VERIFY ONLY'
report['firmware']['transaction'] = transaction
report['updated_utc'] = datetime.now(timezone.utc).isoformat()
publish(report_path, orjson.dumps(report, option=orjson.OPT_INDENT_2) + b'\n')
app = Path('/home/ryan/Repos/win/cplusplusloader')
receipt = {'boot_id': boot, 'utc': report['updated_utc'], 'session_id': config['session_id'],
           'app_plan_change': 'only evidence pointer added under existing Final Validation; no replacement',
           'files': {str(path): hashlib.sha256(path.read_bytes()).hexdigest() for path in
                     (session, config_path, app / 'actionplan.md',
                      app / 'build/validation/gpu-dma-execution/host-review-20261216.md')}}
publish(out / 'handoff.json', orjson.dumps(receipt, option=orjson.OPT_INDENT_2) + b'\n')
print(orjson.dumps(receipt).decode())
