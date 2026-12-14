"""CPU-only checks of boot-test timeout and failure handling."""
from pathlib import Path
import os
import runpy
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock
import orjson

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/boot-test'))


class BootTest(unittest.TestCase):
    def test_stock_selection_requires_no_remaining_boot_override(self):
        verify = api['stock_selection_verified']
        self.assertTrue(verify('saved_entry=stock\nboot_success=1\n', 'stock'))
        self.assertFalse(verify('saved_entry=stock\nnext_entry=trial\n', 'stock'))
        self.assertFalse(verify('saved_entry=stock\nprev_saved_entry=trial\n', 'stock'))
        self.assertFalse(verify('saved_entry=other\n', 'stock'))

    def test_recovery_continues_despite_failed_log_sync(self):
        with tempfile.TemporaryDirectory() as path:
            out = Path(path)
            with mock.patch.object(os, 'fsync', side_effect=OSError('read-only evidence filesystem')):
                result = api['run_bounded']([sys.executable, '-c', 'print("cleanup ran")'],
                                            out / 'log', 2, recovery=True)
            self.assertEqual(result['status'], 'passed')
            self.assertIn('cleanup ran', (out / 'log').read_text())

    def test_hardware_command_is_not_started_if_log_sync_fails(self):
        with tempfile.TemporaryDirectory() as path:
            out = Path(path)
            with mock.patch.object(os, 'fsync', side_effect=OSError('read-only evidence filesystem')), \
                 mock.patch.object(subprocess, 'Popen') as spawn:
                with self.assertRaises(OSError):
                    api['run_bounded'](['must-not-execute'], out / 'log', 2)
            spawn.assert_not_called()

    def test_stage_intent_survives_interruption_before_result(self):
        with tempfile.TemporaryDirectory() as path:
            out = Path(path)
            record = {'stages': []}
            def interrupted(command, log, seconds, env):
                persisted = orjson.loads((out / 'result.json').read_bytes())
                self.assertEqual(persisted['stages'][0]['status'], 'running')
                self.assertIn('started_utc', persisted['stages'][0])
                raise RuntimeError('simulated interruption')
            with self.assertRaisesRegex(RuntimeError, 'interruption'):
                api['execute_stages']([{'name': 'dma', 'command': ['never-executed'], 'timeout': 1}],
                                      out, record, lambda out: None, interrupted)
            events = [orjson.loads(row) for row in (out / 'events.jsonl').read_bytes().splitlines()]
            self.assertEqual(events[0]['event'], 'stage-start')
            self.assertIn('monotonic_seconds', events[0])

    def test_failed_durable_write_keeps_prior_record(self):
        with tempfile.TemporaryDirectory() as path:
            target = Path(path) / 'result.json'
            api['save'](target, {'status': 'old'})
            with mock.patch.object(os, 'fsync', side_effect=OSError('simulated disk failure')):
                with self.assertRaises(OSError):
                    api['save'](target, {'status': 'new'})
            self.assertEqual(orjson.loads(target.read_bytes())['status'], 'old')

    def test_finish_does_not_parse_corrupt_manifest(self):
        with tempfile.TemporaryDirectory() as path:
            root = Path(path)
            (root / 'manifest.json').write_text('{corrupt')
            (root / 'normal-entry').write_text('stock-entry\n')
            (root / 'cmdline').write_text('optimize_dma_test=1')
            (root / 'boot-id').write_text('test-boot')
            calls = []
            def fake_path(value):
                return {'/proc/cmdline': root / 'cmdline',
                        '/proc/sys/kernel/random/boot_id': root / 'boot-id'}.get(value, Path(value))
            with mock.patch.dict(api['main'].__globals__, {'CONFIG': root, 'ROOT': root, 'Path': fake_path,
                                 'finish': lambda manifest, out: calls.append(manifest)}), \
                 mock.patch.object(os, 'geteuid', return_value=0), \
                 mock.patch.object(sys, 'argv', ['boot-test', '--finish']):
                api['main']()
            self.assertEqual(calls, [{'normal_entry': 'stock-entry'}])

    def test_command_log_records_start_and_end_times(self):
        with tempfile.TemporaryDirectory() as path:
            out = Path(path)
            result = api['run_bounded']([sys.executable, '-c', 'print("test")'], out / 'log', 2)
            rows = [orjson.loads(row) for row in (out / 'events.jsonl').read_bytes().splitlines()]
            self.assertEqual([row['event'] for row in rows], ['command-start', 'command-finish'])
            self.assertEqual(rows[0]['id'], rows[1]['id'])
            self.assertLessEqual(rows[0]['monotonic_seconds'], rows[1]['monotonic_seconds'])
            self.assertEqual(result['status'], 'passed')

    def test_wrapper_cancellation_reaps_its_child_session(self):
        with tempfile.TemporaryDirectory() as path:
            directory = Path(path)
            child = "import os,sys,time; from pathlib import Path; Path(sys.argv[1]).write_text(str(os.getpid())); time.sleep(30)"
            wrapper = ("import runpy,sys; from pathlib import Path; "
                       f"api=runpy.run_path({str(Path(__file__).resolve().parents[1] / 'scripts/boot-test')!r}); "
                       f"result=api['run_bounded']([sys.executable,'-c',{child!r},{str(directory / 'pid')!r}],"
                       f"Path({str(directory / 'log')!r}),30,grace=0.2); "
                       "sys.exit(124 if result['status']=='timeout' else 1)")
            proc = subprocess.Popen([sys.executable, '-c', wrapper], stdout=subprocess.DEVNULL)
            child_pid = None
            try:
                until = time.monotonic() + 5
                while not (directory / 'pid').exists() and time.monotonic() < until:
                    time.sleep(0.02)
                child_pid = int((directory / 'pid').read_text())
                proc.send_signal(signal.SIGTERM)
                self.assertEqual(proc.wait(timeout=3), 124)
                with self.assertRaises(ProcessLookupError):
                    os.kill(child_pid, 0)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=3)
                if child_pid is not None:
                    try:
                        os.kill(child_pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass

    def test_nvme_fault_detection_does_not_match_normal_timeout_setting(self):
        self.assertIsNotNone(api['KERNEL_ERRORS'].search('nvme nvme0: I/O tag 12 opcode 0x2 QID 1 timeout, aborting'))
        self.assertIsNone(api['KERNEL_ERRORS'].search('nvme nvme0: Shutdown timeout set to 10 seconds'))

    def test_iommu_fault_stops_dma_but_initialization_does_not(self):
        self.assertIsNotNone(api['KERNEL_ERRORS'].search(
            'DMAR: [DMA Write NO_PASID] Request device [00:14.0] fault addr 0x4028000000 [fault reason 0x05]'))
        self.assertIsNotNone(api['KERNEL_ERRORS'].search('DMAR: DRHD: handling fault status reg 2'))
        self.assertIsNone(api['KERNEL_ERRORS'].search('DMAR: IOMMU enabled'))

    def test_nested_timeout_exit_stops_the_outer_runner(self):
        with tempfile.TemporaryDirectory() as path:
            result = api['run_bounded']([sys.executable, '-c', 'raise SystemExit(124)'], Path(path) / 'log', 2)
        self.assertEqual(result['status'], 'timeout')

    def test_kernel_error_on_last_stage_cannot_pass_campaign(self):
        record = {'stages': []}
        stages = [{'name': 'last', 'command': ['unused'], 'timeout': 1}]
        def runner(command, log, seconds, env):
            return {'status': 'passed', 'log': str(log)}
        with tempfile.TemporaryDirectory() as path:
            api['execute_stages'](stages, Path(path), record, lambda out: 'new kernel Oops', runner)
        self.assertNotEqual(record['status'], 'passed-smoke-tests')

    def test_nonzero_is_recorded_without_raising(self):
        with tempfile.TemporaryDirectory() as path:
            result = api['run_bounded']([sys.executable, '-c', 'raise SystemExit(7)'], Path(path) / 'log', 2)
        self.assertEqual(result['status'], 'failed')
        self.assertEqual(result['exit_code'], 7)

    def test_timeout_kills_process_that_ignores_term(self):
        with tempfile.TemporaryDirectory() as path:
            result = api['run_bounded']([sys.executable, '-c',
                'import signal,time; signal.signal(signal.SIGTERM,signal.SIG_IGN); time.sleep(30)'],
                Path(path) / 'log', 0.3, grace=0.2)
        self.assertEqual(result['status'], 'timeout')
        self.assertFalse(result['process_still_present'])
        self.assertLess(result['elapsed_seconds'], 3)

    def exercise(self, status='passed', error=None, required=False):
        called = []
        def runner(command, log, seconds, env):
            called.append(command)
            return {'status': status, 'log': str(log)}
        stages = [{'name': str(i), 'command': [str(i)], 'timeout': 1, 'required': required} for i in range(3)]
        record = {'stages': []}
        with tempfile.TemporaryDirectory() as path:
            api['execute_stages'](stages, Path(path), record, lambda out: error, runner)
        return called, record

    def test_new_kernel_error_stops_subsequent_tests(self):
        called, record = self.exercise(error='Kernel Oops recorded')
        self.assertEqual(len(called), 1)
        self.assertEqual([s['status'] for s in record['stages']], ['passed', 'skipped', 'skipped'])

    def test_timeout_stops_subsequent_tests(self):
        called, record = self.exercise(status='timeout')
        self.assertEqual(len(called), 1)
        self.assertNotEqual(record['status'], 'passed-smoke-tests')

    def test_driver_preparation_failure_stops_gpu_tests(self):
        called, _ = self.exercise(status='failed', required=True)
        self.assertEqual(len(called), 1)

    def test_ordinary_unsupported_test_does_not_block_other_probes(self):
        called, record = self.exercise(status='failed')
        self.assertEqual(len(called), 3)
        self.assertNotEqual(record['status'], 'passed-smoke-tests')


if __name__ == '__main__':
    unittest.main()
