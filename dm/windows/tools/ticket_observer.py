"""Stage/build the sidecar-enabled TicketFour diagnostic executable, not a timing executable.

Use the pinned route launcher with --diagnostic --env DM_M4_TICKET_SIDECAR=<new absolute path>.
This tool never runs the player. It stages from a verified parent, not the working tree or inherited objects.
"""

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
TOOLS = 'dm/windows/tools/'
WRITER = ('ticket_texture.c', 'ticket_texture.h', 'ticket_draw.inc')
SMOKE = REPO / 'dm/tools/tests/ticket_writer_smoke.c'
ARTIFACTS = {'exe': 'm2_host.exe', 'pdb': 'm2_host.pdb', 'codec': 'libdav1d-7.dll'}
SHA = re.compile(r'[0-9a-f]{64}')


def file_digest(path):
    h = sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def replace(text, before, after):
    require(text.count(before) == 1, f'expected exactly one TicketFour hook: {before!r}')
    return text.replace(before, after, 1)


def resources(text):
    text = replace(text, 'static int sample_bytes_equal(', '#include "ticket_draw.inc"\n\nstatic int sample_bytes_equal(')
    snapshot = '        next = d->sample_watch(upload->encoded, sample_source_span(upload), sample->validated, &clean);'
    text = replace(text, snapshot, snapshot + '''
        if (!next) { TICKET_EVENT(sample, snapshot_probe_failed, 0, sample_source_span(upload)); }
        else if (sample->validated && clean) { TICKET_EVENT(sample, snapshot_probe_clean, 0, sample_source_span(upload)); }
        else { TICKET_EVENT(sample, snapshot_probe_unproven, 0, sample_source_span(upload)); }''')
    text = replace(text, '''    if (d->sample_watch && sample_supports_witness(sample, upload))
        next = d->sample_watch(upload->encoded, sample_source_span(upload), prior, &clean);''', '''    if (d->sample_watch && sample_supports_witness(sample, upload)) {
        next = d->sample_watch(upload->encoded, sample_source_span(upload), prior, &clean);
        if (!next) { TICKET_EVENT(sample, witness_probe_failed, 0, sample_source_span(upload)); }
        else if (clean) { TICKET_EVENT(sample, witness_probe_clean, 0, sample_source_span(upload)); }
        else { TICKET_EVENT(sample, witness_probe_unproven, 0, sample_source_span(upload)); }
    } else { TICKET_EVENT(sample, witness_probe_unavailable, 0, 0); }''')
    text = replace(text, '''        } else if (key->shadow_writer && index < d->sample_count &&
                   (s->upload || same_sample_backing(d, s, src->upload))) {
            // A pending writer would read the identical bytes at staging;
            // a previously uploaded image must still match its snapshot.
            m4_phase_sample_image(M4_SAMPLE_DEPTH_ALIAS_SHARED);
            return index;
        }''', '''        } else if (key->shadow_writer && index < d->sample_count) {
            if (s->upload || same_sample_backing(d, s, src->upload)) {
                if (!s->resident) { TICKET_EVENT(s, second_pending, key->id, 0); }
                else if (s->snapshot) { TICKET_EVENT(s, second_snapshot, key->id, 0); }
                // The resident/no-snapshot case is recorded where the hit is revoked.
                m4_phase_sample_image(M4_SAMPLE_DEPTH_ALIAS_SHARED);
                return index;
            }
            TICKET_EVENT(s, second_backing_rejected, key->id, 0);
        }''')
    anchor = '                // Match the pending upload that this alias would have shared'
    text = replace(text, anchor, '                TICKET_EVENT(sample, fallback_second_unproven, key.id, 0);\n' + anchor)
    anchor = '        swap_sample_slots(d, d->sample_count, i);'
    text = replace(text, anchor, anchor + '\n        if (key.generation) { TICKET_EVENT(next, exact_hit, 0, 0); }')
    anchor = '    }\n    const uint32_t limit = src->cube ?'
    text = replace(text, anchor, '        if (key.generation) { TICKET_EVENT(next, fallback_exact_miss, 0, 0); }\n' + anchor)
    anchor = '    if (snapshot_size && !sample_snapshot_fits(d, sample, snapshot_size)) {'
    text = replace(text, anchor, anchor + '\n        TICKET_EVENT(sample, snapshot_budget, 0, 0);')
    anchor = '            witness = d->sample_watch(upload->encoded, sample_source_span(upload), 0, &clean);'
    text = replace(text, anchor + '\n        }', anchor + '''
            if (witness) { TICKET_EVENT(sample, seed_ok, 0, sample_source_span(upload)); }
            else { TICKET_EVENT(sample, seed_failed, 0, sample_source_span(upload)); }
        } else { TICKET_EVENT(sample, seed_unavailable, 0, 0); }''')
    anchor = '    remember_sample_backing(d, sample, backing, snapshot_size);'
    text = replace(text, anchor, anchor + '\n    if (snapshot_size && !sample->snapshot) { TICKET_EVENT(sample, snapshot_oom, 0, 0); }')
    anchor = '    d->CmdCopyBufferToImage(d->cmd, d->buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, image->levels, copies);'
    return replace(text, anchor, anchor + '\n    if (dm_ticket_enabled) sample->ticket_work = DM_TICKET_completed_copy;')


