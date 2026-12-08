#!/usr/bin/env python3
"""Fit and challenge an advisory forest scene envelope from archived control runs.

Requires Pillow and the trusted archived forest harness and checkpoint verifier.
Never launches a player, modifies an archived run, or changes the original gate.
"""

import argparse
from dataclasses import dataclass, field
import hashlib
import importlib
import importlib.util
from itertools import combinations
import json
import math
from pathlib import Path
import sys


REPO = Path(__file__).resolve().parents[1]
FRAME_SIZE = (480, 270)
EVIDENCE_ERRORS = (OSError, ValueError, KeyError, TypeError)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_json(path):
    return json.loads(path.read_bytes())


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')


def fingerprint(path):
    with path.open('rb') as stream:
        return {'size_bytes': path.stat().st_size, 'sha256': hashlib.file_digest(stream, 'sha256').hexdigest()}


class ArchivedTools:
    def __init__(self, archive, verifier, recorded):
        harness = archive / 'harness'
        clean = archive.parent / 'd16-clean-01'
        files = [verifier, verifier.with_name('checkpoint_title.py'), clean / 'route_report.py',
                 *(harness / f'{name}.py' for name in ('forest_window', 'compare', 'report', 'slot_observer'))]
        self.sources = {str(path): fingerprint(path) for path in files}
        method_files = {Path(path): identity for path, identity in recorded.items()}
        require(all(method_files.get(Path(path)) == identity for path, identity in self.sources.items()),
                'archived verifier or harness differs from the recorded control method files')
        old_path, old_bytecode = sys.path[:], sys.dont_write_bytecode
        try:
            # forest_window supplies historical import paths. Bind the explicitly
            # selected checkpoint verifier first, and don't write archive caches.
            sys.dont_write_bytecode = True
            sys.path[:0] = [str(harness), str(clean), str(verifier.parent)]
            for path in files[:2]:
                spec = importlib.util.spec_from_file_location(path.stem, path)
                module = importlib.util.module_from_spec(spec)
                sys.modules[path.stem] = module
                spec.loader.exec_module(module)
            self.forest = importlib.import_module('forest_window')
            self.compare = importlib.import_module('compare')
            self.report = importlib.import_module('report')
        finally:
            sys.path[:] = old_path
            sys.dont_write_bytecode = old_bytecode
        self.gallery = self.forest.NeutralGallery()


@dataclass
class Frame:
    archive_row: dict
    image: object = None
    guards: list = field(default_factory=list)
    original_passed: bool | None = None

    @property
    def present(self):
        return self.archive_row['frame']


@dataclass
class Run:
    result: Path
    identity: dict
    data: dict
    frames: list = field(default_factory=list)

    @property
    def label(self):
        return self.data['label']

    def source(self):
        return {'label': self.label, 'result': str(self.result), 'result_identity': self.identity,
                'scope': self.data.get('scope'), 'host_identity': self.data.get('host_identity'),
                'pdb_identity': self.data.get('pdb_identity')}


def open_run(path, runs):
    path = path.resolve(strict=True)
    if path.is_dir():
        path = (path / 'result.json').resolve(strict=True)
    require(path.is_relative_to(runs) and path.name == 'result.json', f'not an archived run result: {path}')
    run = Run(path, fingerprint(path), read_json(path))
    require(Path(run.data['run_dir']).resolve() == path.parent, f'result/archive path mismatch: {path}')
    return run


def control_binary(archive, exe):
    exe = exe.resolve(strict=True)
    pins = archive / 'baselines.sha256'
    identity = fingerprint(exe)
    require(any(sha == identity['sha256'] and (archive / name).resolve() == exe
                for sha, name in (line.split(maxsplit=1) for line in pins.read_text().splitlines())
                if name.endswith('.exe')), 'control host is not the executable pinned by baselines.sha256')
    pdb = exe.with_suffix('.pdb')
    return {'pins': str(pins), 'pins_identity': fingerprint(pins),
            'host': {'path': str(exe), **identity}, 'pdb': {'path': str(pdb), **fingerprint(pdb)}}


def same_binary(archived, pinned):
    return (archived and Path(archived['path']).resolve() == Path(pinned['path']).resolve()
            and all(archived[key] == pinned[key] for key in ('sha256', 'size_bytes')))


