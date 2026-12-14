import copy
import json
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest import mock

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/campaign-next'))


class CampaignCompletionTests(unittest.TestCase):
    def setUp(self):
        self.report = {'boot_id': 'current', 'status': 'passed-smoke-tests',
                       'stages': [{'name': name, 'status': 'passed', 'exit_code': 0}
                                  for name in sorted(api['REQUIRED'])]}
        self.manifest = {'firmware_unlock': True}

    def passed(self, report=None, manifest=None, boot_id='current'):
        return api['campaign_passed'](report or self.report, manifest or self.manifest, boot_id)

    def test_complete_current_trial_can_finish_campaign(self):
        self.assertTrue(self.passed())

    def test_failed_skipped_or_running_stage_keeps_campaign_open(self):
        for status in ('failed', 'skipped', 'running', 'timeout'):
            report = copy.deepcopy(self.report)
            report['stages'][0]['status'] = status
            self.assertFalse(self.passed(report))

    def test_missing_or_duplicate_stage_cannot_finish_campaign(self):
        report = copy.deepcopy(self.report)
        report['stages'].pop()
        self.assertFalse(self.passed(report))
        report = copy.deepcopy(self.report)
        report['stages'].append(report['stages'][0])
        self.assertFalse(self.passed(report))

    def test_old_boot_or_no_unlock_comparison_cannot_finish_campaign(self):
        self.assertFalse(self.passed(boot_id='different'))
        self.assertFalse(self.passed(manifest={'firmware_unlock': False}))

    def test_interruption_or_outstanding_process_cannot_finish_campaign(self):
        for key in ('interrupted', 'process_still_present'):
            report = copy.deepcopy(self.report)
            report['stages'][0][key] = True
            self.assertFalse(self.passed(report))

    def test_failure_summary_or_nonzero_exit_cannot_finish_campaign(self):
        report = copy.deepcopy(self.report)
        report['status'] = 'completed-with-failures-or-skips'
        self.assertFalse(self.passed(report))
        report = copy.deepcopy(self.report)
        report['stages'][0]['exit_code'] = 1
        self.assertFalse(self.passed(report))


class CampaignSelectionTests(unittest.TestCase):
    def run_campaign(self, args=(), unsafe=False):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            root = base / 'project'
            config = base / 'campaign.json'
            config.write_text(json.dumps({'enabled': True, 'phase': 'tests'}))
            files = {
                '/proc/sys/kernel/random/boot_id': 'current',
                '/proc/cmdline': 'optimize_dma_test=1',
                '/etc/optimize-drivers/test-boot/normal-entry': 'stock',
                '/etc/optimize-drivers/test-boot/manifest.json': json.dumps({'kernel': 'test', 'firmware_unlock': True}),
                '/boot/loader/entries/trial.conf': 'linux /vmlinuz-test\ninitrd /initramfs-test.img\noptions optimize_dma_test=1 systemd.unit=graphical.target oops=panic panic=30 nmi_watchdog=panic,1 softlockup_panic=1\n',
            }
            def mapped_path(name):
                return base / str(name).lstrip('/')
            for name, value in files.items():
                path = mapped_path(name)
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(value)
            evidence = root / 'state/boot-tests/current'
            evidence.mkdir(parents=True)
            (evidence / 'result.json').write_text(json.dumps({'status': 'completed-with-failures-or-skips'}))
            audit = root / 'state/boot-audit'
            audit.mkdir()
            (audit / 'test-entry-id').write_text('trial')
            disarm = mock.Mock()
            bounded = mock.Mock(return_value={'status': 'passed'})
            def save(path, value):
                path.write_text(json.dumps(value))
            boot = {'utc_now': lambda: 'now', 'save': save, 'disarm': disarm,
                    'kernel_health': lambda out: None, 'check_files': lambda manifest: None,
                    'run_bounded': bounded}
            guard = {'read_recovery_records': lambda out: ([], unsafe),
                     'needs_recovery': lambda desktop, taint, rows, uncertain: uncertain}
            globals_ = api['main'].__globals__
            with mock.patch.dict(globals_, {'ROOT': root, 'CONFIG': config, 'Path': mapped_path}), \
                 mock.patch.object(globals_['sys'], 'argv', ['campaign-next', *args]), \
                 mock.patch.object(globals_['os'], 'geteuid', return_value=0), \
                 mock.patch.object(globals_['runpy'], 'run_path', side_effect=[boot, guard]), \
                 mock.patch.object(globals_['subprocess'], 'run', return_value=mock.Mock(returncode=0)), \
                 mock.patch.object(globals_['subprocess'], 'check_output', return_value='saved_entry=stock\nnext_entry=trial\n'):
                status = api['main']()
            result = json.loads((root / 'state/test-campaign/current/result.json').read_text())
            return status, result, bounded, disarm

    def test_automatic_resume_keeps_stock_for_a_later_crash(self):
        status, result, bounded, disarm = self.run_campaign()
        self.assertEqual(status, 0)
        self.assertEqual(result['status'], 'awaiting-reviewed-restart')
        bounded.assert_not_called()
        disarm.assert_called_once()

    def test_reviewed_planned_restart_selects_trial(self):
        reason = 'UVC 1.00 negotiation fixed after matching kernel source review'
        status, result, bounded, _ = self.run_campaign(['--select-reviewed', reason])
        self.assertEqual(status, 0)
        self.assertEqual(result['reviewed_reason'], reason)
        self.assertEqual(result['status'], 'next-trial-selected')
        self.assertEqual(bounded.call_args.args[0], ['grub2-reboot', 'trial'])

    def test_unsafe_cleanup_blocks_even_a_reviewed_restart(self):
        status, result, bounded, _ = self.run_campaign(
            ['--select-reviewed', 'A reviewed change cannot override incomplete cleanup'], unsafe=True)
        self.assertEqual(status, 1)
        self.assertEqual(result['status'], 'stock-recovery-retained')
        bounded.assert_not_called()
