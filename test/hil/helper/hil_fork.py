#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A fork's pull request on the rig: its firmware under the default branch's harness (pr_comment.yml's hil-fork job;
agentrc `hil` skill, Fork pull requests). What it reads from the fork is data, never run.

  admit SRC CONFIG   copy from SRC, the fork's downloaded binaries-* artifacts (zips), into a new cmake-build/ only the
                     files hil_test.py flashes for CONFIG's boards; write the report's note to $HIL_REPORT_DIR and
                     print hil_test.py's `-b` arguments, empty when the fork built for none of them. Exit 3, no board:
                     the artifacts pass a limit or are no plain zips, or each board they have firmware for was refused,
                     or it is for none of the board's tests. Boards whose firmware was refused are counted in the step
                     output `<CONFIG's stem>_refused`, unset for none
  tested CONFIG      the step output `<CONFIG's stem>=true` when a test passed in $HIL_REPORT_DIR's report; prints
                     nothing when every test was skipped or no board ran
  fresh ARGS         gh_pr_comment.py's `fresh` and its arguments, asked of the API with $GH_TOKEN but no gh; a stale
                     run exits 4, not 1
  changed FILE       the note's line for the pull request's changed files, one per line in FILE, that the rig did not
                     run; prints nothing when there is none
"""
import argparse
import errno
import http.client
import json
import os
import re
import sys
import urllib.request
import zipfile
import zlib
from pathlib import Path
from tempfile import TemporaryDirectory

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
# a full Build run has 54 artifacts of up to 20 MB, 1754 files of 0.7 GB in all
MAX_ARCHIVE = 64 << 20   # bytes; bounds the zip directory, which zipfile holds in memory
MAX_ENTRIES = 10000
MAX_UNPACKED = 2 << 30   # bytes
BUILD_FILE = re.compile(r'cmake-build-[^/]+(/[^/]+){1,5}')   # its depth bounds the directories an entry creates
REFUSED = 3   # exit code
STALE = 4   # exit code; gh_pr_comment.py's 1 is a crash's too
UNTESTED = 'it has firmware for none of its tests'
HARNESS = re.compile(r'test/hil/(?!test/)|tools/change_impact\.py$|\.github/workflows/(build|pr_comment)\.yml$')


def unpack(src, tree):
    """Extract the zips under `src` into the dir `tree`, skipping what is no build's file; Refused past a limit."""
    fw = agentrc.load_file('skills/hil/scripts/fork_firmware.py')
    entries = size = 0
    for path in sorted(p for p in Path(src).rglob('*') if p.is_file()):
        if path.stat().st_size > MAX_ARCHIVE:
            raise fw.Refused(f'{path.name}: over the {MAX_ARCHIVE} bytes limit')
        try:
            with zipfile.ZipFile(path) as z:
                entries += len(z.infolist())
                if entries > MAX_ENTRIES:
                    raise fw.Refused(f'{path.name}: the artifacts pass the {MAX_ENTRIES} files limit')
                for info in z.infolist():
                    if not (BUILD_FILE.fullmatch(info.filename) and fw.safe_path(info.filename)):
                        continue
                    # zipfile bounds what one read inflates for these alone
                    if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
                        raise fw.Refused(f'{path.name}: compression method {info.compress_type}')
                    target = Path(tree) / info.filename
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with z.open(info) as packed, open(target, 'xb') as out:
                        while chunk := packed.read(1 << 20):
                            size += len(chunk)
                            if size > MAX_UNPACKED:
                                raise fw.Refused(f'{path.name}: the artifacts unpack past the {MAX_UNPACKED} bytes '
                                                 f'limit')
                            out.write(chunk)
        except fw.Refused:   # a ValueError itself
            raise
        # RuntimeError: encrypted; ValueError: a name that is no UTF-8, an offset out of range
        except (zipfile.BadZipFile, zlib.error, EOFError, RuntimeError, ValueError) as e:
            raise fw.Refused(f'{path.name}: {e}') from None
        except (FileExistsError, NotADirectoryError):
            raise fw.Refused(f'{path.name}: {info.filename} is there already') from None
        except OSError as e:
            if e.errno not in (errno.EINVAL, errno.ENAMETOOLONG):   # the archive's offset or name; else the rig's fault
                raise
            raise fw.Refused(f'{path.name}: {e.strerror}') from None


def example_files(fw, src, build, example, flasher) -> list:
    """The files of SRC that flashing `example` from `build` takes, [] when the fork did not build it."""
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
    names = {name for _, name in pairs or ()}   # admit_files checks each is a plain path under `here`
    why = hil_util.provider().flash_args_layout_problem(text, names)
    if not why and image not in names:
        why = f'flash_args does not place {image}'
    # esptool reads esptool.cfg, setup.cfg and tox.ini from the directory it flashes in
    if not why and (odd := sorted(n for n in names if not n.endswith('.bin'))):
        why = f'flash_args places {odd[0]}, no .bin image'
    if not why and not (isinstance(target, str) and re.fullmatch(r'esp32[a-z0-9]*', target)):
        why = f'config.env: IDF_TARGET {target!r}'
    if why:
        raise fw.Refused(f'{here}: {why}')
    return [f'{here}/{name}' for name in ('flash_args', 'config.env', *sorted(names))]