def qualified_control(run, pins):
    row = run.data
    require(row['mode'] == 'timing' and all(row[k] is True for k in (
                'comparable', 'evidence_qualified', 'acquisition_complete', 'hud_qualified', 'scoped_player_exited'))
            and row['stop_reason'] == 'performance_window_captured' and row['worker_exit_code'] == 0
            and not any(row[k] for k in ('qualification_issues', 'first_red', 'trace_markers'))
            and row['session']['qualified'] and row['input_evidence']['qualified'],
            'not an originally qualified clean timing acquisition')
    directory = run.result.parent
    runtime = read_json(directory / 'manifest.json')['runtime']
    require(all(same_binary(row[f'{k}_identity'], pins[k]) and runtime[k] == row[f'{k}_identity']
                for k in ('host', 'pdb')), 'host/PDB identities do not match the pinned original control')
    scope = row['scope']
    status = read_json(directory / 'status.json')
    start, end = row['launch_unix_time'], row['end_unix_time']
    require(scope == read_json(directory / 'host-identity.json')
            and scope['pid'] == status['pid'] and scope['process_created'] == status['process_created']
            and type(scope['pid']) is int and scope['pid'] > 0
            and type(scope['process_created']) is int and scope['process_created'] > 0
            and scope['launch_unix_time'] == start == status['route_evidence']['launch_unix_time']
            and end == status['performance']['completed_unix_time'] and 0 < start < end < math.inf,
            'archived independent launch identity/clock does not corroborate the result')
    require(all(row['inputs'][key] == runtime[key]
                for key in ('original_save', 'shader_library', 'rewrite', 'romfs', 'profile')),
            'reported control route inputs differ from acquisition manifest')


def independent(a, b):
    return (a.result != b.result and a.label.casefold() != b.label.casefold()
            and a.data['scope']['process_created'] != b.data['scope']['process_created']
            and (a.data['end_unix_time'] < b.data['launch_unix_time']
                 or b.data['end_unix_time'] < a.data['launch_unix_time']))


def scanout(tools, path, black, seen):
    from PIL import Image

    guards = []
    with Image.open(path) as source:
        image = source.convert('RGB')
    if image.width * 9 != image.height * 16:
        guards.append('invalid_geometry')
    if black or all(high == 0 for _, high in image.getextrema()):
        guards.append('black_scanout')
    pixels = hashlib.sha256(image.tobytes()).digest()
    if pixels in seen:
        guards.append('stale_pixel_replay')
    seen.add(pixels)
    if not any(reason in guards for reason in ('invalid_geometry', 'black_scanout')):
        score = tools.gallery.anchor.inspect(path)
        if score['heart_match'] <= .75:
            guards.append('missing_hearts')
        if score['scene_mae'] >= 18:
            guards.append('coarse_scene_mismatch')
    return image.resize(FRAME_SIZE, Image.Resampling.BOX), guards


def load_frames(tools, run, *, replay_original=False):
    directory = run.result.parent
    saved = run.data.get('frames') or []
    if not saved:
        return
    status = read_json(directory / 'status.json')
    raw_frames = status['performance']['frames']
    require(len(saved) == len(raw_frames) <= tools.forest.FRAME_COUNT,
            'result/status window length mismatch or unsupported window length')
    visible = tools.report.present_log(directory)
    seen = set()
    previous = None
    for i, (row, raw) in enumerate(zip(saved, raw_frames, strict=True)):
        frame = Frame(row)
        run.frames.append(frame)
        strict = i < tools.forest.HUD_COUNT
        frame.original_passed = row.get('matched' if strict else 'neutral_qualified') is True
        path = (directory / row['image']).resolve()
        number, stamp = row['frame'], row['unix_time']
        try:
            require(path.is_relative_to(directory) and fingerprint(path) == row['identity'],
                    'capture bytes/path no longer match archived identity')
            frame.image, frame.guards = scanout(tools, path, row['black'], seen)
            if previous and (number != previous['frame'] + 1 or not stamp > previous['unix_time']):
                frame.guards.append('stale_or_nonconsecutive_present')
            require(all(row[key] == raw[key] for key in ('frame', 'unix_time', 'image', 'black')),
                    'result and checkpoint disagree on captured present')
            require(type(number) is int and number > 0 and math.isfinite(stamp) and type(row['black']) is bool,
                    'invalid frame ID, timestamp or black flag')
            require(visible[number] and len(visible[number]) == 1 and visible[number][0][1] == int(row['black'])
                    and abs(visible[number][0][0] - stamp) <= 1e-6, 'present.tsv does not corroborate capture')
            require(tools.report.capture_identity(path, number) == row['size'],
                    'capture dimensions differ from archived result')
            if replay_original:
                original = tools.gallery.score(path, black=row['black'], strict=strict,
                    post_index=None if strict else i - tools.forest.HUD_COUNT)
                require(all(row.get(key) == original[key] for key in ('matched', 'neutral_qualified')),
                        'recorded original visual verdict differs from archived verifier replay')
        except EVIDENCE_ERRORS as error:
            frame.guards.append(f'unverified_capture: {error}')
        previous = row


