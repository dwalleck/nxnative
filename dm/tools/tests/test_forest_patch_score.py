"""The forest route's one-frame patch score, on synthetic frames."""

import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

TOOL = Path(__file__).resolve().parents[2] / 'windows/tools/forest_neutral/patch_score.py'
spec = importlib.util.spec_from_file_location('patch_score', TOOL)
patch_score = importlib.util.module_from_spec(spec)
spec.loader.exec_module(patch_score)

WIDTH, HEIGHT = 64, 48


def frame(patch=None, shade=90):
    """A flat picture; patch = (x0, y0, x1, y1) is brighter."""
    rows = []
    for y in range(HEIGHT):
        row = bytearray()
        for x in range(WIDTH):
            bright = patch and patch[0] <= x < patch[2] and patch[1] <= y < patch[3]
            row += bytes((200, 170, 120)) if bright else bytes((shade, shade + 40, shade - 30))
        rows.append(bytes(row))
    return b'P6\n# capture\n%d %d\n255\n' % (WIDTH, HEIGHT) + b''.join(rows)


def write_run(root, label, pictures, rejected=()):
    run = Path(root) / label / f'01-{label}'
    (run / 'performance-frames').mkdir(parents=True)
    frames = []
    for i, picture in enumerate(pictures):
        name = f'performance-frames/present-{1900 + i:08d}.ppm'
        (run / name).write_bytes(picture)
        frames.append({'frame': 1900 + i, 'image': name, 'neutral_qualified': 1900 + i not in rejected})
    (run / 'result.json').write_text(json.dumps(
        {'label': label, 'frames': frames, 'interval_stats_s': {'median': 5.0}}), encoding='utf-8')
    return run / 'result.json'


class PatchScore(unittest.TestCase):
    def test_reads_a_header_with_a_comment(self):
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / 'a.ppm'
            path.write_bytes(frame())
            width, height, pixels = patch_score.read_ppm(path)
            self.assertEqual((width, height, len(pixels)), (WIDTH, HEIGHT, WIDTH * HEIGHT * 3))
            path.write_bytes(frame()[:-1])
            with self.assertRaises(ValueError):
                patch_score.read_ppm(path)

    def test_one_frame_patch_in_the_bottom_third_scores_its_area(self):
        clean = patch_score.band(self.image(frame()))
        low = (8, 36, 40, 48)  # 32 x 12 pixels, inside the bottom third
        patched = patch_score.band(self.image(frame(low)))
        self.assertEqual(patch_score.score(clean, patched, clean), 32 * 12)
        # A change that stays is a scene change, not a one-frame patch.
        self.assertEqual(patch_score.score(clean, patched, patched), 0)
        self.assertEqual(patch_score.score(clean, clean, clean), 0)
        # The upper two thirds are not scored (the sky and trees move).
        high = patch_score.band(self.image(frame((8, 0, 40, 30))))
        self.assertEqual(patch_score.score(clean, high, clean), 0)
        # A difference under the step is noise.
        self.assertEqual(patch_score.score(clean, patch_score.band(self.image(frame(shade=100))), clean), 0)

    def image(self, data):
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / 'f.ppm'
            path.write_bytes(data)
            return patch_score.read_ppm(path)

    def test_run_row_names_the_patch_frame_the_gate_passed(self):
        with tempfile.TemporaryDirectory() as work:
            pictures = [frame()] * 12
            pictures[9] = frame((0, 32, 64, 48))
            path = write_run(work, 'Synthetic', pictures)
            row = patch_score.score_run(path)
            self.assertEqual(row['gate_rejected'], [])
            self.assertEqual(row['worst_frame'], 1909)
            self.assertEqual(row['worst'], 64 * 16)
            old = patch_score.THRESHOLD
            patch_score.THRESHOLD = 1000
            try:
                self.assertEqual(patch_score.score_run(path)['patches'], {1909: 64 * 16})
                self.assertEqual(patch_score.main([work]), 1)
                self.assertEqual(patch_score.main([work, 'Other']), 0)
            finally:
                patch_score.THRESHOLD = old
            self.assertEqual(patch_score.main([work]), 0)
            self.assertIsNone(patch_score.score_run(write_run(work, 'Short', [frame()] * 7)))


if __name__ == '__main__':
    unittest.main()
