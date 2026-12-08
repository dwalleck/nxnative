"""Build a Windows TicketFour diagnostic observer, or reduce its completed texture work."""
import argparse
from pathlib import Path
import sys

TOOLS = Path(__file__).resolve().parents[1] / 'dm/windows/tools'


def main():
    cli = argparse.ArgumentParser(description=__doc__, usage='%(prog)s {build,reduce} [options]')
    cli.add_argument('operation', choices=('build', 'reduce'), help='build the diagnostic-only host or reduce a sealed present range')
    args = cli.parse_args(sys.argv[1:2])
    sys.path.insert(0, str(TOOLS))
    if args.operation == 'build':
        from ticket_observer import main as command
    else:
        from ticket_reduce import main as command
    return command(sys.argv[2:])


if __name__ == '__main__':
    sys.exit(main())
