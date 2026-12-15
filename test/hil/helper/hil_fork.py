#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A fork's pull request on the rig: its firmware under the default branch's harness (pr_comment.yml's hil-fork job;
agentrc `hil` skill, Fork pull requests). What it reads from the fork is data, never run.

  admit SRC CONFIG   copy from SRC, the fork's downloaded binaries-* artifacts, into a new cmake-build/ only the files
                     hil_test.py flashes for CONFIG's boards; write the report's note to $HIL_REPORT_DIR and print
                     hil_test.py's `-b` arguments, empty when the fork built for none of them
  changed FILE       the note's line for the pull request's changed files, one per line in FILE, that the rig did not
                     run; prints nothing when there is none
"""
import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

HIL = Path(__file__).resolve().parents[1]
ROOT = HIL.parents[1]
sys.path[:0] = [str(HIL), str(ROOT / 'tools')]
import change_impact  # noqa: E402
import hil_flash  # noqa: E402
from helper import agentrc, hil_report, hil_util  # noqa: E402

NOTE = 'hil_report.fork.md'
PARK = 'device/board_test'
MAX_FLASH_ARGS = 4096   # bytes; a real one is a few hundred
MAX_CONFIG_ENV = 64 << 10   # bytes; a real one is about 6 KiB
HARNESS = re.compile(r'test/hil/(?!test/)|tools/change_impact\.py$|\.github/workflows/(build|pr_comment)\.yml$')


def fork_firmware():
    return agentrc.load_file('skills/hil/scripts/fork_firmware.py')


def example_files(src, build, example, flasher) -> list:
    """The files of SRC that flashing `example` from `build` takes, [] when the fork did not build it."""
    fw = fork_firmware()
    here = f'{build}/{example}'
    image = Path(example).name + hil_flash.FLASHER_SUFFIX[flasher]
    if not os.path.lexists(Path(src) / here / image):
        return []
    if flasher not in hil_util.ESP_IDF_FLASHERS:
        return [f'{here}/{image}']
    try:
        text = fw.read_file(src, f'{here}/flash_args', MAX_FLASH_ARGS).decode('ascii')
        target = json.loads(fw.read_file(src, f'{here}/config.env', MAX_CONFIG_ENV))['IDF_TARGET']
        _, pairs = hil_util.provider().flash_args_tokens(text)
    except (ValueError, KeyError, TypeError, RecursionError) as e:
        raise fw.Refused(f'{here}: {e}') from None
    names = {name for _, name in pairs or ()}
    why = hil_util.provider().flash_args_layout_problem(text, names)
    if not why and image not in names:
        why = f'flash_args does not place {image}'
    if not why and not (isinstance(target, str) and re.fullmatch(r'esp32[a-z0-9]*', target)):
        why = f'config.env: IDF_TARGET {target!r}'
    if why:
        raise fw.Refused(f'{here}: {why}')
    return [f'{here}/{name}' for name in ('flash_args', 'config.env', *sorted(names))]


def admit(src, config, dest) -> tuple:
    """(boards with firmware copied to `dest`, {board: why its firmware was refused}), in CONFIG's order."""
    fw = fork_firmware()
    boards, refused = [], {}
    for entry in json.loads(Path(config).read_text(encoding='utf-8'))['boards']:
        board = hil_util.hil_boards().resolve(entry)
        examples = dict.fromkeys([*change_impact.board_tests(board), PARK])
        try:
            builds = [f'cmake-build-{v["name"]}' for v in hil_report.board_variants(board)]
            found = {b: {e: example_files(src, b, e, board['flasher']['name'].lower()) for e in examples}
                     for b in builds}
            files = [f for b in builds for e in examples for f in found[b][e]]
            # hil_test.py parks last with the first variant's, and may between variants with each one's own
            unparked = [b for b in builds if not found[b][PARK] and (b == builds[0] or any(found[b].values()))]
            if files and unparked:
                raise fw.Refused(f'no {PARK} to park the board with in {", ".join(unparked)}')
            fw.admit_files(src, dest, dict.fromkeys(files))
        except fw.Refused as e:
            refused[board['name']] = str(e)
        else:
            if files:
                boards.append(board['name'])
    return boards, refused


def literal(text) -> str:
    """`text` as inline code of one short line, whatever a fork put in it."""
    return '`' + re.sub(r'[^ -_a-~]', '?', str(text))[:200] + '`'


def note(harness, refused) -> str:
    lines = [f'_Firmware of a fork, tested with the default branch\'s harness at {harness[:9]}; boards it has no '
             f'firmware for did not run._']
    lines += [f'- **{board}** not run, its firmware was refused: {literal(why)}' for board, why in refused.items()]
    return '\n'.join(lines) + '\n'


def changed_line(paths) -> str:
    own = [p for p in paths if HARNESS.match(p)]
    if not own:
        return ''
    more = f' and {len(own) - 5} more' if len(own) > 5 else ''
    return f'⚠️ _Changed by this pull request but not run on the rig:_ {", ".join(map(literal, own[:5]))}{more}'


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(prog='hil_fork.py', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('admit')
    p.add_argument('src')
    p.add_argument('config')
    p = sub.add_parser('changed')
    p.add_argument('file')
    args = parser.parse_args(argv)
    if args.cmd == 'changed':
        line = changed_line(Path(args.file).read_text(encoding='utf-8').splitlines())
        print(line, end='\n' if line else '')
        return 0
    dest = ROOT / 'cmake-build'
    if dest.exists():
        parser.error(f'{dest} exists: the admitted firmware must be all it holds')
    report_dir = Path(os.environ['HIL_REPORT_DIR'])
    boards, refused = admit(args.src, args.config, dest)
    harness = subprocess.run(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'], check=True, capture_output=True,
                             text=True).stdout.strip()
    report_dir.mkdir(parents=True, exist_ok=True)
    (report_dir / NOTE).write_text(note(harness, refused), encoding='utf-8')
    print(' '.join(f'-b {b}' for b in boards))
    return 0


if __name__ == '__main__':
    sys.exit(main())
