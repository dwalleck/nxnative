"""Reduce completed sampled-texture work over an explicit inclusive WSI-present range.

Only sealed, reconciled sidecar presents contribute work. Console output is independent
failure evidence; legacy console counters never substitute for missing sidecar records.

V1 is binary-mode TSV: header (magic, version, overlay identity); R (ordinal,
allocation bytes, address, span bytes, pool generation, registration, kind,
VkFormat, second registration, event, count, bytes); P (ordinal, R row count,
writer drops, display ambiguity, FNV-1a of the exact R lines including LF).
Completion is per WSI-present range, not a claim that the route passed.
"""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import sys

EVENTS = frozenset(b'''exact_hit fallback_exact_miss snapshot_probe_clean snapshot_probe_unproven snapshot_probe_failed
witness_probe_clean witness_probe_unproven witness_probe_failed witness_probe_unavailable seed_ok seed_failed seed_unavailable snapshot_budget
snapshot_oom second_pending second_snapshot second_backing_rejected fallback_second_unproven
completed_copy completed_clean_reuse completed_snapshot_reuse'''.split())
SECOND = frozenset(b'second_pending second_snapshot second_backing_rejected fallback_second_unproven'.split())
AMOUNTS = frozenset(name for name in EVENTS if name.startswith(b'completed_') or
                    (b'_probe_' in name or name.startswith(b'seed_')) and not name.endswith(b'_unavailable'))
PROBES = frozenset(name for name in AMOUNTS if not name.startswith(b'completed_'))
MAX_GROUPS = 16384
MAX_PRESENTS = 65536
U64 = (1 << 64) - 1
FNV_SEED = 0xcbf29ce484222325
FNV_FACTOR = 0x100000001b3
DECIMAL = re.compile(rb'(?:0|[1-9][0-9]{0,19})')
HEX = re.compile(rb'[0-9a-f]{16}')
IDENTITY = re.compile(rb'[0-9a-f]{64}')
PHASE = re.compile(rb'^\[m4 phase\] present=([1-9][0-9]{0,19})(?: |$)')
PHASE_FIELD = re.compile(rb'([a-z0-9_]+)=([0-9]+(?:\.[0-9]+ms)?)')
PHASE_REQUIRED = frozenset(b'draws draw prep record submit wait gpu readback diff writeback deswizzle'.split())


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def uint(token, limit=U64):
    require(DECIMAL.fullmatch(token), 'invalid unsigned integer')
    value = int(token)
    require(value <= limit, 'unsigned integer out of range')
    return value


def merge(target, source):
    for event, (calls, amount) in source.items():
        old_calls, old_amount = target.get(event, (0, 0))
        target[event] = old_calls + calls, old_amount + amount


def measures(events):
    return {event.decode('ascii'): {'count': calls, 'bytes': amount} for event, (calls, amount) in sorted(events.items())}


def empty_measures():
    return {name: (0, 0) for name in (b'completed_copy', b'completed_clean_reuse', b'completed_snapshot_reuse')}


def row(fields):
    require(len(fields) == 13, 'wrong row field count')
    allocation, address, span, generation = (uint(part) for part in fields[2:6])
    reg, kind, fmt, second = (uint(part, (1 << 32) - 1) for part in fields[6:10])
    event = fields[10]
    count, amount = (uint(part) for part in fields[11:])
    require(allocation and count and event in EVENTS, 'empty row or unknown event')
    require((bool(address and span and reg) if generation else not (address or span or reg or kind))
            and address <= U64 - span, 'invalid registered range or identity')
    require((bool(second and generation and second != reg) if event in SECOND else not second), 'invalid second binding')
    require((amount >= count if event in AMOUNTS else amount == 0), 'invalid measure for event')
    require(event not in PROBES or amount == count * span, 'watch bytes disagree with the registered span')
    return (allocation, address, span, generation, reg, kind, fmt, second, event), count, amount


