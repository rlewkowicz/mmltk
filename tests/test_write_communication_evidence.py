"""The native profile needs its own capability proof as well as collective data."""
from pathlib import Path
import runpy
import unittest

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/qualify-write-communication'))


class WriteCommunicationEvidence(unittest.TestCase):
    def data(self):
        return '\n'.join(f'rank {rank} size {1 << power}: 0 wrong of {(1 << power) // 4} elements'
                         for rank in (0, 1) for power in range(10, 25)) + '\nvia VRAM\n'

    def test_collectives_alone_do_not_prove_new_native_path(self):
        with self.assertRaisesRegex(RuntimeError, 'capability evidence'):
            api['verify_case'](self.data(), 0, 'direct')
        api['verify_case'](self.data() + 'VRAMShare WRITE_ONLY_DIRECT receiver publication checked both ways', 0, 'direct')

    def test_unsafe_native_helper_cannot_be_an_ordinary_validation_failure(self):
        for text, code in [(self.data() + 'DIRECT_PUBLICATION_UNSAFE', 0), (self.data(), 4)]:
            with self.assertRaises(TimeoutError):
                api['verify_case'](text, code, 'direct')

    def test_copy_engine_requires_its_own_capability(self):
        direct = self.data() + 'VRAMShare WRITE_ONLY_DIRECT receiver publication checked both ways'
        ce = self.data() + 'VRAMShare WRITE_ONLY_CE receiver publication checked both ways'
        api['verify_case'](ce, 0, 'vram')
        for data, mode in [(direct, 'vram'), (ce, 'direct')]:
            with self.assertRaisesRegex(RuntimeError, 'capability evidence'):
                api['verify_case'](data, 0, mode)
