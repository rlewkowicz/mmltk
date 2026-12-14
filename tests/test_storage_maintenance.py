"""Reject unsafe geometry before any partition-writing command is available."""
import copy
from pathlib import Path
import runpy
import unittest

MODULE = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/storage-maintenance'))


class StorageGeometry(unittest.TestCase):
    def setUp(self):
        self.device = {'sector_bytes': 512, 'existing_btrfs_partuuid': 'a',
                       'existing_start_sector': 2048, 'existing_size_sectors': 8388608,
                       'proposed_btrfs_size_sectors': 4194304,
                       'proposed_data_start_sector': 4196352,
                       'proposed_data_size_sectors': 4194304}
        self.table = {'label': 'gpt', 'sectorsize': 512, 'lastlba': 8390655,
                      'partitions': [{'uuid': 'A', 'start': 2048, 'size': 8388608}]}

    def test_exact_tail_preserves_original_table(self):
        before = copy.deepcopy(self.table)
        MODULE['validate_geometry'](self.device, self.table)
        self.assertEqual(self.table, before)

    def test_changed_original_start_is_refused(self):
        self.table['partitions'][0]['start'] += 2048
        with self.assertRaisesRegex(RuntimeError, 'original layout'):
            MODULE['validate_geometry'](self.device, self.table)

    def test_overlap_and_gap_are_refused(self):
        for difference in (-2048, 2048):
            with self.subTest(difference=difference):
                candidate = dict(self.device)
                candidate['proposed_data_start_sector'] += difference
                with self.assertRaisesRegex(RuntimeError, 'overlaps|gap'):
                    MODULE['validate_geometry'](candidate, self.table)

    def test_missing_uuid_is_refused(self):
        self.device['existing_btrfs_partuuid'] = 'different'
        with self.assertRaisesRegex(RuntimeError, 'UUID is absent'):
            MODULE['validate_geometry'](self.device, self.table)

    def test_existing_crossing_partition_is_refused(self):
        self.table['partitions'].append({'uuid': 'B', 'start': 4000000, 'size': 300000})
        with self.assertRaisesRegex(RuntimeError, 'occupies'):
            MODULE['validate_geometry'](self.device, self.table)

    def test_size_extension_and_gpt_overflow_are_refused(self):
        self.device['proposed_data_size_sectors'] += 2048
        with self.assertRaisesRegex(RuntimeError, 'end boundary'):
            MODULE['validate_geometry'](self.device, self.table)
        self.device['proposed_data_size_sectors'] -= 2048
        self.table['lastlba'] -= 2048
        with self.assertRaisesRegex(RuntimeError, 'exceeds'):
            MODULE['validate_geometry'](self.device, self.table)


if __name__ == '__main__':
    unittest.main()