def events_for(path, first, last, expected_identity):
    frames = {}
    errors = Counter()
    examples = []
    identity = None
    last_seal = 0
    pending_present = 0
    pending = {}
    invalid = set()
    bad = False
    stream_ok = True
    digest = FNV_SEED
    line_number = 0

    def issue(kind, detail, present=None):
        errors[kind] += 1
        if len(examples) < 24:
            examples.append({'kind': kind, 'line': line_number, 'present': present, 'detail': str(detail)})

    def invalidate(present):
        if first <= present <= last:
            invalid.add(present)
            frames.pop(present, None)

    try:
        with path.open('rb') as stream:
            raw = stream.readline(257)
            header = raw.removesuffix(b'\n').split(b'\t')
            line_number = 1
            require(raw.endswith(b'\n') and len(header) == 3 and header[:2] == [b'TICKET_TEXTURE', b'1']
                    and IDENTITY.fullmatch(header[2]),
                    'missing or unsupported sidecar header')
            identity = header[2].decode('ascii')
            require(expected_identity is not None and identity == expected_identity, 'sidecar identity differs from provenance')
            total_bytes = len(raw)
            while raw := stream.readline(257):
                line_number += 1
                total_bytes += len(raw)
                require(total_bytes <= 2 * 1024 ** 3, 'sidecar input limit exceeded')
                # Continuing at an arbitrary byte after an oversized record
                # could admit a false present seal.
                require(len(raw) <= 256, 'sidecar record exceeds 256 bytes')
                if not raw.endswith(b'\n'):
                    issue('truncated', 'missing final newline', pending_present or last_seal + 1)
                    if match := re.match(rb'[RP]\t([1-9][0-9]{0,19})\t', raw):
                        invalidate(uint(match[1]))
                    else:
                        invalidate(pending_present or last_seal + 1)
                    break
                fields = raw[:-1].split(b'\t')
                try:
                    require(len(fields) >= 2 and fields[0] in (b'R', b'P'), 'unknown sidecar record')
                    present = uint(fields[1], MAX_PRESENTS)
                    require(present, 'zero present ordinal')
                except ValueError as error:
                    issue('malformed', error, pending_present or last_seal + 1)
                    bad = True
                    continue
                if present <= last_seal:
                    issue('out_of_order', 'row or seal after its present was closed', present)
                    invalidate(present)
                    bad = True
                    continue
                if fields[0] == b'R':
                    if not pending_present:
                        pending_present = present
                    try:
                        require(present == pending_present, 'next present started without a seal')
                        key, count, amount = row(fields)
                        require(len(pending) < MAX_GROUPS and key not in pending, 'too many or duplicate event groups')
                        pending[key] = count, amount
                        for byte in raw:
                            digest = ((digest ^ byte) * FNV_FACTOR) & U64
                    except ValueError as error:
                        issue('malformed_row', error, present)
                        bad = True
                    continue
                if present != last_seal + 1:
                    issue('missing_present', f'no seal for {last_seal + 1}..{present - 1}', last_seal + 1)
                try:
                    require(len(fields) == 6 and HEX.fullmatch(fields[5]), 'malformed present seal')
                    require(not bad and pending_present in (0, present), 'present contains unreconciled records')
                    groups, dropped, ambiguity = (uint(part) for part in fields[2:5])
                    require(groups == len(pending) and int(fields[5], 16) == digest, 'row count or checksum mismatch')
                    require(not dropped, f'writer dropped {dropped} observations')
                    require(not ambiguity, 'writer observed ambiguous display ownership')
                    if first <= present <= last and present not in invalid:
                        classes = defaultdict(empty_measures)
                        totals = empty_measures()
                        for key, value in pending.items():
                            merge(classes[key[0]], {key[-1]: value})
                            merge(totals, {key[-1]: value})
                        frames[present] = totals, classes
                except ValueError as error:
                    issue('unreconciled_present', error, present)
                last_seal = present
                pending_present = 0
                pending.clear()
                bad, digest = False, FNV_SEED
            if pending_present or bad:
                issue('unsealed_tail', 'present has no valid closing seal', pending_present or last_seal + 1)
    except (OSError, ValueError) as error:
        issue('unreadable', error)
        stream_ok = False

    totals = empty_measures()
    classes = defaultdict(empty_measures)
    for frame_totals, frame_classes in frames.values():
        merge(totals, frame_totals)
        for allocation, events in frame_classes.items():
            merge(classes[allocation], events)
    missing = sorted(set(range(first, last + 1)) - frames.keys())
    complete = stream_ok and not missing
    return {'sidecar_identity': identity, 'complete': complete, 'last_seal_seen': last_seal,
            'covered_presents': sorted(frames), 'missing_presents': missing, 'issues': dict(errors), 'examples': examples,
            'completed_totals': measures(totals) if complete else None,
            'observed_lower_bound': measures(totals) if frames else None,
            'by_present_observed': {p: measures(detail[0]) for p, detail in sorted(frames.items())},
            'by_present_allocation_observed': {
                p: {size: measures(events) for size, events in sorted(frame_classes.items())}
                for p, (_, frame_classes) in sorted(frames.items())
            },
            'by_allocation_observed': {size: measures(events) for size, events in sorted(classes.items())}}


