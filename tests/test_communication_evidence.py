"""An exit code or route label alone must never qualify a DMA transport."""
from pathlib import Path
import runpy
import unittest

verify = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/qualify-communication'))['verify_case']
clean_environment = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/qualify-communication'))['clean_environment']

def valid(route='via VRAM'):
    return route + '\n' + '\n'.join(
        f'rank {rank} size {1 << power}: 0 wrong of 256 elements'
        for rank in (0, 1) for power in range(10, 25))

class EvidenceTests(unittest.TestCase):
    def test_native_library_path_survives_tuning_cleanup(self):
        result = clean_environment({'LD_LIBRARY_PATH': '/pinned/cuda/lib64', 'LD_PRELOAD': '/unwanted.so',
                                    'NCCL_P2P_DISABLE': '1', 'VRAMSHARE_CUDA_PULL': '1'})
        self.assertEqual(result, {'LD_LIBRARY_PATH': '/pinned/cuda/lib64'})

    def test_full_integrity_and_direct_route(self):
        verify(valid(), 0, 'vram')
        verify(valid('via P2P/CUMEM'), 0, 'cuda-layer')

    def test_zero_exit_without_data_is_rejected(self):
        with self.assertRaises(RuntimeError):
            verify('via VRAM\nALL OK', 0, 'vram')

    def test_partial_rank_or_size_is_rejected(self):
        for output in (valid().replace('rank 1', 'rank 2'), valid().replace('size 1024:', 'size 512:')):
            with self.assertRaises(RuntimeError):
                verify(output, 0, 'vram')

    def test_ten_wrong_does_not_match_zero_wrong(self):
        with self.assertRaises(RuntimeError):
            verify(valid().replace('0 wrong', '10 wrong', 1), 0, 'direct')

    def test_fallback_cannot_pass_as_dma(self):
        for suffix in ('\nvia SHM', '\nvia NET/Socket', '\nthis pair goes through host memory instead'):
            with self.assertRaises(RuntimeError):
                verify(valid() + suffix, 0, 'direct')

    def test_failed_process_is_rejected(self):
        with self.assertRaises(RuntimeError):
            verify(valid(), 2, 'direct')

    def test_host_baseline_is_allowed_but_not_a_direct_pass(self):
        verify(valid('via SHM'), 0, 'baseline')
        with self.assertRaises(RuntimeError):
            verify(valid('via SHM'), 0, 'vram')

if __name__ == '__main__':
    unittest.main()
