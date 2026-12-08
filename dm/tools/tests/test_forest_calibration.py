"""Check the real archived campaign's advisory report and its generated PNGs.

Set FOREST_CALIBRATION_REPORT and FOREST_CALIBRATION_INSUFFICIENT_REPORT to
reports produced by scripts/forest_calibration.py from the pinned campaign.
"""

import json
import os
from pathlib import Path
import unittest


def read(path):
    return json.loads(Path(path).read_bytes())


@unittest.skipUnless(os.environ.get('FOREST_CALIBRATION_REPORT'), 'requires the archived calibration report')
class ForestCalibration(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.report = read(os.environ['FOREST_CALIBRATION_REPORT'])
        cls.rule = read(cls.report['frozen_rule'])

    def test_whole_held_out_run_does_not_set_limits(self):
        from PIL import Image, ImageChops, ImageStat

        training = self.rule['training']
        self.assertEqual([run['label'] for run in training], ['FourHrSlab1B', 'FourHrSlab4BR'])
        holdout = self.report['holdout']
        self.assertEqual(holdout['label'], 'FourHrBand1B')
        self.assertEqual(self.rule['holdout']['result'], holdout['result'])
        self.assertTrue(holdout['evidence_verified'])
        self.assertEqual(holdout['frame_count'], 37)
        self.assertEqual(len(self.rule['limits']), 37)
        for offset in (0, 7, 36):
            with self.subTest(offset=offset):
                views = []
                for run in (*training, holdout):
                    result = Path(run['result'])
                    frame = read(result)['frames'][offset]
                    with Image.open(result.parent / frame['image']) as scanout:
                        views.append(scanout.convert('RGB').resize((480, 270), Image.Resampling.BOX))
                def distance(a, b):
                    return sum(ImageStat.Stat(ImageChops.difference(a, b)).mean) / 3

                self.assertAlmostEqual(self.rule['limits'][offset], distance(views[0], views[1]))
                observed = holdout['frames'][offset]
                self.assertAlmostEqual(observed['nearest_reference']['mae'],
                                       min(distance(view, views[2]) for view in views[:2]))
                self.assertTrue(observed['original_visual_passed'])
        false_rejects = holdout['false_rejected_presents']
        expected_status = 'holdout_rejected' if false_rejects else 'advisory_validated'
        self.assertEqual(self.report['calibration_status'], expected_status)

    def test_original_rejection_and_neighbor_images_are_preserved(self):
        from PIL import Image, ImageChops

        reviews = {row['label']: row for row in self.report['reviews']}
        run = reviews['FourHrSlab4B']
        self.assertEqual(run['role'], 'original_host_challenge')
        self.assertFalse(run['original_comparable'])
        self.assertEqual(run['original_rejected_presents'], [1927])
        rejected = next(frame for frame in run['frames'] if frame['present'] == 1927)
        artifacts = rejected['artifacts']
        self.assertEqual(artifacts['previous']['present'], 1926)
        self.assertEqual(artifacts['next']['present'], 1928)
        self.assertIn(rejected['nearest_reference']['label'], {'FourHrSlab1B', 'FourHrSlab4BR'})
        for neighbor in ('previous', 'next'):
            with Image.open(artifacts[neighbor]['image']) as image:
                self.assertEqual(image.size, (480, 270))
        with (Image.open(artifacts['rejected']['image']) as image,
              Image.open(artifacts['nearest_reference']) as reference,
              Image.open(artifacts['absolute_diff']) as diff):
            self.assertEqual(diff.tobytes(), ImageChops.difference(image, reference).tobytes())

    def test_controls_reject_black_missing_hud_wrong_geometry_and_pixel_replay(self):
        negatives = {probe['name']: probe for probe in self.report['negative_controls']}
        self.assertTrue(self.report['negative_controls_passed'])
        self.assertEqual(negatives['known-good']['guard_rejections'], [])
        for name, rejection in {'black': 'black_scanout', 'missing-hearts': 'missing_hearts',
                                'missing-forest': 'coarse_scene_mismatch',
                                'wrong-geometry': 'invalid_geometry', 'stale': 'stale_pixel_replay'}.items():
            with self.subTest(name=name):
                self.assertTrue(negatives[name]['passed'])
                self.assertIn(rejection, negatives[name]['guard_rejections'])
                self.assertTrue(Path(negatives[name]['image']).is_file())


@unittest.skipUnless(os.environ.get('FOREST_CALIBRATION_INSUFFICIENT_REPORT'), 'requires the small-control report')
class InsufficientForestCalibration(unittest.TestCase):
    def test_duplicate_submissions_cannot_establish_independence(self):
        report = read(os.environ['FOREST_CALIBRATION_INSUFFICIENT_REPORT'])
        self.assertEqual(report['calibration_status'], 'insufficient_controls')
        self.assertEqual(len(report['available_controls']), 1)
        excluded, = report['excluded_controls']
        self.assertIn('duplicates', excluded['reason'])
        self.assertIsNone(report['frozen_rule'])
        run, = report['reviews']
        self.assertFalse(run['advisory_applicable'])
        self.assertEqual(run['original_rejected_presents'], [1927])
        rejected = next(frame for frame in run['frames'] if frame['present'] == 1927)
        self.assertIsNone(rejected['advisory_would_pass'])
        self.assertTrue(Path(rejected['artifacts']['nearest_reference']).is_file())
        self.assertTrue(Path(rejected['artifacts']['absolute_diff']).is_file())


if __name__ == '__main__':
    unittest.main()
