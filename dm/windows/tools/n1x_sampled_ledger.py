"""Test each square BC4 donor class independently against the original sampled-image budget."""
import argparse
from collections import Counter
from pathlib import Path
from struct import Struct


# full_record: present, draw, context, resident bytes, allocation bytes, op,
# format features, memory type, dedicated flags, and the twelve view-shape words.
RECORD = Struct('<5Q16I')


def replay(ledger, first, last):
    live = 0
    previous = (0, 0)
    context = None
    slots = {}
    counts = {side: Counter() for side in (1024, 1536)}
    seen = set()
    with ledger.open('rb') as stream:
        for record in iter(lambda: stream.read(RECORD.size), b''):
            p, draw, ctx, total, size, op, features, typ, _, *shape = RECORD.unpack(record)
            if p > last:
                break
            if context is None:
                context = ctx
            if (ctx != context or previous > (p, draw) or op not in (1, 2, 3)
                    or total != live + (size if op == 1 else 0) or total < size):
                raise ValueError(f'inconsistent single-device lifetime ledger at {p}:{draw}')
            previous = (p, draw)
            live = total if op == 1 else total - size
            window = p >= first
            if window:
                seen.add(p)
            side = shape[1]
            if side in counts and shape == [139, side, side, 0, 11, 0, 0, 1, 3, 3, 3, 3]:
                z = counts[side]
                if op == 1:
                    z['allocs'] += window
                    donor = slots.get(side)
                    if donor and donor[:2] == (size, typ) and donor[2] & features == features:
                        z['fits'] += window
                        z['same_graphics_serial'] += window and donor[3:] == (p, draw)
                        del slots[side]
                elif size <= 2 << 20:
                    slots[side] = (size, typ, features, p, draw)
                    z['releases'] += window
                    z['over_on_release'] += window and total > 512 << 20
            # Even unrelated allocations can expel a donor. Consume a compatible donor
            # before charging an allocation, never keep it on top of the resident peak.
            for side in counts:
                if side in slots and live + slots[side][0] > 512 << 20:
                    del slots[side]
    if seen != set(range(first, last + 1)):
        raise ValueError('requested window is not fully represented in the ledger')
    return counts


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ledger', type=Path)
    parser.add_argument('first', type=int)
    parser.add_argument('last', type=int)
    args = parser.parse_args()
    if not 0 < args.first <= args.last:
        parser.error('expected 0 < first <= last')
    for side, counts in replay(args.ledger, args.first, args.last).items():
        print(f'BC4 {side}x{side}:', ' '.join(f'{k}={counts[k]}' for k in
              ('allocs', 'fits', 'same_graphics_serial', 'releases', 'over_on_release')))
