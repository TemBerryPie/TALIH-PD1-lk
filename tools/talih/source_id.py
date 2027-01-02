"""Run on the host; pass stdout to make as TALIH_SOURCE_ID in a copied tree."""

import argparse
import os
import re
import subprocess
from pathlib import Path


def git_source_id():
    root = str(Path(__file__).resolve().parents[2])

    def git(*args):
        return subprocess.check_output(['git'] + list(args), cwd=root).strip()

    try:
        commit = git('rev-parse', '--verify', 'HEAD').decode('ascii')[:7]
        dirty = git('status', '--porcelain', '--untracked-files=normal')
    except (OSError, subprocess.CalledProcessError):
        raise SystemExit('Cannot read Git state; pass TALIH_SOURCE_ID from the host')
    return commit + ('+dirty' if dirty else '')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--header', metavar='RELEASE', help='emit LK version macros')
    args = parser.parse_args()
    if args.header is None:
        print(git_source_id())
        return

    source = os.environ.get('TALIH_SOURCE_ID')
    if source is None:
        source = git_source_id()
    if not re.fullmatch(r'[0-9a-fA-F]{7,64}(\+dirty)?', source):
        parser.error('expected TALIH_SOURCE_ID=<git hash>[+dirty]')
    commit = source[:7].lower()
    dirty = source.endswith('+dirty')
    tag = args.header + ' ' + commit + ('+dirty' if dirty else '')
    if not re.fullmatch(r'[A-Za-z0-9._-]+', args.header) or len(tag) > 24:
        parser.error('invalid release or TALIH_BUILD_TAG exceeds 24 ASCII characters')
    print('#define TALIH_BUILD_TAG "%s"' % tag)
    print('#define LK_VER_TAG TALIH_BUILD_TAG')
    print('#define PICO_COMMIT "%s"' % (commit + ('+' if dirty else '')))


if __name__ == '__main__':
    main()
