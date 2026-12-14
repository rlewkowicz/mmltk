import copy
import json
from pathlib import Path
import runpy
import unittest

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/run-publication-probe'))


class PublicationEvidenceTests(unittest.TestCase):
    def rows(self, negative=False):
        steps = 1 if negative else api['STEPS']
        return [{'source_pci': a, 'destination_pci': b, 'bytes_per_step': api['BYTES'],
                 'steps_expected': steps, 'steps_completed': steps, 'words_checked': api['BYTES'] // 4 * steps,
                 'sender_steps_completed': steps, 'cleanup_complete': True,
                 'wrong': api['BYTES'] // 4 if negative else 0, 'guard_errors': 0, 'timeouts': 0,
                 'initial_wrong': 0, 'initial_guard_errors': 0, 'initial_tail': 0,
                 'initial_words_checked': api['BYTES'] // 4,
                 'initial_guard_words_checked': 2046,
                 'late_completed': 1 if negative else 0,
                 'late_words_checked': api['BYTES'] // 4 if negative else 0,
                 'late_guard_words_checked': 2046 if negative else 0,
                 'late_tail': 2 if negative else 0, 'late_wrong': 0, 'late_guard_errors': 0,
                 'guard_words_checked': (2 * (4096 // 4) - 2) * steps,
                 'memory_flags': 1, 'tail_location': 'receiver_vram_same_allocation',
                 'owner_mapping': 'local_drm_rm', 'sender_mapping': 'foreign_drm_rm', 'vulkan_export_types': 512,
                 'sequence_errors': 0, 'sender_abort': 0, 'receiver_abort': 0, 'accepted': True,
                 'negative_control': negative, 'peer_reads': False, 'host_payload': False}
                for a, b in sorted(api['PAIRS'])]

    def output(self, rows, negative=False):
        return '\n'.join(['PUBLICATION_RESULT ' + json.dumps(row) for row in rows] +
                         ['NEGATIVE_CONTROL_DETECTED' if negative else 'DIRECT_PUBLICATION_PASS'])

    def test_full_positive_and_detected_negative_are_distinct(self):
        for negative in (False, True):
            self.assertEqual(len(api['verify_evidence'](self.output(self.rows(negative), negative), negative, 0)), 2)

    def test_undetected_broken_publication_fails_the_negative_control(self):
        rows = self.rows(True)
        rows[0]['wrong'] = 0
        with self.assertRaises(RuntimeError):
            api['verify_evidence'](self.output(rows, True), True, 0)

    def test_missing_direction_or_partial_check_cannot_pass(self):
        for rows in (self.rows()[:1], self.rows() * 2):
            with self.assertRaises(RuntimeError):
                api['verify_evidence'](self.output(rows), False, 0)
        rows = self.rows()
        rows[0]['words_checked'] -= 1
        with self.assertRaises(RuntimeError):
            api['verify_evidence'](self.output(rows), False, 0)

    def test_corruption_timeout_peer_reads_or_host_payload_are_rejected(self):
        for key, value in [('wrong', 1), ('guard_errors', 1), ('timeouts', 1),
                           ('peer_reads', True), ('host_payload', True), ('cleanup_complete', False),
                           ('sender_steps_completed', 0)]:
            rows = copy.deepcopy(self.rows())
            rows[0][key] = value
            with self.assertRaises(RuntimeError):
                api['verify_evidence'](self.output(rows), False, 0)

    def test_marker_alone_and_nonzero_exit_do_not_pass(self):
        with self.assertRaises(RuntimeError):
            api['verify_evidence']('DIRECT_PUBLICATION_PASS\n', False, 0)
        with self.assertRaises(RuntimeError):
            api['verify_evidence'](self.output(self.rows()), False, 1)

    def test_unsafe_or_incomplete_cleanup_retains_quarantine(self):
        self.assertTrue(api['cleanup_is_proven'](self.output(self.rows()), 0))
        self.assertTrue(api['cleanup_is_proven'](self.output(self.rows()), 1))
        self.assertFalse(api['cleanup_is_proven'](self.output(self.rows()), 4))
        for output in ('', 'PUBLICATION_RESULT null', 'PUBLICATION_RESULT {',
                       self.output(self.rows()[:1]), 'DIRECT_PUBLICATION_UNSAFE\n' + self.output(self.rows())):
            self.assertFalse(api['cleanup_is_proven'](output, 1))
        for field, value in [('cleanup_complete', False), ('timeouts', 1)]:
            rows = self.rows()
            rows[0][field] = value
            self.assertFalse(api['cleanup_is_proven'](self.output(rows), 1))

    def test_initial_state_and_sequence_failures_cannot_pass(self):
        for field in ('initial_wrong', 'initial_guard_errors', 'initial_tail', 'sequence_errors',
                      'sender_abort', 'receiver_abort', 'accepted'):
            rows = self.rows()
            del rows[0][field]
            with self.assertRaises(RuntimeError):
                api['verify_evidence'](self.output(rows), False, 0)

    def test_negative_control_requires_late_payload_arrival(self):
        rows = self.rows(True)
        rows[0]['late_words_checked'] = 0
        with self.assertRaises(RuntimeError):
            api['verify_evidence'](self.output(rows, True), True, 0)

    def test_only_explicit_prework_cleanup_allows_setup_failure_recovery(self):
        cleanup = {'cleanup_complete': True, 'work_submitted': False, 'any_work_submitted': False,
                   'vulkan_work_submitted': False, 'cuda_work_submitted': False}
        output = 'PUBLICATION_CLEANUP ' + json.dumps(cleanup)
        self.assertTrue(api['cleanup_is_proven'](output, 2))
        self.assertFalse(api['cleanup_is_proven'](output, 4))
        for key in cleanup:
            changed = dict(cleanup)
            del changed[key]
            self.assertFalse(api['cleanup_is_proven']('PUBLICATION_CLEANUP ' + json.dumps(changed), 2))
        cleanup['any_work_submitted'] = True
        self.assertFalse(api['cleanup_is_proven']('PUBLICATION_CLEANUP ' + json.dumps(cleanup), 2))

    def test_cuda_and_copy_engine_evidence_are_not_interchangeable(self):
        rows = self.rows()
        for row in rows:
            row.update(sender_mapping='vulkan_dma_buf', transport='vulkan_copy_engine', same_queue=True,
                       same_destination_allocation=True, source_memory_flags=1, queue_flags=4)
        output = self.output(rows).replace('DIRECT_PUBLICATION_PASS', 'COPY_ENGINE_PUBLICATION_PASS')
        self.assertEqual(len(api['verify_evidence'](output, False, 0, 'vulkan')), 2)
        with self.assertRaises(RuntimeError):
            api['verify_evidence'](output, False, 0)
        with self.assertRaises(RuntimeError):
            api['verify_evidence'](self.output(self.rows()), False, 0, 'vulkan')