def complete_control(tools, run):
    load_frames(tools, run, replay_original=True)
    require(len(run.frames) == tools.forest.FRAME_COUNT, 'incomplete original control window')
    require(all(f.original_passed and not f.guards for f in run.frames), 'control has rejected or unverified captures')


def fit_rule(tools, training, holdout):
    # Compare only corresponding HUD-relative presents, never adjacent phases
    # or frames from the held-out acquisition. With two runs each bound is a
    # single observed repeat distance, not an estimate of a population quantile.
    limits = [0.0] * tools.forest.FRAME_COUNT
    for a, b in combinations(training, 2):
        pair = tools.compare.scene_pair([f.image for f in a.frames], [f.image for f in b.frames])
        limits = [max(x, y) for x, y in zip(limits, pair, strict=True)]
    return {'schema_version': 1, 'method': tools.forest.METHOD, 'metric': '480x270 BOX RGB MAE',
            'rule': 'nearest training control at exact HUD-relative offset; limit is maximum training pair MAE at that offset',
            'training': [run.source() for run in training], 'holdout': holdout.source(), 'limits': limits,
            'training_references': [[{'present': f.present, 'identity': f.archive_row['identity']}
                                     for f in run.frames] for run in training],
            'guard_policy': 'reject black, non-16:9, missing hearts, coarse scene mismatch, replayed pixels or unverified capture'}


def nearest(tools, training, offset, image):
    choices = [({'label': run.label, 'result': str(run.result), 'present': run.frames[offset].present},
                run.frames[offset].image) for run in training]
    if not choices:
        choices = [({'original_gallery': str(path)}, reference)
                   for path, _, reference in tools.gallery.references[:1 if offset < tools.forest.HUD_COUNT else None]]
        post = offset - tools.forest.HUD_COUNT
        if post >= 0 and tools.gallery.timed_reference is not None:
            w, h = FRAME_SIZE
            x, y = post % 5 * w, post // 5 * h
            choices.append(({'original_gallery_atlas': str(tools.forest.ATLAS), 'post_hud_index': post},
                            tools.gallery.timed_reference.crop((x, y, x + w, y + h))))
    # The historical gallery is only a diagnostic fallback. Its already
    # normalized images use the original verifier's BICUBIC resampling.
    distance, source, reference = min(
        ((tools.compare.scene_pair([image], [reference])[0], source, reference) for source, reference in choices),
        key=lambda item: item[0])
    return {**source, 'mae': distance}, reference


def reject_artifacts(out, run, offset, reference):
    from PIL import ImageChops

    frame = run.frames[offset]
    out.mkdir(parents=True)
    files = {}
    for name, i in (('previous', offset - 1), ('rejected', offset), ('next', offset + 1)):
        neighbor = run.frames[i] if 0 <= i < len(run.frames) else None
        image_file = None
        if neighbor and neighbor.image is not None:
            image_file = out / f'{name}.png'
            neighbor.image.save(image_file)
        files[name] = {'present': neighbor.present, 'image': str(image_file) if image_file else None} if neighbor else None
    files['nearest_reference'] = files['absolute_diff'] = None
    if reference is not None:
        ref_path = out / 'nearest-reference.png'
        reference.save(ref_path)
        files['nearest_reference'] = str(ref_path)
        if frame.image is not None:
            diff_path = out / 'absolute-diff.png'
            ImageChops.difference(frame.image, reference).save(diff_path)
            files['absolute_diff'] = str(diff_path)
    return files


def review(tools, run, training, limits, out):
    decisions = []
    for offset, frame in enumerate(run.frames):
        ref = image = None
        limit = limits[offset] if limits is not None else None
        if frame.image is not None and (limit is not None or not frame.original_passed or frame.guards):
            ref, image = nearest(tools, training, offset, frame.image)
        advisory = (not frame.guards and ref is not None and ref['mae'] <= limit) if limit is not None else None
        decision = {'hud_relative_offset': offset, 'present': frame.present,
                    'original_visual_passed': frame.original_passed, 'advisory_would_pass': advisory,
                    'guard_rejections': frame.guards, 'nearest_reference': ref, 'advisory_limit': limit}
        if not frame.original_passed or frame.guards or advisory is False:
            decision['archived_original_scores'] = {key: frame.archive_row[key]
                for key in ('scene_mae', 'heart_match', 'idle_full_scene_limit', 'idle_reference_scores',
                            'accepted_reference') if key in frame.archive_row}
            decision['artifacts'] = reject_artifacts(out / f'{offset:02d}-{frame.present}', run, offset, image)
        decisions.append(decision)
    return decisions


