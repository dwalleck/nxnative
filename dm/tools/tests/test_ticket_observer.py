"""Ticket sidecar coverage and failure triage through the diagnostic interface."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[2] / 'windows' / 'tools'
sys.path.insert(0, str(TOOLS))
from ticket_reduce import reduce  # noqa: E402

IDENTITY = '1' * 64
COPY = b'R\t1\t301989888\t4096\t151257088\t17\t41\t1\t124\t0\tcompleted_copy\t85\t25669140480\n'
CLEAN = b'R\t1\t301989888\t4096\t151257088\t17\t41\t1\t124\t0\twitness_probe_clean\t85\t12856852480\n'
SECOND = b'R\t1\t301989888\t4096\t151257088\t17\t41\t1\t124\t42\tfallback_second_unproven\t85\t0\n'


def seal(present, *rows, dropped=0, ambiguous=0):
    payload = b''.join(rows)
    checksum = 14695981039346656037
    for c in payload:
        checksum = ((checksum ^ c) * 1099511628211) % 18446744073709551616
    return payload + f'P\t{present}\t{len(rows)}\t{dropped}\t{ambiguous}\t{checksum:016x}\n'.encode('ascii')


class TicketObserver(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.sidecar = self.root / 'texture.tsv'
        self.provenance = self.root / 'provenance.json'
        self.provenance.write_text(json.dumps({'schema': 1, 'mode': 'diagnostic-only', 'sidecar_identity': IDENTITY}), encoding='ascii')

    def write(self, content, identity=IDENTITY):
        self.sidecar.write_bytes(f'TICKET_TEXTURE\t1\t{identity}\n'.encode('ascii') + content)

    def report(self, first=1, last=2, console=None):
        return reduce(self.sidecar, self.provenance, first, last, console)

    def test_85_clean_probes_and_second_bindings_can_still_copy_85_times(self):
        self.write(seal(1, COPY, CLEAN, SECOND) + seal(2))
        report = self.report()
        self.assertTrue(report['coverage_complete'])
        counts = report['sidecar']
        totals = counts['completed_totals']
        self.assertEqual(totals['completed_clean_reuse'], {'count': 0, 'bytes': 0})
        self.assertEqual(totals['completed_copy'], {'count': 85, 'bytes': 25_669_140_480})
        self.assertEqual(totals['witness_probe_clean']['count'], 85)
        self.assertEqual(totals['fallback_second_unproven']['count'], 85)
        self.assertEqual(counts['by_allocation_observed'][301989888]['completed_copy'], totals['completed_copy'])
        self.assertEqual(counts['by_present_allocation_observed'][1][301989888]['completed_clean_reuse']['count'], 0)
        self.assertEqual(counts['by_present_observed'][2]['completed_copy'], {'count': 0, 'bytes': 0})

    def test_missing_malformed_dropped_or_ambiguous_never_means_zero(self):
        variants = {
            'missing row': seal(1, COPY, CLEAN).replace(CLEAN, b'') + seal(2),
            'changed bytes': seal(1, COPY).replace(b'25669140480', b'25669140481') + seal(2),
            'malformed row': seal(1, COPY.replace(b'\t85\t', b'\t-85\t')) + seal(2),
            'overflow': seal(1, COPY, dropped=1) + seal(2),
            'ambiguous display': seal(1, COPY, ambiguous=1) + seal(2),
            'whole present missing': seal(2),
            'earlier present repeated': seal(1, COPY) + seal(2) + seal(1, COPY),
            'unsealed tail': seal(1, COPY) + b'R\t2\t301989888',
            'truncated seal': seal(1, COPY) + seal(2)[:-1],
        }
        for case, data in variants.items():
            with self.subTest(case):
                self.write(data)
                report = self.report()
                self.assertFalse(report['coverage_complete'])
                self.assertIsNone(report['sidecar']['completed_totals'])
                self.assertTrue(report['sidecar']['missing_presents'])

    def test_complete_window_can_be_recovered_after_a_known_dropped_present(self):
        self.write(seal(1, dropped=3) + seal(2))
        self.assertFalse(self.report()['coverage_complete'])
        self.assertTrue(self.report(first=2)['coverage_complete'])

    def test_mismatched_identity_rejects_even_sealed_zeros(self):
        self.write(seal(1) + seal(2), identity='2' * 64)
        report = self.report()
        self.assertFalse(report['coverage_complete'])
        self.assertEqual(report['sidecar']['missing_presents'], [1, 2])

    def test_filesystem_and_wm_close_shapes_preserve_first_real_red(self):
        self.write(seal(1, COPY) + seal(2))
        console = self.root / 'host.log'
        # The archived filesystem shape inserts a full line between the old
        # counter prefix and its fields. The real WM_CLOSE appends teardown in
        # the middle of readback=...ms, prints RED, then resumes phase fields.
        console.write_bytes(b'''[m4.ticket] p=1844 allocation=177152[fs] open content:/sample.bin -> 0x18150
 upload_attempt=86,14216376 snapshot_fit=86,14216376
[m4 phase] present=37 draws=1 draw=2.6ms prep=0.5ms record=0.0ms submit=0.0ms wait=0.8ms gpu=0.2ms readback=0.0[m4 display] teardown: reason=message pump message=WM_CLOSE VkResult=-1000000000 wake=0x1 wait_error=0
[RED] nvnQueuePresentTexture: Vulkan present returned -1000000000
ms diff=1.2ms writeback=0.0ms deswizzle=0.0ms readback_bytes=0 diff_bytes=14745600
[RED] later diagnostic must not replace the original failure
''')
        report = self.report(console=console)
        self.assertTrue(report['coverage_complete'])
        self.assertEqual(report['first_failure'], {
            'line': 4, 'message': '[RED] nvnQueuePresentTexture: Vulkan present returned -1000000000',
        })
        self.assertTrue(report['console']['display_teardown']['wm_close'])
        self.assertEqual(report['console']['issues'], {
            'legacy_counter_filesystem_interleave': 1, 'malformed_phase': 1,
        })
        legacy = reduce(None, None, 1, 2, console)
        self.assertFalse(legacy['coverage_complete'])
        self.assertEqual(legacy['first_failure'], report['first_failure'])

    @unittest.skipUnless(os.environ.get('DM_TICKET_SMOKE_EXE'), 'requires the compiled ARM64 writer smoke')
    def test_native_writer_reducer_roundtrip_and_exclusive_open(self):
        command = [os.environ['DM_TICKET_SMOKE_EXE']]
        provenance = Path(os.environ['DM_TICKET_SMOKE_PROVENANCE'])
        env = dict(os.environ, DM_M4_TICKET_SIDECAR=str(self.sidecar))
        subprocess.run(command, env=env, check=True, capture_output=True, timeout=15)
        report = reduce(self.sidecar, provenance, 1, 3)
        self.assertTrue(report['coverage_complete'])
        self.assertEqual(report['sidecar']['by_present_observed'][1]['completed_copy'], {'count': 85, 'bytes': 25_669_140_480})
        self.assertEqual(report['sidecar']['by_present_observed'][1]['completed_clean_reuse']['count'], 0)
        self.assertEqual(report['sidecar']['by_present_observed'][2]['completed_clean_reuse'], {'count': 1, 'bytes': 301_989_888})
        self.assertEqual(report['sidecar']['by_present_observed'][3]['completed_copy']['count'], 0)
        self.assertFalse(reduce(self.sidecar, provenance, 1, 4)['coverage_complete'])
        check = subprocess.run(command, env=env, capture_output=True, timeout=15)
        self.assertNotEqual(check.returncode, 0)
        self.assertTrue(reduce(self.sidecar, provenance, 1, 3)['coverage_complete'])
        disabled_env = os.environ.copy()
        disabled_env.pop('DM_M4_TICKET_SIDECAR', None)
        subprocess.run([*command, '--disabled'], env=disabled_env, check=True, capture_output=True, timeout=15)
        overflow = self.root / 'overflow.tsv'
        env['DM_M4_TICKET_SIDECAR'] = str(overflow)
        subprocess.run([*command, '--drop-one'], env=env, check=True, capture_output=True, timeout=15)
        report = reduce(overflow, provenance, 1, 2)
        self.assertFalse(report['coverage_complete'])
        self.assertEqual(report['sidecar']['missing_presents'], [1])
        self.assertEqual(report['sidecar']['covered_presents'], [2])
        self.assertIn('writer dropped 1 observations', report['sidecar']['examples'][0]['detail'])


if __name__ == '__main__':
    unittest.main()
