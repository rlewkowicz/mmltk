"""Recovery decisions: an unsupported probe is distinct from a timed-out kernel operation."""
from pathlib import Path
import runpy
import unittest
import tempfile
import orjson

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/desktop-guard'))


class DesktopRecovery(unittest.TestCase):
    def test_active_desktop_and_clean_unsupported_probe_does_not_reboot(self):
        self.assertFalse(api['needs_recovery'](True, 4096, [{'status': 'failed'}]))

    def test_absent_desktop_requests_stock_reboot(self):
        self.assertTrue(api['needs_recovery'](False, 0, []))

    def test_oops_or_timeout_reboots_even_if_gdm_reports_active(self):
        self.assertTrue(api['needs_recovery'](True, 128, []))
        self.assertTrue(api['needs_recovery'](True, 0, [{'status': 'timeout'}]))
        self.assertTrue(api['needs_recovery'](True, 0, [{'status': 'failed', 'process_still_present': True}]))
        self.assertTrue(api['needs_recovery'](True, 0, [{'status': 'running'}]))

    def test_malformed_or_missing_evidence_requires_recovery(self):
        with tempfile.TemporaryDirectory() as path:
            out = Path(path)
            for data in [None, [], {'stages': None}, {'stages': [None]}]:
                (out / 'result.json').write_bytes(orjson.dumps(data))
                rows, uncertain = api['read_recovery_records'](out)
                self.assertTrue(api['needs_recovery'](True, 0, rows, uncertain))

    def test_service_timeout_and_failed_cleanup_require_recovery(self):
        with tempfile.TemporaryDirectory() as path:
            out = Path(path)
            (out / 'result.json').write_bytes(orjson.dumps({'status': 'completed-with-failures-or-skips', 'stages': []}))
            for data in [{'service_result': 'timeout', 'actions': []},
                         {'service_result': 'success', 'actions': [{'status': 'failed'}]}]:
                (out / 'finish.json').write_bytes(orjson.dumps(data))
                rows, uncertain = api['read_recovery_records'](out)
                self.assertTrue(api['needs_recovery'](True, 0, rows, uncertain))


if __name__ == '__main__':
    unittest.main()
