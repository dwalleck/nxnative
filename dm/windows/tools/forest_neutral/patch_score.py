"""Score a forest route run for one-frame bright patches (the slot-03 mist issue).

The route's picture gate compares each neutral frame with a reference and has
passed runs with patches in a third of their frames. This scores each frame
against its two neighbours instead: the count of pixels in the bottom third of
the picture that differ from BOTH the frame before and the frame after by more
than a step in green or blue. The neutral forest view is still, so a clean
frame scores a few thousand; a frame with a patch scored 20,000 to 114,000 in
the runs this was calibrated on (Windows N1X, 2026-11-29 and -30; game note,
"Mist bright patches").

    python patch_score.py <runs folder> [label ...]

Prints one line per run: label, median neutral interval, the frames the
route's gate rejected, the highest score and every frame at or over the
threshold. Exit status 1 if any scored run has a frame at or over it. The
first and last captured frames have one neighbour and are not scored.
"""
import argparse
import json
from pathlib import Path
import re
import sys

STEP = 24          # 8-bit channel difference that counts
THRESHOLD = 20000  # pixels; clean runs peaked at about 12,000
SKIP = 6           # captured frames before the neutral window settles (HUD gate)


def read_ppm(path):
    """→ (width, height, RGB bytes) of a binary PPM whose header may hold comments."""
    data = Path(path).read_bytes()
    header = re.match(rb'P6\s+(?:#[^\n]*\n\s*)*(\d+)\s+(?:#[^\n]*\n\s*)*(\d+)\s+(?:#[^\n]*\n\s*)*(\d+)\s', data)
    if not header or int(header[3]) != 255:
        raise ValueError(f'{path}: not an 8-bit binary PPM')
    width, height = int(header[1]), int(header[2])
    pixels = data[header.end():header.end() + width * height * 3]
    if len(pixels) != width * height * 3:
        raise ValueError(f'{path}: truncated')
    return width, height, pixels


def band(image):
    """The green and blue samples of every second pixel of every second row of the bottom third."""
    width, height, pixels = image
    rows = []
    for y in range(height * 2 // 3, height, 2):
        start = y * width * 3
        rows.append((pixels[start + 1:start + width * 3:6], pixels[start + 2:start + width * 3:6]))
    return rows


def score(before, frame, after):
    """Pixels of frame's band that differ from both neighbours, scaled to full resolution."""
    count = 0
    for (bg, bb), (g, b), (ag, ab) in zip(before, frame, after):
        for i in range(len(g)):
            if ((abs(g[i] - bg[i]) > STEP or abs(b[i] - bb[i]) > STEP) and
                    (abs(g[i] - ag[i]) > STEP or abs(b[i] - ab[i]) > STEP)):
                count += 1
    return count * 4


def score_run(result_path):
    """→ a row for one run's result.json, or None when it has too few captured frames."""
    result_path = Path(result_path)
    result = json.loads(result_path.read_text(encoding='utf-8'))
    frames = (result.get('frames') or [])[SKIP:]
    if len(frames) < 3:
        return None
    images = [result_path.parent / (frame.get('image') or '') for frame in frames]
    if not all(image.is_file() for image in images):
        return None
    bands = [band(read_ppm(image)) for image in images]
    scores = {frames[i]['frame']: score(bands[i - 1], bands[i], bands[i + 1]) for i in range(1, len(bands) - 1)}
    worst = max(scores, key=scores.get)
    return {
        'label': result.get('label'),
        'median_s': (result.get('interval_stats_s') or {}).get('median'),
        'gate_rejected': [frame['frame'] for frame in frames[1:] if frame.get('neutral_qualified') is False],
        'worst_frame': worst, 'worst': scores[worst],
        'patches': {frame: value for frame, value in scores.items() if value >= THRESHOLD},
        'scores': scores,
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('runs', type=Path, help="the campaign's runs folder")
    parser.add_argument('labels', nargs='*', help='only these run labels')
    args = parser.parse_args(argv)
    found = False
    for path in sorted(args.runs.glob('*/*/result.json'), key=lambda p: p.stat().st_mtime):
        try:
            row = score_run(path)
        except (OSError, ValueError, KeyError) as error:
            print(f'{path}: {error}', file=sys.stderr)
            continue
        if not row or (args.labels and row['label'] not in args.labels):
            continue
        median = f"{row['median_s']:.2f} s" if row['median_s'] else 'no median'
        print(f"{row['label']}: {median}; gate rejected {row['gate_rejected']}; "
              f"worst {row['worst']} at {row['worst_frame']}; patches {row['patches']}")
        found |= bool(row['patches'])
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main())
