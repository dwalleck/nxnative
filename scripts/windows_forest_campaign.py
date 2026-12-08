"""Resume the pinned Windows slot-03 ABBA route without repeating accepted legs."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import math
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import threading
import time

ORDER = 'BNNB'  # original D16, candidate, candidate, original D16
LEG_MAX = 31 * 60
LEG_MIN = 24 * 60
COMPARE_RESERVE = 90


def require(ok, message):
    if not ok:
        raise ValueError(message)


def read(path):
    return json.loads(path.read_bytes())


def save(path, value):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False, mode='w', encoding='utf-8') as f:
        try:
            json.dump(value, f, indent=2, allow_nan=False)
            f.flush()
            os.fsync(f.fileno())
        except BaseException:
            f.close()
            Path(f.name).unlink(missing_ok=True)
            raise
    os.replace(f.name, path)


def digest(path):
    with Path(path).open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def name(text):
    require(re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]{0,63}', text), f'invalid label: {text}')
    return text


def result(root, label):
    return root / 'runs' / name(label) / ('01-' + label) / 'result.json'


def check_files(files):
    for path, expected in files.items():
        require(digest(path) == expected, f'pinned file changed: {path}')


def pins(root, variant, ref):
    clean = root.parent / 'd16-clean-01'
    original = root.parent / 'd16-resident-01/new/m2_host.exe'
    candidate = root / 'builds' / name(variant)
    control_id = read(clean / 'build-identity.json')
    build = read(candidate / 'identity.json')
    exe = candidate / 'new/m2_host.exe'
    require(build['control'] == control_id['control_sha256'] == ref['host_identity']['sha256']
            and build['baseline'] == control_id['clean_sha256'] and build['exe'] != build['control'],
            'reference and candidate must identify the original D16 control')
    # The rebuilt D16 source manifest is qualification provenance, not a claim that its linked exe matches the original.
    files = {str(original): build['control'], str(original.with_suffix('.pdb')): ref['pdb_identity']['sha256'],
             str(clean / 'source.sha256'): control_id['provenance'], str(exe): build['exe'],
             str(exe.with_suffix('.pdb')): build['pdb'], str(candidate / 'source.sha256'): build['source_pin']}
    require(ref['inputs']['codec']['sha256'] == build['codec'], 'codec differs from control')
    for host in (original, exe):
        files[str(host.with_name('libdav1d-7.dll'))] = build['codec']
    for field in ('fixed_files', 'method_files', 'idle_references'):
        files.update({p: v['sha256'] for p, v in ref['inputs'][field].items()})
    for field in ('original_save', 'profile'):
        item = ref['inputs'][field]
        files[item['path']] = item['sha256']
    for p in [clean / 'route.py', root / 'route_lease.py', root / 'session_gate.py', root / 'ledger.py',
              candidate / 'identity.json', clean / 'build-identity.json', *map(Path, ref['references'].values())]:
        files.setdefault(str(p), digest(p))
    return {'hosts': {'B': str(original), 'N': str(exe)}, 'files': files, 'inputs': ref['inputs']}


def qualify(row, manifest, index, previous_end):
    host = Path(manifest['hosts'][ORDER[index]])
    require(row['mode'] == 'timing' and row['comparable'] and row['evidence_qualified'] and row['hud_qualified']
            and row['scoped_player_exited'] and row['stop_reason'] == 'performance_window_captured'
            and row['acquisition_complete'] and not row['qualification_issues'] and not row['first_red']
            and row['worker_exit_code'] == 0 and row['session']['qualified'] and row['input_evidence']['qualified']
            and not row['trace_markers'] and row['require_d16_hits'], 'not a qualified D16 timing result')
    require(row['inputs'] == manifest['inputs'] and row['host_identity']['sha256'] == manifest['files'][str(host)]
            and row['pdb_identity']['sha256'] == manifest['files'][str(host.with_suffix('.pdb'))],
            'build/PDB or route inputs differ from pins')
    frames = row['frames']
    require(len(frames) == 37 and len(row['raw_intervals_s']) == 30
            and all(f['frame'] == frames[0]['frame'] + i and f['neutral_qualified'] and (i >= 7 or f['matched'])
                    for i, f in enumerate(frames)), 'incomplete seven HUD frames or thirty neutral intervals')
    require(previous_end < row['launch_unix_time'] < row['end_unix_time'], 'out-of-order or overlapping legs')


def accept(m, s, label):
    p = result(Path(m['root']), label)
    row = read(p)
    require(row['label'] == label and Path(row['run_dir']).resolve() == p.parent, 'result belongs to another run')
    qualify(row, m, len(s['accepted']), s['accepted'][-1]['end'] if s['accepted'] else 0)
    s['accepted'].append({'id': label, 'result_sha256': digest(p), 'end': row['end_unix_time']})


def init(d, a):
    root = a.root.resolve()
    require(not d.is_relative_to(Path(__file__).resolve().parents[1]), 'campaign evidence belongs outside the checkout')
    require(len(d.name) <= 40, 'campaign label must leave room for the leg and attempt suffix')
    require(len(a.accept) <= 4, 'at most four accepted legs')
    ref = read(result(root, a.reference))
    m = {'version': 1, 'root': str(root), 'prefix': name(d.name), 'variant': a.variant,
         **pins(root, a.variant, ref)}
    qualify(ref, m, 0, 0)
    check_files(m['files'])
    s = {'accepted': [], 'attempts': [], 'active': None, 'blocked': None, 'cutoff': None, 'compared': False}
    for label in a.accept:
        accept(m, s, label)
    if a.rejected:
        require(len(s['accepted']) < 4, 'no missing leg for the reported rejection')
        p = result(root, a.rejected)
        row = read(p)
        side = ORDER[len(s['accepted'])]
        require(row['label'] == a.rejected and row['mode'] == 'timing' and not row['comparable']
                and Path(row['host']).resolve() == Path(m['hosts'][side])
                and row['scoped_player_exited'], 'not a stopped rejection of the next build')
        s['blocked'] = rejection(row, a.rejected, p, 'imported rejected run')
        s['attempts'].append({'id': a.rejected, 'side': side, 'rejection': s['blocked']})
    d.mkdir(exist_ok=False)
    save(d / 'manifest.json', m)
    s['manifest_sha256'] = digest(d / 'manifest.json')
    save(d / 'state.json', s)
    status(d, s)


@contextmanager
def driver_lock(d):
    # Never wait for another scheduler. The independent native route lease protects other campaigns and GPU fixtures.
    with (d / 'driver.lock').open('a+b') as f:
        if os.name == 'nt':
            import msvcrt
            f.seek(0)
            msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


def pause_token(d):
    try:
        return (d / 'pause').stat().st_mtime_ns
    except FileNotFoundError:
        return None


def paused(d, s):
    return pause_token(d) != s.get('acknowledged_pause')


def status(d, s):
    n = len(s['accepted'])
    live = {}
    if s['active']:
        root = Path(manifest(d, s)['root'])
        try:
            row = read(result(root, s['active']['id']).with_name('status.json'))
            live = {'phase': row.get('phase'), 'frame': (row.get('last_frame') or {}).get('frame'),
                    'waiting_for': (row.get('performance') or {}).get('waiting_for')}
        except (FileNotFoundError, json.JSONDecodeError):
            live = {'phase': 'waiting for first checkpoint status'}
    print(json.dumps({'accepted': [r['id'] for r in s['accepted']], 'next': f'{n+1}{ORDER[n]}' if n < 4 else None,
                      'paused': paused(d, s), 'active': s['active'], 'blocked': s['blocked'],
                      'live': live, 'cutoff': s['cutoff'], 'compared': s['compared']}, indent=2))


def manifest(d, s):
    require(digest(d / 'manifest.json') == s['manifest_sha256'], 'campaign manifest changed')
    return read(d / 'manifest.json')


def preflight(root):
    sys.path.insert(0, str(root))
    from session_gate import ready
    state = ready()
    require(state == 'default', f'not launching: session/power {state}')
    processes = subprocess.check_output(['tasklist', '/FI', 'IMAGENAME eq m2_host.exe', '/FO', 'CSV', '/NH'], timeout=10)
    require(b'"m2_host.exe"' not in processes.lower(), 'another player exists')


def run_leg(d, a):
    """The lease follows the supervisor even if the outer scheduler disappears."""
    import _thread
    s = read(d / 'state.json')
    m = manifest(d, s)
    root = Path(m['root'])
    sys.path.insert(0, str(root))
    from route_lease import exclusive
    with exclusive(0):
        preflight(root)
        require(not paused(d, s), 'paused before player launch')
        active = s['active']
        require(active['id'] == a.label, 'not the active leg')
        require(active['deadline'] - time.time() >= LEG_MIN - 10, 'insufficient complete route budget')
        launch = root / 'harness/launch.py'
        sys.path.insert(0, str(launch.parent))
        sys.argv = [str(launch), a.label, m['hosts'][active['side']], '--require-d16-hits',
                    '--no-progress', '600', '--deadline', str(active['deadline'])]
        # Deliver KeyboardInterrupt to the existing supervisor (it owns trace, job cleanup and result recording).
        finished = threading.Event()

        def watch():
            while not finished.wait(1):
                if paused(d, s):
                    _thread.interrupt_main()
                    return

        threading.Thread(target=watch, daemon=True).start()
        try:
            runpy.run_path(str(launch), run_name='__main__')
        finally:
            finished.set()


def rejection(row, label, evidence, why):
    info = {'run': label, 'reason': row.get('stop_reason') or why, 'qualification': why,
            'issues': row.get('qualification_issues', []), 'milestone': row.get('last_milestone'),
            'trace': row.get('stall_trace'), 'evidence': str(evidence), 'first_red': row.get('first_red')}
    log = evidence.with_name('host.log')
    if log.is_file() and row.get('stop_reason') != 'performance_window_captured':
        # The pinned reporter can stop parsing before it publishes first_red. Keep its original issues separately.
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'dm/windows/tools'))
        from ticket_reduce import scan_console
        try:
            observed = scan_console(log)
            info.update(first_red=observed['first_red'] or info['first_red'],
                        display_teardown=observed['display_teardown'], console_issues=observed['issues'])
        except OSError as error:
            info['console_error'] = str(error)
    return info


def finish(d, m, s, rc):
    active = s['active']
    label = active['id']
    p = result(Path(m['root']), label)
    try:
        require(rc in (None, 0), f'supervisor exit {rc}')
        accept(m, s, label)
        active['accepted'] = True
    except (ValueError, KeyError, TypeError, OSError) as error:
        try:
            row = read(p)
        except (ValueError, OSError):
            row = {}
        issue = rejection(row, label, p if p.exists() else d / (label + '.log'), str(error))
        active['rejection'] = issue
        if row.get('stop_reason') != 'interrupted' or not paused(d, s):
            s['blocked'] = issue
    s['attempts'].append(active)
    s['active'] = None
    save(d / 'state.json', s)


def resume(d, a):
    with driver_lock(d):
        # A pause requested during preflight must win over this resume.
        resume_token = pause_token(d)
        s = read(d / 'state.json')
        m = manifest(d, s)
        root = Path(m['root'])
        check_files(m['files'])
        for r in s['accepted']:
            require(digest(result(root, r['id'])) == r['result_sha256'], f"accepted result changed: {r['id']}")
        sys.path.insert(0, str(root))
        if s['active']:
            # Do not reconcile partial result.json while the old supervisor is still reducing evidence.
            from route_lease import exclusive
            with exclusive(0):
                finish(d, m, s, None)
        if s['blocked']:
            require(a.retry_note and a.retry_note.strip(), f"diagnose {s['blocked']['run']} first; then supply --retry-note")
            s['attempts'][-1]['retry_note'] = a.retry_note
            s['blocked'] = None
        if a.minutes is not None:
            require(math.isfinite(a.minutes) and a.minutes > 0, '--minutes must be positive and finite')
            s['cutoff'] = time.time() + 60 * a.minutes
        require(s['cutoff'] is not None, 'set a whole-run deadline with --minutes')
        s['acknowledged_pause'] = resume_token
        save(d / 'state.json', s)
        started = 0
        while len(s['accepted']) < 4 and started < a.legs and not paused(d, s):
            if started:
                check_files(m['files'])
            deadline = min(time.time() + LEG_MAX, s['cutoff'] - COMPARE_RESERVE)
            require(deadline - time.time() >= LEG_MIN, 'cutoff leaves insufficient time for one complete leg')
            preflight(root)
            i = len(s['accepted'])
            label = f"{m['prefix']}-{i+1}{ORDER[i]}-{len(s['attempts'])+1}"
            require(not result(root, label).parent.parent.exists(), f'run label already exists: {label}')
            s['active'] = {'id': label, 'side': ORDER[i], 'deadline': deadline}
            save(d / 'state.json', s)
            cmd = [sys.executable, '-B', '-u', str(Path(__file__).resolve()), str(d), '_leg', label]
            with (d / (label + '.log')).open('xb') as log:
                try:
                    rc = subprocess.run(cmd, cwd=root, stdout=log, stderr=subprocess.STDOUT,
                                        timeout=max(1, deadline - time.time() + 5)).returncode
                except subprocess.TimeoutExpired:
                    rc = 'outer deadline'
            finish(d, m, s, rc)
            status(d, s)
            if s['blocked']:
                return 1
            started += 1
        if len(s['accepted']) == 4 and not s['compared'] and not paused(d, s):
            remaining = s['cutoff'] - time.time()
            require(remaining > 0, 'cutoff expired before comparison')
            output = d / 'abba.json'
            cmd = [sys.executable, '-B', str(root / 'harness/compare.py'), 'abba', *[r['id'] for r in s['accepted']],
                   '--output', str(output)]
            subprocess.run(cmd, cwd=root, stdout=subprocess.DEVNULL, check=True, timeout=min(90, remaining))
            from ledger import decision
            save(d / 'decision.json', decision(output))
            s['compared'] = True
            save(d / 'state.json', s)
        status(d, s)
    return 0


def main(argv=None):
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('campaign', type=Path, help='new or existing campaign directory outside the checkout')
    sub = cli.add_subparsers(dest='command', required=True)
    create = sub.add_parser('init', help='pin route, original D16 and candidate without starting a player')
    create.add_argument('--root', required=True, type=Path, help='forest campaign root containing harness/ and runs/')
    create.add_argument('--variant', required=True, help='candidate directory name below ROOT/builds')
    create.add_argument('--reference', required=True, help='qualified original D16 timing run label for the route')
    create.add_argument('--accept', action='append', default=[], metavar='ID', help='import a qualified prefix in acquisition order')
    create.add_argument('--rejected', metavar='ID', help='record a rejected attempt at the next leg; requires diagnosis on resume')
    sub.add_parser('status', help='show accepted IDs, active/next leg and last rejection')
    sub.add_parser('pause', help='stop the active supervisor and prevent the next launch')
    go = sub.add_parser('resume', help='continue from the first missing leg (never promote a build)')
    go.add_argument('--minutes', type=float, help='set a new whole-campaign deadline relative to now; otherwise keep cutoff')
    go.add_argument('--legs', type=int, choices=range(1, 5), default=4, help='maximum new legs in this invocation')
    go.add_argument('--retry-note', help='diagnosis of last rejection before retrying')
    sub.add_parser('_leg', help=argparse.SUPPRESS).add_argument('label')
    a = cli.parse_args(argv)
    d = a.campaign.resolve()
    try:
        if a.command == 'init':
            init(d, a)
        elif a.command == 'status':
            status(d, read(d / 'state.json'))
        elif a.command == 'pause':
            require((d / 'state.json').is_file(), 'no initialized campaign')
            (d / 'pause').touch()
            status(d, read(d / 'state.json'))
        elif a.command == '_leg':
            run_leg(d, a)
        else:
            return resume(d, a)
    except (KeyError, OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        cli.exit(1, f'{cli.prog}: {error}\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