def admit(src, config, dest) -> tuple:
    """(boards with firmware copied to `dest`, {board: UNTESTED or why its firmware was refused}), in CONFIG's order."""
    fw = agentrc.load_file('skills/hil/scripts/fork_firmware.py')
    boards, refused = [], {}
    for entry in json.loads(Path(config).read_text(encoding='utf-8'))['boards']:
        board = hil_util.hil_boards().resolve(entry)
        try:
            builds = [f'cmake-build-{v["name"]}' for v in hil_report.board_variants(board)]
            flasher = board['flasher']['name'].lower()
            tests, park = ([f for b in builds for e in examples for f in example_files(fw, src, b, e, flasher)]
                           for examples in (change_impact.board_tests(board), [PARK]))
            if park and not tests:   # every test would skip, and the run pass
                refused[board['name']] = UNTESTED
                continue
            # hil_test.py's final park takes the first variant's
            if tests and not any(f.startswith(f'{builds[0]}/{PARK}/') for f in park):
                raise fw.Refused(f'{builds[0]} has no {PARK} to park the board with')
            fw.admit_files(src, dest, dict.fromkeys(tests + park))
        except fw.Refused as e:
            refused[board['name']] = str(e)
        else:
            if tests:
                boards.append(board['name'])
    return boards, refused


def tested(report) -> bool:
    return any(hil_report.cell_state(v) == 'pass' for row in report['rows']
               for v in hil_report._result_cells(row['cells']).values())


def github(path, paginate_key=None):
    """gh_pr_comment.py's `api` for a GET, over HTTPS: the rig hosts have no gh."""
    api_error = agentrc.load_file('skills/hil/scripts/gh_pr_comment.py').ApiError
    url, items = f'{os.environ.get("GITHUB_API_URL", "https://api.github.com")}/{path}', []
    try:
        while url:
            request = urllib.request.Request(url, headers={'Accept': 'application/vnd.github+json'})
            request.add_unredirected_header('Authorization', f'Bearer {os.environ["GH_TOKEN"]}')
            with urllib.request.urlopen(request, timeout=60) as reply:
                answer, link = json.load(reply), reply.headers.get('Link', '')
            if not paginate_key:
                return answer
            if not isinstance(answer[paginate_key], list):
                raise TypeError(f'{paginate_key} is no list')
            items += answer[paginate_key]
            more = re.search(r'<([^>]+)>; rel="next"', link)
            url = more and more[1]
    except (OSError, ValueError, KeyError, TypeError, http.client.HTTPException) as e:
        raise api_error(f'{path}: {type(e).__name__}: {e}') from None
    return items


def fresh(argv) -> int:
    rc = agentrc.load_file('skills/hil/scripts/gh_pr_comment.py').main(argv, api=github)
    return STALE if rc == 1 else rc


def literal(text) -> str:
    return agentrc.load_file('skills/hil/scripts/gh_pr_comment.py').literal(text)


def note(harness, refused) -> str:
    lines = [f'_Firmware of a fork, tested with the default branch\'s harness at {harness[:9]}; boards it has no '
             f'firmware for did not run._']
    lines += [f'- **{board}** not run, ' + (why if why == UNTESTED else f'its firmware was refused: {literal(why)}')
              for board, why in refused.items()]
    return '\n'.join(lines) + '\n'


def changed_line(paths) -> str:
    own = [p for p in paths if HARNESS.match(p)]
    if not own:
        return ''
    more = f' and {len(own) - 5} more' if len(own) > 5 else ''
    return f'⚠️ _Changed by this pull request but not run on the rig:_ {", ".join(map(literal, own[:5]))}{more}'


def main(argv=None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if argv[:1] == ['fresh']:
        return fresh(argv)
    parser = argparse.ArgumentParser(prog='hil_fork.py', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('admit')
    p.add_argument('src')
    p.add_argument('config')
    p = sub.add_parser('tested')
    p.add_argument('config')
    p = sub.add_parser('changed')
    p.add_argument('file')
    args = parser.parse_args(argv)
    if args.cmd == 'changed':
        line = changed_line(Path(args.file).read_text(encoding='utf-8').splitlines())
        print(line, end='\n' if line else '')
        return 0
    report_dir = Path(os.environ['HIL_REPORT_DIR'])
    if args.cmd == 'tested':
        if tested(json.loads((report_dir / hil_report.REPORT_JSON).read_text(encoding='utf-8'))):
            print(f'{Path(args.config).stem}=true')
        return 0
    dest = ROOT / 'cmake-build'
    if dest.exists():
        parser.error(f'{dest} exists: the admitted firmware must be all it holds')
    boards, refused = [], {}
    try:
        # beside SRC, on the runner's disk: /tmp may be in memory
        with TemporaryDirectory(dir=Path(args.src).parent) as tree:
            unpack(args.src, tree)
            boards, refused = admit(tree, args.config, dest)
        text, rc = note(change_impact.rev('HEAD', str(ROOT)), refused), REFUSED if refused and not boards else 0
    except agentrc.load_file('skills/hil/scripts/fork_firmware.py').Refused as e:
        text, rc = f'_No board ran, the firmware of the fork was refused:_ {literal(str(e))}\n', REFUSED
    report_dir.mkdir(parents=True, exist_ok=True)
    (report_dir / NOTE).write_text(text, encoding='utf-8')
    count = sum(why != UNTESTED for why in refused.values())
    if count and (outputs := os.environ.get('GITHUB_OUTPUT')):
        with open(outputs, 'a', encoding='utf-8') as f:
            f.write(f'{Path(args.config).stem}_refused={count}\n')
    print(' '.join(f'-b {b}' for b in boards))
    return rc


if __name__ == '__main__':
    sys.exit(main())