def submit(text):
    anchor = '    VkResult r = d->BeginCommandBuffer(d->cmd, &begin);'
    text = replace(text, anchor, '    d->ticket_samples_recorded = 0;\n' + anchor)
    text = replace(text, '    d->in_flight = 0;', '''    d->in_flight = 0;
    if (dm_ticket_enabled && d->ticket_samples_recorded) ticket_fenced_samples(d);''')
    anchor = '        if (d->samples[i].resident) {\n            d->samples[i].upload = NULL;'
    text = replace(text, anchor, '''        if (d->samples[i].resident) {
            if (dm_ticket_enabled) d->samples[i].ticket_work = d->samples[i].snapshot ?
                DM_TICKET_completed_snapshot_reuse : DM_TICKET_completed_clean_reuse;
            d->samples[i].upload = NULL;''')
    # finish_recording is also used by texture blits, which do not use these samples.
    anchor = '    return VK_SUCCESS;\n}\n\nstatic void discard_sample_witnesses('
    return replace(text, anchor, '    d->ticket_samples_recorded = 1;\n' + anchor)


def draw(text):
    text = replace(text, '#include "m4_draw.h"', '#include "m4_draw.h"\n#include "ticket_texture.h"')
    text = replace(text, 'struct dm_m4_draw {\n', 'struct dm_m4_draw {\n    int ticket_samples_recorded;\n')
    anchor = '    int resident;\n    struct draw_transfer levels[DRAW_MIPS];'
    return replace(text, anchor, '    enum dm_ticket_event ticket_work;\n' + anchor)


def present(text):
    text = replace(text, '#include "m4_overlay.h"', '#include "m4_overlay.h"\n#include "ticket_texture.h"')
    text = replace(text, '    displays = entry;', '    displays = entry;\n    dm_ticket_window_open();')
    anchor = '    ReleaseSRWLockExclusive(&display_lock);\n    if (r != VK_SUCCESS && r != VK_NOT_READY)'
    return replace(text, anchor, '    if (r == VK_SUCCESS) dm_ticket_present();\n' + anchor)


def host(text):
    text = replace(text, '#include "m4_phase.h"', '#include "m4_phase.h"\n#include "ticket_texture.h"')
    return replace(text, '    m4_phase_init();', '''    m4_phase_init();
    if (!dm_ticket_open()) dm_fail("cannot create exclusive DM_M4_TICKET_SIDECAR");''')


def recipe(text):
    anchor = '    "%dm%\\gfx\\nvn\\nvn_tex.c"'
    return replace(text, anchor, '    "%src%ticket_texture.c" ^\n' + anchor)


HOOKS = {'m4_draw_resources.inc': resources, 'm4_draw_submit.inc': submit, 'm4_draw.c': draw,
         'm4_present.inc': present, 'm2_host.c': host, 'build_host.cmd': recipe}


