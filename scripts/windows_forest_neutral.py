"""Run one diagnostic slot-03 HUD + neutral window with the pinned N1X campaign harness."""
import argparse
import math
import os
from pathlib import Path
import runpy
import subprocess
import sys
import time

from windows_forest_campaign import name, preflight


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('forest', type=Path, help='trusted forest-8h-01 archive containing the pinned harness and references')
    cli.add_argument('host', type=Path, help='native ARM64 m2_host.exe with matching PDB and codec alongside')
    cli.add_argument('label', help='new run ID, never reused')
    cli.add_argument('--minutes', type=float, default=45, help='whole-run deadline including trace and cleanup (default: 45)')
    cli.add_argument('--preflight-only', action='store_true', help='check the session, lease, paths and unused label without starting the player')
    args = cli.parse_args()
    root, host = args.forest.resolve(), args.host.resolve()
    launcher = root / 'harness/launch.py'
    try:
        if os.name != 'nt' or not math.isfinite(args.minutes) or args.minutes <= 1:
            raise ValueError('interactive Windows and a finite deadline longer than one minute are required')
        label = name(args.label)
        for path in (launcher, root / 'route_lease.py', root / 'session_gate.py', host, host.with_suffix('.pdb'), host.with_name('libdav1d-7.dll')):
            if not path.is_file():
                raise ValueError(f'missing route input: {path}')
        sys.path.insert(0, str(root))
        from route_lease import exclusive
        with exclusive(0):
            preflight(root)
            output = root / 'runs' / label
            if output.exists():
                raise ValueError(f'run label already exists: {output}')
            if args.preflight_only:
                print(f'Preflight OK. No player launched. Results would go to {output / ("01-" + label)}')
                return 0
            for key in ('DM_WINARM64_M2_DIR', 'DM_WINARM64_M3_DIR'):
                os.environ.pop(key, None)
            sys.path.insert(0, str(launcher.parent))
            sys.argv = [str(launcher), label, str(host), '--diagnostic', '--require-d16-hits',
                        '--no-progress', '600', '--deadline', str(time.time() + args.minutes * 60)]
            runpy.run_path(str(launcher), run_name='__main__')
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        cli.exit(1, f'{cli.prog}: {error}\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
