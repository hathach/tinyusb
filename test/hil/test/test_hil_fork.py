#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# helper/hil_fork.py: what the rig takes from a fork's Build run, and the workflow jobs around it.
#   python3 test/hil/test/test_hil_fork.py
import contextlib
import io
import json
import os
import re
import shutil
import sys
import unittest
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

    def test_a_variant_it_cannot_park_refuses_the_board_alone(self):
        self.esp()
        why = 'no device/board_test to park the board with in cmake-build-'
        self.elf('elf-DMA')   # complete, but the final park is the first variant's
        self.assertEqual(self.admit(), (['esp'], {'elf': why + 'elf'}))
        self.elf()
        self.assertEqual(self.admit(), (['elf', 'esp'], {}))
        (self.src / 'cmake-build-elf-DMA/device/board_test/board_test.elf').unlink()
        self.assertEqual(self.admit(), (['esp'], {'elf': why + 'elf-DMA'}))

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
                 'target': (dict(target='esp32s3 --no-stub'), 'IDF_TARGET'),
                 'type': (dict(target=['esp32s3']), 'IDF_TARGET')}
        for name, (kw, why) in cases.items():
            with self.subTest(name):
                self.esp(**kw)
                boards, refused = self.admit()
                self.assertEqual(boards, [])
                self.assertIn(why, refused['esp'])

    def test_every_rig_board_has_a_firmware_suffix(self):
        boards = hil_fork.agentrc.load_file('skills/hil/scripts/hil_boards.py')
        for b in json.loads((HIL / 'tinyusb.json').read_text(encoding='utf-8'))['boards']:
            self.assertIn(boards.resolve(b)['flasher']['name'].lower(), hil_fork.hil_flash.FLASHER_SUFFIX, b['name'])

    def main(self, *argv, rc=0):
        out = io.StringIO()
        with mock.patch.object(hil_fork, 'ROOT', self.tmp / 'root'), contextlib.redirect_stdout(out), \
                mock.patch.object(hil_fork.subprocess, 'run', return_value=mock.Mock(stdout='0123456789abcdef\n')), \
                mock.patch.dict(os.environ, {'HIL_REPORT_DIR': str(self.tmp / 'report')}):
            self.assertEqual(hil_fork.main(list(argv)), rc)
        return out.getvalue()

    def test_the_command_prints_the_boards_and_writes_the_note(self):
        self.elf()
        self.esp(target='`@x`\n|')
        self.assertEqual(self.main('admit', str(self.src), str(self.config)), '-b elf\n')
        note = (self.tmp / 'report' / hil_fork.NOTE).read_text(encoding='utf-8')
        self.assertIn('harness at 012345678;', note)
        self.assertRegex(note, r'\n- \*\*esp\*\* not run, its firmware was refused: `[^`\n]+`\n$')
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            self.main('admit', str(self.src), str(self.config))   # cmake-build/ is there already

    def test_nothing_built_prints_no_board(self):
        self.assertEqual(self.main('admit', str(self.src), str(self.config)), '\n')

    def test_names_the_changed_harness_files(self):
        listed = self.tmp / 'changed'
        listed.write_text('src/tusb.c\ntest/hil/test/test_hil_args.py\ndocs/test/hil/x\n')
        self.assertEqual(self.main('changed', str(listed)), '')
        listed.write_text('test/hil/hil_test.py\ntest/hil/a`b.py\n.github/workflows/build.yml\n' +
                          ''.join(f'test/hil/{i}.py\n' for i in range(4)))
        line = self.main('changed', str(listed))
        self.assertIn('`test/hil/hil_test.py`, `test/hil/a?b.py`, `.github/workflows/build.yml`', line)
        self.assertTrue(line.endswith(' and 2 more\n'), line)


class Workflows(unittest.TestCase):
    """A fork's code never gets a self-hosted runner; its firmware gets one only under the default branch."""

    def jobs(self, name):
        try:
            import yaml
        except ImportError:
            self.skipTest('PyYAML is not installed')
        return yaml.safe_load((REPO / '.github/workflows' / name).read_text(encoding='utf-8'))['jobs']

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
        checkout = [s for s in job['steps'] if 'checkout' in s.get('uses', '')]
        self.assertEqual([s['with'] for s in checkout], [{'persist-credentials': False}], 'no ref, no repository')
        download = next(s for s in job['steps'] if 'download-artifact' in s.get('uses', ''))
        self.assertTrue(download['with']['path'].startswith('${{ runner.temp }}/'), 'outside the checkout')
        for step in job['steps']:
            for expr in re.findall(r'\$\{\{(.*?)\}\}', step.get('run', '')):
                self.assertEqual(expr.strip(), 'github.workspace', 'nothing of the fork in a script')

    def test_a_forks_report_comes_from_this_run(self):
        job = self.jobs('pr_comment.yml')['hil-comment']
        self.assertEqual(job['env']['HIL_RUN_ID'], "${{ needs.pr_number.outputs.fork == 'true' && github.run_id || "
                                                   'github.event.workflow_run.id }}')
        steps = {s.get('name'): s for s in job['steps']}
        self.assertEqual(steps['Download HIL reports']['with']['run-id'], '${{ env.HIL_RUN_ID }}')
        for name in ('Download SystemView captures', "Check the run is still the PR's latest"):
            self.assertEqual(steps[name]['if'], "env.FORK != 'true'")


if __name__ == '__main__':
    unittest.main()