def negative_checks(tools, out):
    from PIL import Image, ImageDraw

    out.mkdir()
    anchor = tools.gallery.normal(tools.forest.ANCHOR)
    clean = out / 'known-good.png'
    anchor.save(clean)
    missing_hearts = anchor.copy()
    ImageDraw.Draw(missing_hearts).rectangle((5, 3, 63, 30), fill=(0, 0, 0))
    # A correctly sized scanout can keep its HUD even when the forest fails to draw.
    no_forest = anchor.copy()
    ImageDraw.Draw(no_forest).rectangle((0, 42, anchor.width - 1, anchor.height - 1), fill=(0, 0, 0))
    probes = [('black', Image.new('RGB', FRAME_SIZE), 'black_scanout'),
              ('missing-hearts', missing_hearts, 'missing_hearts'),
              ('missing-forest', no_forest, 'coarse_scene_mismatch'),
              ('wrong-geometry', anchor.crop((0, 0, 479, 270)), 'invalid_geometry'),
              ('stale', anchor, 'stale_pixel_replay')]
    seen = set()
    _, baseline = scanout(tools, clean, False, seen)
    result = [{'name': 'known-good', 'passed': not baseline, 'guard_rejections': baseline, 'image': str(clean)}]
    for name, image, expected in probes:
        path = out / f'{name}.png'
        image.save(path)
        # Each negative is independent. Stale deliberately uses the exact prior
        # scanout under another filename with no metadata black flag.
        _, reasons = scanout(tools, path, False, seen.copy() if name == 'stale' else set())
        result.append({'name': name, 'passed': expected in reasons, 'expected_rejection': expected,
                       'guard_rejections': reasons, 'image': str(path)})
    return result