def stage(parent, output, expected_identity):
    parent, output = parent.resolve(), output.resolve()
    require(not output.is_relative_to(REPO) and not output.is_relative_to(parent),
            'output must be outside both the checkout and the production build')
    identity_path = parent / 'identity.json'
    raw_identity = identity_path.read_bytes()
    require(SHA.fullmatch(expected_identity) and sha256(raw_identity).hexdigest() == expected_identity,
            'production identity.json does not match --parent-identity')
    pin = json.loads(raw_identity)
    require(pin['label'] == 'TicketFour', 'expected the pinned TicketFour parent')
    raw_manifest = (parent / 'source.sha256').read_bytes()
    require(sha256(raw_manifest).hexdigest() == pin['source_pin'], 'production source manifest changed')
    for key, name in ARTIFACTS.items():
        require(file_digest(parent / 'new' / name) == pin[key], f'production {name} changed')

    entries = {}
    names = set()
    for line in raw_manifest.decode('ascii').splitlines():
        digest, sep, name = line.partition('  ')
        parts = PurePosixPath(name)
        require(sep and SHA.fullmatch(digest) and name.startswith('dm/') and parts.as_posix() == name
                and '..' not in parts.parts and ':' not in name and '\\' not in name and name.casefold() not in names,
                f'invalid production source manifest line: {line!r}')
        names.add(name.casefold())
        entries[name] = digest
    require(all(TOOLS + name in entries for name in HOOKS), 'required hook sources are missing from the pin')
    require(not any((TOOLS + name).casefold() in names for name in (*WRITER, 'ticket_identity.h')),
            'parent already contains this observer')

    output.mkdir(exist_ok=False, parents=False)
    source = output / 'src'
    changes = {}
    for name, expected in entries.items():
        body = (parent / 'src' / name).read_bytes()
        require(sha256(body).hexdigest() == expected, f'production source changed: {name}')
        if name.startswith(TOOLS) and (transform := HOOKS.get(name[len(TOOLS):])):
            body = transform(body.decode('utf-8').replace('\r\n', '\n')).encode('utf-8')
            changes[name] = sha256(body).hexdigest()
        dst = source / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(body)
    for name in WRITER:
        body = (HERE / name).read_bytes()
        (source / TOOLS / name).write_bytes(body)
        changes[TOOLS + name] = sha256(body).hexdigest()
    identity = sha256(json.dumps([expected_identity, changes], sort_keys=True).encode('ascii')).hexdigest()
    (source / TOOLS / 'ticket_identity.h').write_text(f'#define DM_TICKET_IDENTITY "{identity}"\n', encoding='ascii')
    return {'schema': 1, 'mode': 'diagnostic-only', 'sidecar_identity': identity, 'parent': str(parent),
            'parent_identity_sha256': expected_identity, 'parent_source_sha256': pin['source_pin'],
            'parent_artifacts': {key: pin[key] for key in ARTIFACTS}, 'overlay_sources': changes}


def build(output, vcvars, llvm_bin, provenance):
    require(os.name == 'nt' and vcvars.is_file() and llvm_bin.is_dir(), 'provide native ARM64 vcvars and LLVM paths')
    artifact_dir = output / 'new'
    artifact_dir.mkdir()
    batch = artifact_dir / 'build-ticket-observer.cmd'
    batch.write_text('''@echo off
call "%TICKET_VCVARS%" || exit /b 1
call "%TICKET_RECIPE%" || exit /b 1
cl /nologo /std:c11 /O2 /W4 /WX /I "%TICKET_INCLUDE%" /Fe:m4_ticket_writer_smoke.exe "%TICKET_SMOKE%" ticket_texture.obj || exit /b 1
''', encoding='ascii')
    env = dict(os.environ, DM_DAV1D_DLL=str(Path(provenance['parent']) / 'new' / ARTIFACTS['codec']),
               TICKET_VCVARS=str(vcvars.resolve()), TICKET_RECIPE=str(output / 'src' / TOOLS / 'build_host.cmd'),
               TICKET_INCLUDE=str(output / 'src' / TOOLS), TICKET_SMOKE=str(SMOKE))
    env['PATH'] = str(llvm_bin.resolve()) + os.pathsep + env['PATH']
    for name in ('CL', '_CL_', 'LINK', '_LINK_'):
        env.pop(name, None)
    with (output / 'build.log').open('xb') as log:
        subprocess.run(['cmd.exe', '/d', '/c', batch.name], cwd=artifact_dir, env=env,
                       stdout=log, stderr=subprocess.STDOUT, timeout=300, check=True)
    observed = {key: file_digest(artifact_dir / name) for key, name in ARTIFACTS.items()}
    require(observed['codec'] == provenance['parent_artifacts']['codec'], 'observer codec does not match production')
    provenance['observer_artifacts'] = observed


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--parent', required=True, type=Path, help='verified TicketFour production build directory')
    parser.add_argument('--parent-identity', required=True, help='pinned SHA-256 of parent identity.json')
    parser.add_argument('--out', required=True, type=Path, help='new external directory')
    parser.add_argument('--vcvars', type=Path, help='build using this ARM64 vcvars batch; otherwise only stage')
    parser.add_argument('--llvm-bin', type=Path, help='ARM64 LLVM bin directory, required with --vcvars')
    args = parser.parse_args(argv)
    try:
        require(bool(args.vcvars) == bool(args.llvm_bin), 'specify --vcvars and --llvm-bin together')
        output = args.out.resolve()
        provenance = stage(args.parent, output, args.parent_identity)
        if args.vcvars:
            build(output, args.vcvars, args.llvm_bin, provenance)
        manifest = output / 'provenance.json'
        manifest.write_text(json.dumps(provenance, indent=2) + '\n', encoding='utf-8')
        print(manifest)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        print(f'{parser.prog}: {error}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
