"""Offline EFI transactions using ordinary temporary files; never access live firmware."""
import contextlib
import io
import json
import os
from pathlib import Path
import runpy
import tempfile
import unittest
from unittest import mock

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/firmware-settings'))


class FirmwareSettings(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.base, self.efi = self.root / 'plans', self.root / 'fake-efivars'
        self.base.mkdir()
        self.efi.mkdir()
        spec = api['field_spec']('fast-boot')
        self.before = bytearray(spec['payload_size'] + 4)
        self.before[:4] = b'\x07\x00\x00\x00'
        self.before[5] = 1
        self.before = bytes(self.before)
        self.target = self.efi / spec['filename']
        self.target.write_bytes(self.before)
        self.set_flags = mock.Mock()
        self.context = mock.patch.dict(api['apply'].__globals__, {
            'BASE': self.base, 'EFIVARS': self.efi, 'identity': lambda: {'test': 'offline'},
            'boot_id': lambda: 'boot-1', 'immutable': lambda path: True,
            'set_immutable': self.set_flags, 'check_write_context': lambda: None})
        self.context.start()
        self.print_context = contextlib.redirect_stdout(io.StringIO())
        self.print_context.__enter__()
        api['plan']('fast-boot', 'disabled')
        self.plan = next(self.base.glob('*/plan.json'))

    def tearDown(self):
        self.print_context.__exit__(None, None, None)
        self.context.stop()
        self.temp.cleanup()

    def test_plan_changes_one_candidate_byte_and_leaves_firmware_file_unchanged(self):
        candidate = (self.plan.parent / 'candidate.bin').read_bytes()
        self.assertEqual([i for i, (a, b) in enumerate(zip(candidate, self.before)) if a != b], [5])
        self.assertEqual(self.target.read_bytes(), self.before)
        self.set_flags.assert_not_called()

    def test_bad_length_attributes_or_unknown_enum_refuse_candidate(self):
        for data in [self.before[:-1], b'\x03' + self.before[1:], self.before[:5] + b'\xff' + self.before[6:]]:
            with self.assertRaises(ValueError):
                api['candidate']('fast-boot', 'disabled', data)

    def test_apply_uses_one_full_write_and_restores_immutability(self):
        with mock.patch.object(os, 'write', wraps=os.write) as write:
            self.assertEqual(api['apply'](self.plan), 0)
            self.assertEqual(write.call_count, 1)
            self.assertEqual(len(write.call_args.args[1]), len(self.before))
        self.assertEqual(self.set_flags.call_args_list, [mock.call(self.target, False), mock.call(self.target, True)])
        self.assertEqual(self.target.read_bytes()[5], 0)
        self.assertTrue((self.base / 'active.json').exists())

    def test_runtime_rejection_is_not_retried_and_restores_immutability(self):
        with mock.patch.object(os, 'write', side_effect=PermissionError('EFI write protected')) as write:
            with self.assertRaises(PermissionError):
                api['apply'](self.plan)
            self.assertEqual(write.call_count, 1)
        self.assertEqual(self.target.read_bytes(), self.before)
        self.assertEqual(self.set_flags.call_args_list[-1], mock.call(self.target, True))
        self.assertTrue((self.base / 'active.json').exists())

    def test_short_write_is_not_retried(self):
        with mock.patch.object(os, 'write', return_value=12) as write:
            with self.assertRaisesRegex(RuntimeError, 'ambiguous'):
                api['apply'](self.plan)
            self.assertEqual(write.call_count, 1)

    def test_stale_plan_refuses_before_clearing_immutable(self):
        self.target.write_bytes(self.before[:-1] + b'\x01')
        with self.assertRaisesRegex(RuntimeError, 'changed since planning'):
            api['apply'](self.plan)
        self.set_flags.assert_not_called()

    def test_unclean_context_refuses_before_any_variable_access(self):
        with mock.patch.dict(api['apply'].__globals__, {'check_write_context': mock.Mock(side_effect=RuntimeError('Oops'))}):
            with self.assertRaisesRegex(RuntimeError, 'Oops'):
                api['apply'](self.plan)
        self.set_flags.assert_not_called()

    def test_reboot_verification_keeps_pending_for_unrelated_changes(self):
        api['apply'](self.plan)
        data = self.target.read_bytes()
        self.target.write_bytes(data[:-1] + b'\x01')
        with mock.patch.dict(api['verify'].__globals__, {'boot_id': lambda: 'boot-2'}):
            self.assertEqual(api['verify'](self.plan), 1)
        self.assertTrue((self.base / 'active.json').exists())

    def test_exact_reboot_readback_releases_pending_transaction(self):
        api['apply'](self.plan)
        with mock.patch.dict(api['verify'].__globals__, {'boot_id': lambda: 'boot-2'}):
            self.assertEqual(api['verify'](self.plan), 0)
        self.assertFalse((self.base / 'active.json').exists())
        record = json.loads((self.plan.parent / 'verification.json').read_text())
        self.assertEqual(record['status'], 'persisted-after-reboot')

    def test_peg_candidate_changes_only_exact_sa_payload_byte(self):
        spec = api['field_spec']('cpu-peg-p2p')
        self.assertEqual((spec['store'], spec['payload_size'], spec['offset'], spec['question_id']),
                         ('SaSetup', 1177, 0x3e5, 0x94f))
        before = b'\x07\x00\x00\x00' + bytes(spec['payload_size'])
        candidate = api['candidate']('cpu-peg-p2p', 'enabled', before)
        self.assertEqual([i for i, (a, b) in enumerate(zip(before, candidate)) if a != b], [0x3e9])
        self.assertEqual(api['candidate']('cpu-peg-p2p', 'disabled', candidate), before)

    def test_dma_quarantine_refuses_firmware_writes(self):
        quarantine = self.root / 'quarantine'
        quarantine.write_text('unresolved')
        # setUp replaces the apply function's check; invoke the original guard
        # directly to verify refusal precedes any live system reads.
        with mock.patch.dict(api['check_write_context'].__globals__, {'DMA_QUARANTINE': quarantine}):
            with self.assertRaisesRegex(RuntimeError, 'quarantined'):
                api['check_write_context']()

    def test_bifurcation_candidate_preserves_all_other_setup_bytes(self):
        spec = api['field_spec']('pcie-bifurcation')
        self.assertEqual((spec['store'], spec['payload_size'], spec['offset'], spec['question_id']),
                         ('Setup', 3355, 0xcb8, 0x134d))
        before = bytearray(self.before)
        before[0xcbc] = 1
        candidate = api['candidate']('pcie-bifurcation', 'auto-x16', bytes(before))
        self.assertEqual([i for i, (a, b) in enumerate(zip(before, candidate)) if a != b], [0xcbc])
        self.assertEqual(api['candidate']('pcie-bifurcation', 'x8-x8', candidate), bytes(before))

    def test_active_storage_refuses_firmware_writes_before_other_reads(self):
        operation = self.root / 'exclusive_operation'
        operation.write_text('resize')
        with mock.patch.dict(api['check_write_context'].__globals__, {'DMA_QUARANTINE': self.root / 'absent'}), \
                mock.patch.object(Path, 'glob', return_value=[operation]):
            with self.assertRaisesRegex(RuntimeError, 'storage before firmware'):
                api['check_write_context']()


if __name__ == '__main__':
    unittest.main()
