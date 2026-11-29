"""Replay the 288 MiB same-draw shadow-binding workload on the Windows ARM64 GPU (no game or surface)."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

FIXTURE = Path(__file__).resolve().parents[1] / 'dm/windows/tools/shadow_replay'
sys.path.insert(0, str(FIXTURE.parent))
from ticket_inputs import (REPLAY_OVERLAY, REPLAY_RECIPE, TICKET_FOUR_IDENTITY,  # noqa: E402
                           TICKET_FOUR_SOURCE, pinned_bytes, read_ticket_four)
from ticket_reduce import reduce  # noqa: E402


def sha(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def check(ok, msg):
    if not ok:
        raise ValueError(msg)


def sources(manifest, directory):
    files = {}
    for line in manifest.decode('utf-8').splitlines():
        expected, key = line.split('  ', 1)
        path = (directory / key).resolve()
        check(key.startswith('dm/') and path.is_relative_to(directory) and key not in files, f'invalid source path: {key}')
        check(sha(path) == expected, f'source hash differs: {path}')
        files[key] = (expected, path)
    return files


def run(args, cwd, log, timeout, env=None):
    with log.open('xb') as f:
        proc = subprocess.run(args, cwd=cwd, stdout=f, stderr=subprocess.STDOUT, timeout=timeout, env=env)
    if proc.returncode:
        raise ValueError(f'{args[0]} exited {proc.returncode}; {log}\n{log.read_text(errors="replace")[-2000:]}')


def prepare(cache, tree, mode, recipe, codec_hash):
    manifest = ''.join(f'{digest}  {key}\n' for key, (digest, _) in sorted(tree.items())).encode()
    inputs = {'version': 1, 'mode': mode, 'source_sha256': hashlib.sha256(manifest).hexdigest(),
              'build_cmd': REPLAY_RECIPE, 'fixture': {p.name: sha(p) for p in FIXTURE.iterdir() if p.is_file()}}
    key = hashlib.sha256(json.dumps(inputs, sort_keys=True).encode()).hexdigest()
    work = cache / key
    bin_dir = work / 'fixture'
    exe = bin_dir / 'alias-proof.exe'
    dll = bin_dir / 'libdav1d-7.dll'
    stamp = work / 'ready.json'
    if stamp.exists():
        pinned = json.loads(stamp.read_bytes())
        check(inputs == pinned['inputs'] and sha(exe) == pinned['exe'] and sha(dll) == codec_hash,
              f'changed replay binary/DLL in {work}')
        return exe, pinned
    # Never reuse a partial build. Stage separately so failure logs remain available and next invocation can retry.
    stage = cache / f'build-{time.time_ns()}'
    stage.mkdir()
    print(f'Building {mode} in {stage}', flush=True)
    for key, (_, src) in tree.items():
        dst = stage / 'src' / key
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
    (stage / 'new').mkdir()
    (stage / 'source.sha256').write_bytes(manifest)
    (stage / 'build.cmd').write_bytes(recipe)
    run(['cmd.exe', '/d', '/c', 'build.cmd'], stage, stage / 'host-build.log', 240)
    run(['cmd.exe', '/d', '/c', 'call', str(FIXTURE / 'build.cmd'), str(stage), mode, str(stage / 'fixture')],
        stage, stage / 'fixture-build.log', 90)
    check(sha(stage / 'fixture' / dll.name) == codec_hash, 'unexpected codec in replay build')
    pinned = {'inputs': inputs, 'exe': sha(stage / 'fixture' / exe.name), 'codec': codec_hash}
    (stage / stamp.name).write_text(json.dumps(pinned, indent=2))
    stage.rename(work)
    return exe, pinned


def observer_provenance(build):
    provenance = build / 'provenance.json'
    hint = f'--observer-build must come from windows_texture_trace.py build on archived TicketFour: {build}'
    check(provenance.is_file(), hint)
    pin = json.loads(provenance.read_bytes())
    check(pin.get('mode') == 'diagnostic-only' and pin.get('parent_identity_sha256') == TICKET_FOUR_IDENTITY
          and pin.get('parent_source_sha256') == TICKET_FOUR_SOURCE, hint)
    check('observer_artifacts' in pin, f'{hint} (compile with --vcvars and --llvm-bin)')
    return provenance


def check_observer(provenance, results, expected_draws):
    build = provenance.parent
    fixture = results / 'observer'
    run(['cmd.exe', '/d', '/c', 'call', str(FIXTURE / 'build.cmd'), str(build), 'parent', str(fixture), 'observer'],
        results, results / 'observer-build.log', 90)
    sidecar = fixture / 'texture.tsv'
    log = fixture / 'draws.log'
    run([str(fixture / 'alias-proof.exe'), 'parent'], fixture, log, 120,
        env=dict(os.environ, DM_M4_TICKET_SIDECAR=str(sidecar)))
    draws = [line for line in log.read_text().splitlines() if ': RGBA=' in line]
    check(draws == expected_draws, 'diagnostic changed the parent draw results')
    evidence = reduce(sidecar, provenance, 1, len(draws))
    (fixture / 'reduced.json').write_text(json.dumps(evidence, indent=2) + '\n')
    check(evidence['coverage_complete'], f'incomplete observer records: {fixture}')
    rows = evidence['sidecar']['by_present_observed']
    for n, draw in enumerate(draws, 1):
        fields = dict(t.split('=', 1) for t in draw.split(': RGBA=')[1].split()[1:])
        copies = rows[n]['completed_copy']
        depth = int(fields['depth_copies'])
        check(copies['count'] == depth + int(fields['pressure_copies']), f'draw {n}: observer and Vulkan copy counts differ')
        if not int(fields['pressure_copies']):
            check(copies['bytes'] == int(fields['depth_bytes']), f'draw {n}: observer and Vulkan copy bytes differ')
        if draw.startswith('clean distinct IDs'):
            check(rows[n]['witness_probe_clean']['count'] and rows[n]['fallback_second_unproven']['count']
                  and not rows[n]['completed_clean_reuse']['count'], 'lost same-draw copy fallback attribution')
    print(f'Observer reconciled {len(rows)} fenced draws: {fixture}', flush=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--root', required=True, type=Path, help='archived forest-8h-01 campaign directory')
    cli.add_argument('--overlay', required=True, type=Path, help='archived extension-4h-01/alias-next source overlay')
    cli.add_argument('--output', required=True, type=Path, help='external replay build cache and immutable per-invocation results')
    cli.add_argument('--observer-build', type=Path, help='also cross-check a ticket_observer.py build against the physical Vulkan copies')
    a = cli.parse_args()
    try:
        root, overlay, output = (p.resolve() for p in (a.root, a.overlay, a.output))
        check(not output.is_relative_to(FIXTURE.parents[3]), 'replay outputs belong outside the repository')
        ticket = root / 'builds/TicketFour'
        identity, manifest = read_ticket_four(ticket, '--root to the forest-8h-01 campaign directory')
        delta = pinned_bytes(overlay / 'overlay.sha256', REPLAY_OVERLAY,
                             '--overlay must point to the archived extension-4h-01/alias-next candidate')
        recipe = pinned_bytes(ticket / 'build.cmd', REPLAY_RECIPE, 'restore the archived TicketFour build recipe')
        check((root / 'route_lease.py').is_file(), f'--root must contain the archived route_lease.py: {root}')
        observer = observer_provenance(a.observer_build.resolve()) if a.observer_build else None
        check(os.name == 'nt', 'Windows ARM64 native compiler and Vulkan GPU required')
        parent = sources(manifest, ticket / 'src')
        candidate = parent | sources(delta, overlay)
        sys.path.insert(0, str(root))
        from route_lease import exclusive
        with exclusive(0):
            hosts = subprocess.check_output(['tasklist', '/FI', 'IMAGENAME eq m2_host.exe', '/FO', 'CSV', '/NH'], timeout=10)
            check(b'"m2_host.exe"' not in hosts.lower(), 'refusing to overlap an active player')
            output.mkdir(parents=True, exist_ok=True)
            results = output / f'replay-{time.time_ns()}'
            results.mkdir()
            report = {}
            for mode, tree in [('parent', parent), ('candidate', candidate)]:
                exe, pin = prepare(output, tree, mode, recipe, identity['codec'])
                log = results / (mode + '.log')
                started = time.monotonic()
                run([str(exe), mode], exe.parent, log, 120)
                lines = log.read_text().splitlines()
                check(lines[-1].startswith('PASS ' + mode + ':'), f'missing native verdict in {log}')
                report[mode] = {'source': pin['inputs']['source_sha256'], 'exe': pin['exe'], 'elapsed_s': time.monotonic() - started,
                                'draws': [s for s in lines if ': RGBA=' in s], 'adapter': next(s for s in lines if s.startswith('Vulkan:'))}
                print(next(s for s in report[mode]['draws'] if s.startswith('clean distinct IDs')), flush=True)
            controls, candidates = (report[mode] for mode in ('parent', 'candidate'))
            check(controls['adapter'] == candidates['adapter'] and [s.split(' depth_copies=')[0] for s in controls['draws']] ==
                  [s.split(' depth_copies=')[0] for s in candidates['draws']], 'adapter, output pixels or coverage differed')
            if observer:
                check_observer(observer, results, controls['draws'])
            (results / 'result.json').write_text(json.dumps(report, indent=2) + '\n')
            print(f'PASS offscreen replay, not a gameplay timing: {results}')
    except (OSError, ValueError, KeyError, StopIteration, RuntimeError, subprocess.SubprocessError) as error:
        cli.exit(1, f'{cli.prog}: {error}\n')


if __name__ == '__main__':
    main()