def run_analysis(args):
    archive = args.archive.resolve(strict=True)
    runs = archive / 'runs'
    out = args.out.resolve()
    require(not out.is_relative_to(archive.parent), 'output must be outside the archived campaign directory')
    require(not out.is_relative_to(REPO), 'output must be outside the checkout')
    pins = control_binary(archive, args.control_host)
    controls, excluded = [], []
    for path in args.control:
        try:
            run = open_run(path, runs)
            qualified_control(run, pins)
            controls.append(run)
        except EVIDENCE_ERRORS as error:
            excluded.append({'result': str(path), 'reason': str(error)})
    controls.sort(key=lambda run: run.data['launch_unix_time'])
    # Source pins are recorded before the run. Do not import scripts from a
    # candidate run, including when there are too few eligible control runs.
    source = (controls[0] if controls else open_run(args.control[0], runs)).data['inputs']
    tools = ArchivedTools(archive, args.verifier.resolve(strict=True), source['method_files'])
    require(tools.forest.reference_identities() == source['idle_references'], 'archived gate reference identities have changed')
    eligible = []
    for run in controls:
        if run.data['method'] != tools.forest.METHOD or run.data['inputs'] != source:
            reason = 'run did not use the same method and route inputs'
        elif not all(independent(run, member) for member in eligible):
            reason = 'run duplicates, overlaps, or shares process creation identity with another control'
        else:
            eligible.append(run)
            continue
        excluded.append({'result': str(run.result), 'reason': reason})
    controls = eligible
    out.mkdir(parents=True)
    training, holdout, rule, holdout_report = [], None, None, None
    status = 'insufficient_controls'
    if len(controls) >= 3:
        training, holdout = controls[:-1], controls[-1]
        try:
            for run in training:
                complete_control(tools, run)
        except EVIDENCE_ERRORS as error:
            excluded.append({'result': str(run.result), 'reason': str(error)})
            training, holdout = [], None
            status = 'training_evidence_rejected'
        else:
            rule = fit_rule(tools, training, holdout)
            rule['source_identities'] = tools.sources
            rule['control_identity'] = pins
            rule['gate_reference_identities'] = source['idle_references']
            write_json(out / 'frozen-rule.json', rule)
            try:
                load_frames(tools, holdout, replay_original=True)
                decisions = review(tools, holdout, training, rule['limits'], out / 'rejects' / 'holdout')
                verified = len(holdout.frames) == tools.forest.FRAME_COUNT and all(
                    f.original_passed and not any(reason.startswith('unverified_capture:') for reason in f.guards)
                    for f in holdout.frames)
                false_rejections = [f['present'] for f in decisions if f['advisory_would_pass'] is False] if verified else None
                holdout_report = {**holdout.source(), 'frames': decisions, 'evidence_verified': verified,
                                  'false_rejected_presents': false_rejections, 'frame_count': len(decisions)}
                if not verified:
                    status = 'holdout_evidence_rejected'
                else:
                    status = 'holdout_rejected' if false_rejections else 'advisory_validated'
            except EVIDENCE_ERRORS as error:
                holdout_report = {**holdout.source(), 'error': str(error)}
                status = 'holdout_evidence_rejected'
    negatives = negative_checks(tools, out / 'negative-controls')
    if status == 'advisory_validated' and not all(item['passed'] for item in negatives):
        status = 'negative_controls_failed'
    candidates = []
    for i, path in enumerate(args.candidate):
        try:
            run = open_run(path, runs)
            require(all(independent(run, control) for control in controls) if run.data.get('frames') else
                    all(run.result != control.result for control in controls),
                    'reviewed run is not independent of the calibration controls')
            applicable = run.data.get('method') == tools.forest.METHOD and run.data.get('inputs') == source
            load_frames(tools, run, replay_original=applicable)
            limits = rule['limits'] if rule and applicable else None
            decisions = review(tools, run, training if applicable else [], limits, out / 'rejects' / f'review-{i:02d}')
            original_control = bool(same_binary(run.data.get('host_identity'), pins['host'])
                                    and same_binary(run.data.get('pdb_identity'), pins['pdb']))
            candidates.append({**run.source(), 'role': 'original_host_challenge' if original_control else 'candidate',
                'advisory_applicable': limits is not None,
                'advisory_validated': limits is not None and status == 'advisory_validated',
                'original_evidence_qualified': run.data.get('evidence_qualified'),
                'original_comparable': run.data.get('comparable'), 'original_stop_reason': run.data.get('stop_reason'),
                'original_qualification_issues': run.data.get('qualification_issues'), 'frames': decisions,
                'original_rejected_presents': [f['present'] for f in decisions if not f['original_visual_passed']],
                'originally_rejected_presents_advisory_would_pass': [f['present'] for f in decisions
                    if not f['original_visual_passed'] and f['advisory_would_pass'] is True],
                'originally_passing_presents_advisory_would_reject': [f['present'] for f in decisions
                    if f['original_visual_passed'] and f['advisory_would_pass'] is False]})
        except EVIDENCE_ERRORS as error:
            candidates.append({'result': str(path), 'error': str(error)})
    report = {'schema_version': 1, 'calibration_status': status, 'required_independent_controls': 3,
              'scope': 'Offline advisory diagnostics only; original verdicts are unchanged. Rejected original-host '
                       'challenges are not visually verified positives or valid timing legs.',
              'control_identity': pins, 'source_identities': tools.sources,
              'available_controls': [run.source() for run in controls], 'excluded_controls': excluded,
              'split': 'chronological; entire newest control is held out', 'holdout': holdout_report,
              'frozen_rule': str(out / 'frozen-rule.json') if rule else None,
              'negative_controls_passed': all(item['passed'] for item in negatives),
              'negative_controls': negatives, 'reviews': candidates}
    write_json(out / 'report.json', report)
    print(f'{status}: {out / "report.json"}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', required=True, type=Path, help='pinned campaign root containing runs/ and harness/')
    parser.add_argument('--verifier', required=True, type=Path, help='archived checkpoint_performance.py')
    parser.add_argument('--control-host', required=True, type=Path, help='original pinned host executable (with sibling PDB)')
    parser.add_argument('--control', required=True, action='append', type=Path,
                        help='originally qualified timing result.json or run leaf; repeat')
    parser.add_argument('--candidate', action='append', type=Path, default=[],
                        help='result.json or run leaf to review only after freeze, including original-host challenges; repeat')
    parser.add_argument('--out', required=True, type=Path, help='new output directory outside archive and checkout')
    args = parser.parse_args()
    try:
        run_analysis(args)
    except EVIDENCE_ERRORS + (ImportError,) as error:
        parser.exit(1, f'{parser.prog}: {error}\n')


if __name__ == '__main__':
    main()
