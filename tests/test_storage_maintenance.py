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


class RecoveredTailGeometry(StorageGeometry):
    def setUp(self):
        super().setUp()
        self.device['operation'] = 'append-free-tail'
        self.device['existing_size_sectors'] = self.device['proposed_btrfs_size_sectors']
        self.table['partitions'][0]['size'] = self.device['existing_size_sectors']

    def test_size_extension_and_gpt_overflow_are_refused(self):
        for field in ('proposed_btrfs_size_sectors', 'proposed_data_size_sectors'):
            with self.subTest(field=field):
                candidate = dict(self.device)
                candidate[field] += 2048
                with self.assertRaisesRegex(RuntimeError, 'preserve|exceeds'):
                    MODULE['validate_geometry'](candidate, self.table)

    def test_existing_partition_cannot_be_shrunk_again(self):
        self.device['proposed_btrfs_size_sectors'] -= 2048
        with self.assertRaisesRegex(RuntimeError, 'preserve'):
            MODULE['validate_geometry'](self.device, self.table)

    def test_wholly_free_tail_occupied_by_other_partition_is_refused(self):
        self.table['partitions'].append({'uuid': 'B', 'start': 6000000, 'size': 1000})
        with self.assertRaisesRegex(RuntimeError, 'occupies'):
            MODULE['validate_geometry'](self.device, self.table)


class DeviceStats(unittest.TestCase):
    def test_nvme_renumbering_does_not_change_identity(self):
        values = {'write_io_errs': 20580, 'read_io_errs': 910, 'flush_io_errs': 0,
                  'corruption_errs': 0, 'generation_errs': 2}
        first = ''.join(f'[/dev/nvme3n1p1].{key} {value}\n' for key, value in values.items())
        second = first.replace('nvme3', 'nvme0')
        self.assertEqual(MODULE['normalize_device_stats'](first, {'/dev/nvme3n1p1': 'stable'}),
                         MODULE['normalize_device_stats'](second, {'/dev/nvme0n1p1': 'stable'}))
        with self.assertRaisesRegex(RuntimeError, 'Incomplete'):
            MODULE['normalize_device_stats'](first.splitlines()[0], {'/dev/nvme3n1p1': 'stable'})
        with self.assertRaisesRegex(RuntimeError, 'Unexpected'):
            MODULE['normalize_device_stats'](second, {'/dev/nvme3n1p1': 'stable'})


if __name__ == '__main__':
    unittest.main()
