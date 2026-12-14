from pathlib import Path
import runpy
import unittest

api = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/inspect-iommu'))


class IdentityDomainTests(unittest.TestCase):
    def setUp(self):
        self.rows = {str(i): {'group': str(i), 'default_domain': 'identity'} for i in range(7)}
        self.cmdline = ['intel_iommu=on', 'iommu=pt']

    def test_identity_evidence_and_requested_parameters_agree(self):
        self.assertIsNone(api['passthrough_problem'](self.cmdline, self.rows, 4))

    def test_command_line_alone_does_not_prove_identity_mapping(self):
        for domain in (None, 'DMA', 'DMA-FQ', 'unmanaged'):
            self.rows['0']['default_domain'] = domain
            self.assertIsNotNone(api['passthrough_problem'](self.cmdline, self.rows, 4))

    def test_missing_controller_or_group_cannot_pass(self):
        self.assertIsNotNone(api['passthrough_problem'](self.cmdline, self.rows, 3))
        self.rows['0']['group'] = None
        self.assertIsNotNone(api['passthrough_problem'](self.cmdline, self.rows, 4))

    def test_identity_without_enabling_intel_iommu_is_not_the_comparison(self):
        self.assertIsNotNone(api['passthrough_problem'](['iommu=pt'], self.rows, 4))
