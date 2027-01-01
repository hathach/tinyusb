#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# helper/hil_fork.py: what the rig takes from a fork's Build run, and the workflow jobs around it.
#   python3 test/hil/test/test_hil_fork.py
import contextlib
import errno
import http.server
import io
import json
import os
import re
import shutil
import struct
import sys
import threading
import unittest
import warnings
import zipfile
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import mock

HIL = Path(__file__).resolve().parents[1]
REPO = HIL.parents[1]
sys.path.insert(0, str(HIL))
from helper import hil_fork  # noqa: E402

ELF_BOARD = {'name': 'elf', 'flasher': {'name': 'openocd'}, 'tests': {'only': ['device/cdc_msc', 'host/device_info']},
             'variant': [{'name': 'elf'}, {'name': 'elf-DMA'}]}
ESP_BOARD = {'name': 'esp', 'flasher': {'name': 'esptool'}, 'tests': {'only': ['device/mtp']}}
FLASH_ARGS = ('--flash_mode dio --flash_freq 80m --flash_size 4MB\n0x0 bootloader/bootloader.bin\n0x10000 {}.bin\n'
              '0x8000 partition_table/partition-table.bin\n')


class Admit(unittest.TestCase):
    def setUp(self):
        td = TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.tmp = Path(td.name)
        self.src, self.dest = self.tmp / 'src', self.tmp / 'dest'
        self.src.mkdir()
        self.config = self.tmp / 'rig.json'
        self.config.write_text(json.dumps({'boards': [ELF_BOARD, ESP_BOARD]}))
        boards = mock.patch.object(hil_fork.hil_util, 'hil_boards', return_value=mock.Mock(resolve=lambda b: b))
        boards.start()
        self.addCleanup(boards.stop)

    def put(self, rel, data='x'):
        path = self.src / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(data)

    def elf(self, build='elf', examples=('device/cdc_msc', 'device/board_test')):
        for e in examples:
            self.put(f'cmake-build-{build}/{e}/{Path(e).name}.elf')

    def esp(self, examples=('device/mtp', 'device/board_test'), flash_args=FLASH_ARGS, target='esp32s3'):
        for e in examples:
            d, name = f'cmake-build-esp/{e}', Path(e).name
            for f in (f'{name}.bin', 'bootloader/bootloader.bin', 'partition_table/partition-table.bin'):
                self.put(f'{d}/{f}')
            self.put(f'{d}/flash_args', flash_args.format(name))
            self.put(f'{d}/config.env', json.dumps({'COMPONENT_KCONFIGS': 'k' * 12000, 'IDF_TARGET': target}))

    def admit(self):
        shutil.rmtree(self.dest, ignore_errors=True)
        return hil_fork.admit(self.src, self.config, self.dest)

    def copied(self):
        return sorted(p.relative_to(self.dest).as_posix() for p in self.dest.rglob('*') if p.is_file())

    def test_copies_only_what_the_harness_flashes(self):
        self.elf()
        self.esp()
        for stray in ('hil_test.py', 'cmake-build-elf/device/cdc_msc/cdc_msc.bin', 'cmake-build-other/device/a/a.elf',
                      'cmake-build-elf/device/unknown/unknown.elf', 'cmake-build-elf/device/cdc_msc/run.py',
                      'cmake-build-esp/device/mtp/mtp.elf'):
            self.put(stray)
        self.assertEqual(self.admit(), (['elf', 'esp'], {}))
        esp = [f'cmake-build-esp/device/{e}/{f}' for e in ('board_test', 'mtp')
               for f in ('bootloader/bootloader.bin', 'config.env', 'flash_args', f'{e}.bin',
                         'partition_table/partition-table.bin')]
        self.assertEqual(self.copied(), sorted([
            'cmake-build-elf/device/board_test/board_test.elf', 'cmake-build-elf/device/cdc_msc/cdc_msc.elf', *esp]))

    def test_a_board_without_firmware_does_not_run(self):
        self.esp()
        self.assertEqual(self.admit(), (['esp'], {}))

    def test_a_board_it_cannot_park_refuses_the_board_alone(self):
        self.esp()
        self.elf('elf-DMA')   # complete, but the final park is the first variant's
        self.assertEqual(self.admit(),
                         (['esp'], {'elf': 'cmake-build-elf has no device/board_test to park the board with'}))
        self.elf()
        self.assertEqual(self.admit(), (['elf', 'esp'], {}))

    def test_a_board_with_its_park_image_alone_does_not_run(self):
        for b in ('elf', 'elf-DMA'):
            self.elf(b, [hil_fork.PARK])
        self.assertEqual(self.main('admit', str(self.zips()), str(self.config), rc=hil_fork.REFUSED), '\n')
        self.assertFalse((self.tmp / 'root').exists(), 'nothing copied')
        note = (self.tmp / 'report' / hil_fork.NOTE).read_text(encoding='utf-8')
        self.assertIn(f'\n- **elf** not run, {hil_fork.UNTESTED}\n', note)
        self.assertNotIn('refused', note)

    def test_a_board_with_its_park_image_alone_leaves_the_others(self):
        self.elf(examples=[hil_fork.PARK])
        self.esp()
        self.assertEqual(self.main('admit', str(self.zips()), str(self.config)), '-b esp\n')
        self.assertEqual([p.name for p in (self.tmp / 'root/cmake-build').iterdir()], ['cmake-build-esp'])

    def test_a_test_image_of_any_variant_is_enough(self):
        self.elf(examples=[hil_fork.PARK])
        self.elf('elf-DMA', ['device/cdc_msc'])
        self.assertEqual(self.admit(), (['elf'], {}))
        self.assertEqual(self.copied(), ['cmake-build-elf-DMA/device/cdc_msc/cdc_msc.elf',
                                         'cmake-build-elf/device/board_test/board_test.elf'])

    @unittest.skipIf(os.name == 'nt', 'needs symlinks')
    def test_refuses_a_link(self):
        self.elf()
        secret = self.tmp / 'secret'
        secret.write_text('s')
        image = self.src / 'cmake-build-elf/device/cdc_msc/cdc_msc.elf'
        for target in (secret, self.tmp / 'missing'):
            with self.subTest(target=target.name):
                image.unlink()
                image.symlink_to(target)
                boards, refused = self.admit()
                self.assertEqual(boards, [])
                self.assertIn('through a link', refused['elf'])

    def test_refuses_esp_inputs_that_say_more_than_an_image_layout(self):
        cases = {'option': (dict(flash_args='--port /dev/ttyUSB0\n' + FLASH_ARGS), 'option --port'),
                 'path': (dict(flash_args='0x0 ../../../x.bin\n0x10000 {}.bin\n'), 'not a plain relative path'),
                 'app': (dict(flash_args='0x0 bootloader/bootloader.bin\n'), 'does not place mtp.bin'),
                 'size': (dict(flash_args=FLASH_ARGS + ' ' * 5000), 'limit'),
                 'missing': (dict(flash_args=FLASH_ARGS + '0x20000 gone.bin\n'), 'No such file'),
                 **{n: (dict(flash_args=FLASH_ARGS + f'0x20000 {n}\n'), f'places {n}, no .bin image')
                    for n in ('esptool.cfg', 'setup.cfg', 'tox.ini')},
                 'target': (dict(target='esp32s3 --no-stub'), 'IDF_TARGET'),
                 'type': (dict(target=['esp32s3']), 'IDF_TARGET')}
        for name, (kw, why) in cases.items():
            with self.subTest(name):
                self.esp(**kw)
                for e in ('mtp', 'board_test'):   # there to copy: refused for its name alone
                    self.put(f'cmake-build-esp/device/{e}/{name}')
                boards, refused = self.admit()
                self.assertEqual(boards, [])
                self.assertIn(why, refused['esp'])

    def zips(self):
        """The files of self.src as download-artifact leaves them: a zip per build, each in a directory of its name."""
        got = self.tmp / 'fork-firmware'
        for build in self.src.iterdir():
            name = f'binaries-{build.name}'
            (got / name).mkdir(parents=True)
            with zipfile.ZipFile(got / name / f'{name}.zip', 'w', zipfile.ZIP_DEFLATED) as z:
                for p in build.rglob('*'):
                    z.write(p, p.relative_to(self.src))
        return got

    def unpack(self, *entries, method=zipfile.ZIP_DEFLATED, craft=bytes, **limits):
        """unpack() one archive of `entries`, (name or ZipInfo, data) each, its bytes passed through `craft`; the files
        it left."""
        got, tree = self.tmp / 'got', self.tmp / 'in' / 'tree'
        for d in (got, tree.parent):
            shutil.rmtree(d, ignore_errors=True)
        got.mkdir()
        tree.mkdir(parents=True)
        with warnings.catch_warnings(), zipfile.ZipFile(got / 'a.zip', 'w', method) as z:
            warnings.simplefilter('ignore')   # a duplicate name
            for name, data in entries:
                z.writestr(name, data, compress_type=method)
        (got / 'a.zip').write_bytes(craft((got / 'a.zip').read_bytes()))
        with mock.patch.dict(vars(hil_fork), limits):
            hil_fork.unpack(got, tree)
        return sorted(p.relative_to(tree.parent).as_posix() for p in tree.parent.rglob('*') if not p.is_dir())

    def test_unpacks_only_build_files_inside_the_tree(self):
        link = zipfile.ZipInfo('cmake-build-a/device/x/link')
        link.external_attr = 0o120777 << 16
        self.assertEqual(self.unpack(('cmake-build-a/device/x/x.elf', 'x'), ('cmake-build-a/device/../../../../x', 'x'),
                                     ('cmake-build-a/../../x', 'x'), ('/cmake-build-a/x', 'x'), ('../x', 'x'),
                                     ('cmake-build-a/1/2/3/4/5/6', 'x'), ('hw/mcu/x.ld', 'x'), ('cmake-build-a/d/', ''),
                                     (link, '/etc/passwd')),
                         ['tree/cmake-build-a/device/x/link', 'tree/cmake-build-a/device/x/x.elf'])
        self.assertFalse((self.tmp / 'in/tree/cmake-build-a/device/x/link').is_symlink())

    def test_refuses_archives_past_a_limit(self):
        files = [(f'cmake-build-a/device/x/{i}.elf', bytes(1 << 20)) for i in range(4)]
        self.assertEqual(len(self.unpack(*files, MAX_UNPACKED=4 << 20, MAX_ENTRIES=4)), 4)
        for why, kw in {'unpack past': dict(MAX_UNPACKED=(4 << 20) - 1), 'files limit': dict(MAX_ENTRIES=3),
                        'a.zip: over the 1000 bytes limit': dict(MAX_ARCHIVE=1000),
                        'compression method 12': dict(method=zipfile.ZIP_BZIP2)}.items():
            with self.subTest(why), self.assertRaisesRegex(ValueError, why):
                self.unpack(*files, **kw)
        with self.assertRaisesRegex(ValueError, 'there already'):
            self.unpack(files[0], files[0])
        with self.assertRaisesRegex(ValueError, 'there already'):
            self.unpack(files[0], (files[0][0] + '/x', 'x'))

    @unittest.skipIf(os.name == 'nt', 'POSIX errnos')
    def test_refuses_crafted_archives(self):
        def both_names(b):
            return b.replace('é'.encode(), b'\xffx')   # zipfile flags the name UTF-8

        def local_name(b):
            at = b.index(b'PK\1\2')
            return both_names(b[:at]) + b[at:].replace('é'.encode(), b'xx')

        def offset64(value):
            """The local header's offset, in the central directory's zip64 field."""
            def craft(b):
                at = b.index(b'PK\1\2') + 42
                return b[:at] + b'\xff' * 4 + b[at + 4:].replace(b'OFFSET64', struct.pack('<Q', value))
            return craft

        def shifted(b):
            """The central directory said to start a byte late, which puts the local header at -1."""
            at = b.rindex(b'PK\5\6') + 16
            return b[:at] + struct.pack('<L', struct.unpack_from('<L', b, at)[0] + 1) + b[at + 4:]

        offset = zipfile.ZipInfo('cmake-build-a/x')
        offset.extra = struct.pack('<HH', 1, 8) + b'OFFSET64'
        for case, name, craft, why in (
                ('central name', 'cmake-build-a/é', both_names, "can't decode byte 0xff"),
                ('local name', 'cmake-build-a/é', local_name, "can't decode byte 0xff"),
                ('offset 2^64-1', offset, offset64((1 << 64) - 1), ''),
                ('offset 2^63-1', offset, offset64((1 << 63) - 1), 'Invalid argument'),
                ('offset -1', 'cmake-build-a/x', shifted, ''),
                ('file name', 'cmake-build-a/' + 'x' * 300, bytes, 'File name too long'),
                ('directory name', 'cmake-build-a/' + 'x' * 300 + '/x', bytes, 'File name too long')):
            with self.subTest(case):
                with self.assertRaisesRegex(Exception, f'^a.zip: .*{why}') as raised:
                    self.unpack((name, 'x'), craft=craft)
                self.assertEqual(type(raised.exception).__name__, 'Refused')

    def test_a_full_or_broken_disk_is_no_refusal(self):
        for code in (errno.ENOSPC, errno.EIO):
            with self.subTest(errno.errorcode[code]), self.assertRaises(OSError) as raised, \
                    mock.patch.object(hil_fork, 'open', side_effect=OSError(code, 'x'), create=True):
                self.unpack(('cmake-build-a/x', 'x'))
            self.assertEqual(raised.exception.errno, code)

    def test_refused_archives_run_no_board_and_the_note_says_why(self):
        self.elf()
        got = self.zips()
        with mock.patch.object(hil_fork, 'MAX_UNPACKED', 1):
            self.assertEqual(self.main('admit', str(got), str(self.config), rc=hil_fork.REFUSED), '\n')
        note = (self.tmp / 'report' / hil_fork.NOTE).read_text(encoding='utf-8')
        self.assertIn('unpack past the 1 bytes limit', note)
        (got / 'binaries-x.zip').write_text('no zip')
        self.main('admit', str(got), str(self.config), rc=hil_fork.REFUSED)
        self.assertEqual(sorted(p.name for p in self.tmp.iterdir()), ['fork-firmware', 'report', 'rig.json', 'src'],
                         'no board\'s file, no unpacked tree left')

    def test_every_board_refused_is_a_refusal(self):
        self.elf('elf-DMA', ['device/cdc_msc'])
        self.assertEqual(self.main('admit', str(self.zips()), str(self.config), rc=hil_fork.REFUSED), '\n')
        self.assertIn('**elf** not run, its firmware was refused',
                      (self.tmp / 'report' / hil_fork.NOTE).read_text(encoding='utf-8'))

    def main(self, *argv, rc=0):
        out = io.StringIO()
        with mock.patch.object(hil_fork, 'ROOT', self.tmp / 'root'), contextlib.redirect_stdout(out), \
                mock.patch.object(hil_fork.change_impact, 'rev', return_value='0123456789abcdef'), \
                mock.patch.dict(os.environ, {'HIL_REPORT_DIR': str(self.tmp / 'report'),
                                             'GITHUB_OUTPUT': str(self.tmp / 'out')}):
            self.assertEqual(hil_fork.main(list(argv)), rc)
        return out.getvalue()

    def test_the_command_prints_the_boards_and_writes_the_note(self):
        self.elf()
        self.esp(target='`@x`\n|')
        got = str(self.zips())
        self.assertEqual(self.main('admit', got, str(self.config)), '-b elf\n')
        note = (self.tmp / 'report' / hil_fork.NOTE).read_text(encoding='utf-8')
        self.assertIn('harness at 012345678;', note)
        self.assertRegex(note, r'\n- \*\*esp\*\* not run, its firmware was refused: `+[^\n]+`+\n$')
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            self.main('admit', got, str(self.config))   # cmake-build/ is there already

    def test_only_refused_firmware_is_counted_for_the_status(self):
        def outputs():
            out = self.tmp / 'out'
            text = out.read_text() if out.exists() else ''
            out.unlink(missing_ok=True)
            for d in ('root', 'fork-firmware'):
                shutil.rmtree(self.tmp / d)
            return text

        self.elf()
        self.esp(flash_args='bad')
        self.main('admit', str(self.zips()), str(self.config))
        self.assertEqual(outputs(), 'rig_refused=1\n')
        self.esp()
        self.main('admit', str(self.zips()), str(self.config))
        self.assertEqual(outputs(), '', 'every board admitted')
        (self.src / 'cmake-build-elf/device/cdc_msc/cdc_msc.elf').unlink()
        self.assertEqual(self.main('admit', str(self.zips()), str(self.config)), '-b esp\n')
        self.assertEqual(outputs(), '', 'a board with no test built was refused nothing')

    def test_nothing_built_prints_no_board(self):
        self.assertEqual(self.main('admit', str(self.src), str(self.config)), '\n')

    def test_only_a_passed_test_counts_as_tested(self):
        report = self.tmp / 'report'
        report.mkdir()
        skipped = {'device/hid_composite_freertos': 'skip', 'device/mtp': '⚪ board wedged'}
        for rows, want in (([], ''), ([{}], ''), ([skipped, skipped], ''),
                           ([{**skipped, hil_fork.hil_report.PREVIOUS_CLEANUP_CELL: 'a notice'}], ''),
                           ([skipped, {**skipped, 'device/cdc_msc': 'pass'}], 'rig=true\n'),
                           ([{'device/cdc_msc_throughput': '480.0 MBps'}], 'rig=true\n')):
            with self.subTest(rows):
                (report / 'hil_report.json').write_text(json.dumps(
                    {'rows': [{'board': f'b{i}', 'cells': cells} for i, cells in enumerate(rows)]}))
                self.assertEqual(self.main('tested', str(self.config)), want)
        (report / 'hil_report.json').unlink()
        with self.assertRaises(FileNotFoundError):   # no report is no "every test skipped"
            self.main('tested', str(self.config))

    def test_names_the_changed_harness_files(self):
        listed = self.tmp / 'changed'
        listed.write_text('src/tusb.c\ntest/hil/test/test_hil_args.py\ndocs/test/hil/x\n')
        self.assertEqual(self.main('changed', str(listed)), '')
        listed.write_text('test/hil/hil_test.py\ntest/hil/a`b.py\n.github/workflows/build.yml\n' +
                          ''.join(f'test/hil/{i}.py\n' for i in range(4)))
        line = self.main('changed', str(listed))
        self.assertIn('`test/hil/hil_test.py`, ``test/hil/a`b.py``, `.github/workflows/build.yml`', line)
        self.assertTrue(line.endswith(' and 2 more\n'), line)


