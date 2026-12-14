"""A successful ioctl or changed sentinel alone cannot qualify storage DMA."""
from pathlib import Path
import runpy
import unittest

verify = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/run-storage-test'))['verify_evidence']
GOOD = '\n'.join([f'round={i} bytes_checked=4096 wrong=0 guard_errors=0 changed=4080 reference_stable=1' for i in (0, 1)])
GOOD += '\nPASS: two 4096-byte NVMe reads into non-host-visible 3090 VRAM; backend=nvme-helper; full payload and guards checked.\n'


class StorageEvidence(unittest.TestCase):
    def test_complete_two_rounds_pass(self):
        verify(GOOD)

    def test_rejects_corruption_overruns_and_changing_source(self):
        for old, new in [('wrong=0', 'wrong=10'), ('guard_errors=0', 'guard_errors=1'),
                         ('reference_stable=1', 'reference_stable=0'), ('changed=4080', 'changed=0'),
                         ('bytes_checked=4096', 'bytes_checked=512')]:
            with self.subTest(new=new), self.assertRaises(RuntimeError):
                verify(GOOD.replace(old, new, 1))

    def test_rejects_missing_round_or_success_marker(self):
        for text in [GOOD.split('\n', 1)[1], GOOD.replace('round=1', 'round=0'), GOOD.split('PASS:')[0]]:
            with self.assertRaises(RuntimeError):
                verify(text)


if __name__ == '__main__':
    unittest.main()