def scan_console(path):
    """Keep scanning for the first host RED even if a phase or legacy row is broken."""
    first_red = teardown = None
    issues = Counter()
    examples = []
    last_phase = 0

    def issue(kind, line, present=None):
        issues[kind] += 1
        if len(examples) < 24:
            examples.append({'kind': kind, 'line': line, 'phase': present})

    with path.open('rb') as stream:
        for number, raw in enumerate(stream, 1):
            line = raw.rstrip(b'\r\n')
            if first_red is None and (at := line.find(b'[RED] ')) >= 0:
                value = re.split(rb'\[(?:fs|m4 (?:display|phase)|m4\.ticket)[^\]]*\]', line[at:], maxsplit=1)[0]
                first_red = {'line': number, 'message': value.rstrip().decode('utf-8', errors='replace')}
            if teardown is None and (at := line.find(b'[m4 display] teardown:')) >= 0:
                value = line[at:].split(b'[RED] ', 1)[0].rstrip()
                teardown = {'line': number, 'message': value.decode('utf-8', errors='replace'),
                            'wm_close': b' message=WM_CLOSE ' in value}
            if line.startswith(b'[m4 phase]'):
                match = PHASE.match(line)
                present = int(match[1]) if match else None
                fields = [PHASE_FIELD.fullmatch(token) for token in line[match.end():].split()] if match else []
                keys = {field[1] for field in fields if field}
                if (present is None or present <= last_phase or not raw.endswith(b'\n') or not all(fields)
                        or len(keys) != len(fields) or not PHASE_REQUIRED.issubset(keys)):
                    issue('malformed_phase', number, present)
                else:
                    last_phase = present
            if b'[m4.ticket' in line and b'[fs]' in line:
                issue('legacy_counter_filesystem_interleave', number)
    return {'first_red': first_red, 'display_teardown': teardown, 'issues': dict(issues), 'examples': examples}


def reduce(sidecar, provenance, first, last, console=None):
    require(1 <= first <= last <= MAX_PRESENTS, f'expected 1 <= first <= last <= {MAX_PRESENTS}')
    expected_identity = None
    if provenance is not None:
        pin = json.loads(provenance.read_bytes())
        expected_identity = pin['sidecar_identity']
        require(pin['schema'] == 1 and pin['mode'] == 'diagnostic-only'
                and isinstance(expected_identity, str) and IDENTITY.fullmatch(expected_identity.encode('ascii')),
                'invalid diagnostic provenance')
    console_result = scan_console(console) if console is not None else None
    counts = events_for(sidecar, first, last, expected_identity) if sidecar is not None else None
    return {'schema': 1, 'diagnostic_only': True, 'range': {'first': first, 'last': last}, 'sidecar': counts,
            'coverage_complete': bool(counts and counts['complete']), 'console': console_result,
            'first_failure': console_result['first_red'] if console_result else None}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sidecar', type=Path)
    parser.add_argument('--provenance', type=Path)
    parser.add_argument('--console', type=Path, help='host.log; can inspect legacy failures with no sidecar')
    parser.add_argument('--first', required=True, type=int, help='first accepted native present (inclusive)')
    parser.add_argument('--last', required=True, type=int, help='last accepted native present (inclusive)')
    parser.add_argument('--output', type=Path, help='new report file; default stdout')
    args = parser.parse_args(argv)
    try:
        require((args.sidecar is not None) == (args.provenance is not None) and (args.sidecar or args.console),
                'supply --sidecar with --provenance, or --console alone for failure triage')
        report = reduce(args.sidecar, args.provenance, args.first, args.last, args.console)
        body = json.dumps(report, indent=2) + '\n'
        if args.output is None:
            sys.stdout.write(body)
        else:
            with args.output.open('x', encoding='utf-8') as stream:
                stream.write(body)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f'{parser.prog}: {error}', file=sys.stderr)
        return 2
    return 0 if report['coverage_complete'] and not report['first_failure'] else 1


if __name__ == '__main__':
    sys.exit(main())