class Fresh(unittest.TestCase):
    """`fresh` against a local API: the rig hosts have no gh."""
    ARGS = ('fresh', '--repo', 'o/r', '--pr', '7', '--run-id', '42', '--attempt', '1', '--head-sha', 'abc1234',
            '--workflow', 'build.yml')

    def setUp(self):
        test = self
        self.asked = []
        head = {'sha': 'abc1234', 'ref': 'b', 'repo': {'full_name': 'f/r'}}
        self.head = head
        self.runs = [[self.run_of(41, 1)], [self.run_of(42, 2)]]   # a page each
        self.attempt = 1

        class Api(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                test.asked.append((self.path, self.headers['Authorization']))
                path, _, query = self.path.partition('?')
                page = 1 if query.endswith('&page=2') else 0
                body = {'/repos/o/r/pulls/7': {'head': head},
                        '/repos/o/r/actions/workflows/build.yml/runs': {'workflow_runs': test.runs[page]},
                        '/repos/o/r/actions/runs/42': {'run_attempt': test.attempt}}.get(path)
                self.send_response(200 if body else 403)
                if path.endswith('/runs') and page == 0:
                    self.send_header('Link', f'<{test.url}{self.path}&page=2>; rel="next", <{test.url}/x>; rel="last"')
                self.end_headers()
                self.wfile.write(json.dumps(body).encode())

            def log_message(self, *_):
                pass

        server = http.server.HTTPServer(('127.0.0.1', 0), Api)
        self.url = f'http://127.0.0.1:{server.server_port}'
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True).start()

    @staticmethod
    def run_of(run_id, number):
        return {'id': run_id, 'run_number': number, 'head_branch': 'b', 'head_repository': {'full_name': 'f/r'}}

    def fresh(self, **env):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out), mock.patch.dict(
                os.environ, {'GITHUB_API_URL': self.url, 'GH_TOKEN': 'tok', 'no_proxy': '*', **env}):
            return hil_fork.main(list(self.ARGS)), out.getvalue()

    def test_the_latest_run_is_fresh(self):
        self.assertEqual(self.fresh(), (0, 'current\n'))
        self.assertEqual({auth for _, auth in self.asked}, {'Bearer tok'})
        self.assertTrue(any(path.endswith('&page=2') for path, _ in self.asked), 'every page is read')

    def test_a_superseded_run_is_stale(self):
        self.runs[0] = [self.run_of(43, 3)]
        rc, text = self.fresh()
        self.assertEqual((rc, text), (hil_fork.STALE, 'stale: run 43 is newer than run 42 for abc1234\n'))
        self.runs[0], self.attempt = [], 2
        self.assertEqual(self.fresh()[0], hil_fork.STALE)
        self.head['sha'] = 'def5678'
        rc, text = self.fresh()
        self.assertEqual(rc, hil_fork.STALE)
        self.assertIn('PR #7 head moved to def5678', text)

    def test_an_api_that_cannot_tell_is_neither(self):
        self.assertNotIn(hil_fork.STALE, (0, 1, 2), 'a crash exits 1')
        self.runs = [{'x': 1}, []]
        self.assertEqual(self.fresh()[0], 2)
        for url in (f'{self.url}/refused', 'http://127.0.0.1:1'):
            with self.subTest(url):
                rc, text = self.fresh(GITHUB_API_URL=url)
                self.assertEqual(rc, 2)
                self.assertRegex(text, '^unknown: ')


class Workflows(unittest.TestCase):
    """A fork's code never gets a self-hosted runner; its firmware gets one only under the default branch."""

    def workflow(self, name):
        try:
            import yaml
        except ImportError:
            self.skipTest('PyYAML is not installed')
        return yaml.safe_load((REPO / '.github/workflows' / name).read_text(encoding='utf-8'))

    def jobs(self, name):
        return self.workflow(name)['jobs']

    def test_no_fork_reaches_a_rig_in_build(self):
        guards = ("github.event_name != 'pull_request' || "
                  'github.event.pull_request.head.repo.full_name == github.repository',
                  "!(github.event_name == 'pull_request' && github.event.pull_request.head.repo.fork == true)")
        rigs = {n: j for n, j in self.jobs('build.yml').items()
                if 'self-hosted' in str(j.get('runs-on')) or 'self-hosted' in str(j.get('strategy'))}
        self.assertEqual(sorted(rigs), ['hil-hfp-iar', 'hil-tinyusb', 'hil-tinyusb-esp'])
        for name, job in rigs.items():
            self.assertTrue(any(g in job['if'] for g in guards), name)

    def test_the_fork_job_runs_the_default_branch_alone(self):
        job = self.jobs('pr_comment.yml')['hil-fork']
        self.assertIn("needs.pr_number.outputs.fork == 'true'", job['if'])
        self.assertEqual(job['permissions'], {'contents': 'read', 'actions': 'read'})
        # a leg per rig of build.yml's hil-tinyusb, on that rig's runner
        rigs, legs = ({leg['display']: leg['runner'] for leg in j['strategy']['matrix']['include']}
                      for j in (self.jobs('build.yml')['hil-tinyusb'], job))
        self.assertEqual(legs, rigs)
        self.assertIs(job['strategy']['fail-fast'], False)
        checkout = [s for s in job['steps'] if 'checkout' in s.get('uses', '')]
        self.assertEqual([s['with'] for s in checkout], [{'persist-credentials': False}], 'no ref, no repository')
        download = next(s for s in job['steps'] if 'download-artifact' in s.get('uses', ''))
        self.assertTrue(download['with']['path'].startswith('${{ runner.temp }}/'), 'outside the checkout')
        # v5 and v6 extract `a/../../../x` outside `path`; hil_fork.py unpacks within its limits
        self.assertEqual(download['uses'], 'actions/download-artifact@v8')
        self.assertIs(download['with']['skip-decompress'], True)
        # the artifacts the hosted job sized, never another listing
        self.assertEqual(download['with']['artifact-ids'], '${{ needs.pr_number.outputs.fork_artifacts }}')
        self.assertFalse({'name', 'pattern'} & set(download['with']))
        for step in job['steps']:
            for expr in re.findall(r'\$\{\{(.*?)\}\}', step.get('run', '')):
                self.assertEqual(expr.strip(), 'github.workspace', 'nothing of the fork in a script')

    def test_every_rig_job_ends_a_cancelled_run_alike(self):
        """The runner signals the step's own process alone: hil_test.py must be it, end its report inside the runner's
        kill window, and leave its boards' cleanup to the next step."""
        waits = {}
        for name in ('build.yml', 'pr_comment.yml'):
            flow = self.workflow(name)
            for job_name, job in flow['jobs'].items():
                if 'self-hosted' not in str(job.get('runs-on')) + str(job.get('strategy')):
                    continue
                with self.subTest(job_name):
                    self.assertEqual({**flow.get('env', {}), **job.get('env', {})}.get('HIL_STOP_GRACE_S'), '5')
                    i, = (i for i, s in enumerate(job['steps']) if 'python3 test/hil/hil_test.py' in s.get('run', ''))
                    self.assertTrue(job['steps'][i]['run'].splitlines()[-1]
                                    .startswith('exec python3 test/hil/hil_test.py '))
                    waits[job_name] = job['steps'][i + 1]
        self.assertEqual(sorted(waits), ['hil-fork', 'hil-hfp-iar', 'hil-tinyusb', 'hil-tinyusb-esp'])
        for job_name, step in waits.items():
            self.assertEqual(step, waits['hil-tinyusb'], job_name)
        self.assertEqual((step['if'], step['timeout-minutes'], step['run']),
                         ('always()', 3, 'python3 test/hil/helper/wait_job_processes.py --timeout 120'))

    def test_hosted_jobs_alone_set_the_status_of_the_forks_commit(self):
        jobs = self.jobs('pr_comment.yml')
        writers = {n: j for n, j in jobs.items() if 'statuses' in (j.get('permissions') or {})}
        self.assertEqual(sorted(writers), ['hil-fork-pending', 'hil-fork-status'])
        for name, job in writers.items():
            self.assertEqual((job['runs-on'], job['permissions']), ('ubuntu-latest', {'statuses': 'write'}), name)
            step, = job['steps']
            self.assertEqual(step['env']['HEAD_SHA'], '${{ github.event.workflow_run.head_sha }}')
            self.assertNotIn('${{', step['run'])
            # one group for both: no other writer between a check for a newer run and its post
            self.assertEqual(job['concurrency'],
                             {'group': 'hil-fork-status-${{ github.event.workflow_run.head_sha }}',
                              'cancel-in-progress': False, 'queue': 'max'}, name)
        self.assertNotIn('concurrency', jobs['hil-fork'])
        final = jobs['hil-fork-status']
        self.assertEqual(sorted(final['needs']), ['hil-fork', 'hil-fork-pending', 'pr_number'])
        self.assertEqual(final['if'], "always() && needs.hil-fork-pending.result != 'skipped'")
        self.assertEqual(final['steps'][0]['env']['RIG_RESULT'], '${{ needs.hil-fork.result }}')
        # an output per rig, named as its leg's steps write it, and every one read
        rigs = [Path(leg['display']).stem for leg in jobs['hil-fork']['strategy']['matrix']['include']]
        self.assertEqual(jobs['hil-fork']['outputs'],
                         {**{r: f'${{{{ steps.tested.outputs.{r} }}}}' for r in rigs},
                          **{f'{r}_refused': f'${{{{ steps.test.outputs.{r}_refused }}}}' for r in rigs},
                          'stale': '${{ steps.fresh.outputs.stale }}'})
        env = final['steps'][0]['env']
        self.assertEqual({k: v for k, v in env.items() if k == 'STALE' or k.endswith('_REFUSED')},
                         {'STALE': '${{ needs.hil-fork.outputs.stale }}',
                          **{f'{r.upper()}_REFUSED': f'${{{{ needs.hil-fork.outputs.{r}_refused }}}}' for r in rigs}})
        self.assertEqual(final['steps'][0]['env']['TESTED'],
                         '${{ ' + ' || '.join(f'needs.hil-fork.outputs.{r}' for r in rigs) + ' }}')
        steps = {s.get('id'): s for s in jobs['hil-fork']['steps']}
        self.assertIn('hil_test.py', steps['test']['run'])
        self.assertIn('hil_fork.py tested ', steps['tested']['run'])

    def test_a_superseded_run_takes_nothing_and_still_reports(self):
        steps = self.jobs('pr_comment.yml')['hil-fork']['steps']
        i, = (i for i, s in enumerate(steps) if s.get('id') == 'fresh')
        self.assertEqual(steps[i - 1]['name'], 'Get agentrc')
        # before the download: a Build re-run replaces the artifacts, whose loss would read as a rig failure
        self.assertEqual([(s['name'], s.get('if')) for s in steps[i + 1:]],
                         [(name, "steps.fresh.outputs.stale != 'true'") for name in (
                             "Download the fork's firmware", 'Check every sized artifact downloaded',
                             'Test on actual hardware')] +
                         [('Wait for stopped HIL boards', 'always()'), ('Check a test passed', None),
                          ('Prepare HIL report', 'always()'), ('Upload HIL report', 'always()')])
        self.assertIn('GH_TOKEN', steps[i]['env'])
        self.assertNotIn('GH_TOKEN', steps[i + 3].get('env', {}), 'the harness holds no token')

    def test_a_forks_report_comes_from_this_run(self):
        job = self.jobs('pr_comment.yml')['hil-comment']
        self.assertEqual(job['env']['HIL_RUN_ID'], "${{ needs.pr_number.outputs.fork == 'true' && github.run_id || "
                                                   'github.event.workflow_run.id }}')
        steps = {s.get('name'): s for s in job['steps']}
        self.assertEqual(steps['Download HIL reports']['with']['run-id'], '${{ env.HIL_RUN_ID }}')
        for name in ('Download SystemView captures', "Check the run is still the PR's latest"):
            self.assertEqual(steps[name]['if'], "env.FORK != 'true'")

    def test_the_comment_expects_every_fork_rig(self):
        jobs = self.jobs('pr_comment.yml')
        combine, = (s for s in jobs['hil-comment']['steps'] if s.get('id') == 'combine')
        expected, = re.findall(r'for rig in (.+); do', combine['run'])
        self.assertEqual(expected.split(),
                         [leg['display'] for leg in jobs['hil-fork']['strategy']['matrix']['include']])


if __name__ == '__main__':
    unittest.main()
