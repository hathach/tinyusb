#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# hil_flash's board-shaped adapters over agentrc's flash provider (the agentrc helper/agentrc.py
# selects, hil_util.provider()), and the rosters checked by the provider's rules. The provider's own
# commands, scripts, retries and refusals are agentrc's tests (tests/test_hil_flash.py); these
# pin what tinyusb hands it (routing, bounds, runner and its own settings) and that a missing,
# unfetched or incomplete provider is refused before any tool runs. Run directly:
#   python3 test/hil/test/test_hil_flash.py
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import types
import unittest
from pathlib import Path
from unittest import mock

HIL_DIR = Path(__file__).resolve().parents[1]
REPO = str(HIL_DIR.parents[1])
sys.path.insert(0, str(HIL_DIR))
sys.path.insert(0, os.path.join(REPO, 'tools'))
if sys.platform == 'win32':
    raise unittest.SkipTest("agentrc's flash provider imports hil_process (fcntl, process groups): POSIX only")

import change_impact  # noqa: E402
import hil_flash  # noqa: E402
import wch_uart_flash  # noqa: E402
from helper import agentrc, hil_util, usb_observe  # noqa: E402
from test_change_impact import flasher_names, roster_flashers  # noqa: E402

PROVIDER_FILES = ('skills/hil/scripts/hil_flash.py', *hil_util.provider().FILES)   # hil_flash and its by-path closure
BOARDS = {
    'jlink': {'name': 'jlink', 'uid': 'S1', 'args': '-device x'},
    'stlink': {'name': 'stlink', 'uid': 'S1'},
    'openocd': {'name': 'openocd', 'uid': 'S1', 'vid_pid': '0x2e8a 0x000c',
                'args': '-f interface/cmsis-dap.cfg -f target/rp2040.cfg'},
    'lm4flash': {'name': 'lm4flash', 'uid': 'S1', 'args': ''},
    'pyocd': {'name': 'pyocd', 'uid': 'S1', 'vid_pid': '0x1fc9 0x0090', 'args': '-t lpc55s28'},
    'esptool': {'name': 'esptool', 'uid': 'S1', 'args': '--baud 921600'},
    'openocd_esp': {'name': 'openocd_esp', 'uid': '30:ED:A0:00:00:01', 'args': '-f board/esp32p4-builtin.cfg'},
    'wch_uart_loader': {'name': 'wch_uart_loader', 'uid': 'E8E68F066EEE', 'args': ''},
}


# the provider's refusals, pending record and receipt kinds, which a fake openocd_esp keeps real
OPENOCD_ESP_API = ('refusal', 'admit', 'is_ftdi', 'admit_read', 'pending', 'pending_refusal',
                   'pending_entries', 'receipt_kind', 'describe', 'latch', 'CLEANUP_TIMEOUT')


def fake_openocd_esp(case, lock_dir, **operations):
    """hil_util.openocd_esp() stand-in for `case`: the real provider's OPENOCD_ESP_API with its pending
    records in `lock_dir`, and `operations` (flash, reset, read_security...) in place of its own; this
    run's hil_flash.left_pending and the provider's unlisted entries start empty."""
    real = hil_util.openocd_esp()
    for obj, name, value in ((real.hil_lock, 'BOARD_LOCK_DIR', str(lock_dir)), (real, '_UNLISTED', {}),
                             (hil_flash, 'left_pending', {}), (hil_util, 'openocd_esp', None)):
        case.addCleanup(setattr, obj, name, getattr(obj, name))
        setattr(obj, name, value)
    fake = types.SimpleNamespace(**{**{k: getattr(real, k) for k in OPENOCD_ESP_API}, **operations})
    hil_util.openocd_esp = lambda: fake
    return fake


def admit_flash(flasher, security):
    """flash_openocd_esp's admission of `security`, as the provider refuses it: read_security's Operation of
    the flashed USJ (its `serial` the flasher's `uid`), proven ended (admit_read)."""
    if getattr(security, 'serial', None) != flasher.get('uid'):
        raise ValueError(f'security read of USJ {getattr(security, "serial", None)!r}: want read_security\'s '
                         f'Operation of the flashed USJ {flasher.get("uid")!r}')
    return hil_util.openocd_esp().admit_read(security)


class Provider:
    """hil_util.provider() stand-in recording each flash/reset call as (name, args, kwargs) and
    answering rc 0, judged by `problem`: what tinyusb hands the provider, not what the provider
    does with it."""
    problem = ''
    RUNTIME = {'exe': '/opt/esptool', 'python': '/usr/bin/python3', 'version': '9.9.9', 'package': '/p'}

    def __init__(self, case):
        self.calls, self.judged, self.real = [], [], hil_util.provider()
        case.addCleanup(setattr, hil_util, 'provider', hil_util.provider)
        hil_util.provider = lambda: self
        hil_flash.esptool_runtime.cache_clear()
        case.addCleanup(hil_flash.esptool_runtime.cache_clear)

    def jlink_problem(self, op):
        self.judged.append((op,))
        return self.problem

    def esptool_problem(self, op):
        self.judged.append((op,))
        return self.problem

    def esptool_port(self, uid):
        return f'/dev/serial/by-id/usb-x_{uid}-if00-port0'

    def esptool_runtime(self):
        return self.RUNTIME

    def __getattr__(self, name):
        if not name.startswith(('flash_', 'reset_', 'rescue_')):
            return getattr(self.real, name)

        def call(*args, **kwargs):
            self.calls.append((name, args, kwargs))
            return subprocess.CompletedProcess(name, 0, '', '')
        return call


class Adapters(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        fw_dir = Path(td.name) / 'esp'
        fw_dir.mkdir()
        (fw_dir / 'config.env').write_text(json.dumps({'IDF_TARGET': 'esp32s3'}))
        (fw_dir / 'flash_args').write_text('--flash_mode dio\n0x0 bootloader.bin\n0x10000 fw.bin\n')
        self.esp_fw = str(fw_dir / 'fw.bin')
        self.provider = Provider(self)

    def board(self, name):
        return {'name': 'b', 'flasher': dict(BOARDS[name])}

    def fw(self, name):
        return self.esp_fw if name == 'esptool' else '/tmp/fw.elf'

    def test_each_flasher_routes_to_its_provider_operation_with_the_callers_bound_and_runner(self):
        names = flasher_names()
        self.assertEqual(set(names), set(BOARDS))
        for name in names:
            if name == 'openocd_esp':
                continue   # its own backend, hil_util.openocd_esp() (OpenocdEsp below)
            if name == 'wch_uart_loader':
                continue   # tinyusb's own, no provider operation (WchFlashers below)
            for verb, fn, args in (('flash', hil_flash.flash_primitive(name), (self.fw(name),)),
                                   ('reset', hil_flash.reset_primitive(name), ())):
                if fn is None:
                    continue
                with self.subTest(fn=fn.__name__):
                    self.provider.calls.clear()
                    fn(self.board(name), *args, timeout=7)
                    (called, pargs, kw), = self.provider.calls
                    self.assertEqual((called, pargs[0]), (f'{verb}_{name}', BOARDS[name]))
                    self.assertEqual((kw['timeout'], kw['run']), (7, hil_util.run_cmd))

    def test_probe_busy_asks_for_each_entry_of_the_probe_once(self):
        asked = []
        users = {'jlink': [{'pid': 9, 'cmd': 'JLinkExe -USB S1'}, {'pid': 3, 'cmd': 'gdb'}],
                 'openocd': [{'pid': 9, 'cmd': 'JLinkExe -USB S1'}]}
        self.provider.probe_users = lambda f: asked.append(f) or users[f['name']]
        board = {'name': 'b', 'flasher': dict(BOARDS['jlink']), 'flasher_recover': {'name': 'openocd', 'args': ''}}
        got = hil_flash.probe_busy(board)
        self.assertEqual(asked, [BOARDS['jlink'], {'name': 'openocd', 'args': '', 'uid': 'S1'}])
        self.assertEqual(got, [{'pid': 3, 'cmd': 'gdb'}, {'pid': 9, 'cmd': 'JLinkExe -USB S1'}])
        asked.clear()
        hil_flash.probe_busy({'name': 'b', 'flasher': dict(BOARDS['jlink'])})
        self.assertEqual(asked, [BOARDS['jlink']], 'no recovery entry: the primary alone, once')
        asked.clear()
        users['esptool'] = []
        hil_flash.probe_busy({'name': 'b', 'flasher': dict(BOARDS['wch_uart_loader'])})
        self.assertEqual(asked, [dict(BOARDS['wch_uart_loader'], name='esptool')], 'the LinkE VCP, as a bridge tty')

    def test_probe_busy_refuses_only_what_the_provider_cannot_decide(self):
        board = {'name': 'b', 'flasher': dict(BOARDS['jlink'])}
        for raised in (self.provider.real.ProbeCheckInconclusive('/proc may hide'), ValueError('no probe lookup')):
            with self.subTest(raised=raised):
                self.provider.probe_users = mock.Mock(side_effect=raised)
                with self.assertRaisesRegex(hil_flash.ProbeCheckFailed, f'{type(raised).__name__}: {raised}'):
                    hil_flash.probe_busy(board)
        self.provider.probe_users = mock.Mock(side_effect=TypeError('a harness bug'))
        with self.assertRaisesRegex(TypeError, 'a harness bug'):   # never a refusal
            hil_flash.probe_busy(board)

    def test_every_rostered_flasher_has_a_probe_lookup(self):
        # the busy check refuses a board whose flasher it cannot look up, so a roster must not name one;
        # the provider's device lookup and /proc walk are stubbed: no host I/O
        real = self.provider.real
        usj = types.SimpleNamespace(load_file=lambda path: types.SimpleNamespace(usj_node=lambda uid: '/dev/null',
                                                                                 is_ftdi=lambda f: False))
        with mock.patch.object(real, '_probe_nodes', return_value=set()), \
                mock.patch.object(real, 'esptool_port', return_value='/dev/null'), \
                mock.patch.object(real, 'hil_load', usj), \
                mock.patch.object(real.hil_process, '_proc_hides_others', return_value=False), \
                mock.patch.object(real, '_walk', return_value=[]):
            for name in flasher_names():
                with self.subTest(name=name):
                    self.assertEqual(real.probe_users(hil_flash.probe_entry(BOARDS[name])), [])

    def test_without_a_bound_cmd_timeout_is_read_at_call_time(self):
        self.addCleanup(setattr, hil_util, 'CMD_TIMEOUT', hil_util.CMD_TIMEOUT)
        hil_util.CMD_TIMEOUT = 33
        hil_flash.reset_stlink(self.board('stlink'))
        hil_flash.flash_jlink(self.board('jlink'), '/tmp/fw.elf')
        self.assertEqual([kw['timeout'] for _, _, kw in self.provider.calls], [33, 33])

    def test_jlink_reruns_a_crash_twice(self):
        hil_flash.flash_jlink(self.board('jlink'), '/tmp/fw.elf')
        hil_flash.reset_jlink(self.board('jlink'))
        self.assertEqual([kw['crash_retries'] for _, _, kw in self.provider.calls], [2, 2])

    def test_a_broken_esptool_refuses_the_run_once_unless_it_flashes_nothing(self):
        # board c's RTT console is refused by the next check, which --skip-flash reaches
        rtt = {'name': 'c', 'uid': 'Y', 'tests': {'device': True}, 'flasher': BOARDS['jlink'], 'logger': 'rtt'}
        env = {'PATH': '/nonexistent', 'GITHUB_ACTIONS': 'true'}
        self.assertIn('ERROR: esptool refused: esptool is not on PATH',
                      hil_test_stdout(self, {'flasher': BOARDS['esptool']}, rtt, **env))
        out = hil_test_stdout(self, {'flasher': BOARDS['esptool']}, rtt, argv=['--skip-flash'], **env)
        self.assertNotIn('esptool', out)
        self.assertIn('"logger": "rtt" board has a variant without LOGGER=rtt', out)

    def test_esptool_reads_the_builds_target_and_flash_args_and_runs_there(self):
        hil_flash.flash_esptool(self.board('esptool'), self.esp_fw, timeout=7)
        (_, _, kw), = self.provider.calls
        self.assertEqual({k: kw[k] for k in ('chip', 'port', 'flash_args', 'cwd', 'esptool')},
                         {'chip': 'esp32s3', 'port': '/dev/serial/by-id/usb-x_S1-if00-port0',
                          'cwd': str(Path(self.esp_fw).parent), 'esptool': '/opt/esptool',
                          'flash_args': '--flash_mode dio 0x0 bootloader.bin 0x10000 fw.bin'})
        self.assertEqual(len(self.provider.judged), 1)

    def test_a_judged_problem_fails_a_flash_that_exited_0_and_keeps_the_operation(self):
        real = self.provider.real
        attempt = real.Attempt(['JLinkExe'], 'loadfile x\nexit', subprocess.CompletedProcess([], 0, 'out', ''), None,
                               'done', 'r1')
        raw = real.Operation([attempt])
        self.provider.problem = "'loadfile' did not complete"
        for fn, args in ((hil_flash.flash_jlink, ('/tmp/fw.elf',)), (hil_flash.reset_jlink, ()),
                         (hil_flash.flash_esptool, (self.esp_fw,))):
            with self.subTest(fn=fn.__name__), mock.patch.object(Provider, '__getattr__', lambda s, n: lambda *a, **k: raw), \
                    mock.patch('sys.stdout', new_callable=io.StringIO) as out:
                got = fn(self.board(fn.__name__.split('_')[1]), *args)
                self.assertEqual((got.returncode, got.problem, got.operation), (1, self.provider.problem, raw))
                self.assertEqual((got.attempts, got.cleanup, got.receipts, got.stdout), (raw.attempts, 'done', ('r1',), 'out'))
                self.assertEqual(raw.returncode, 0)
                self.assertIn(self.provider.problem, out.getvalue())

    def test_a_non_zero_exit_or_no_problem_returns_the_providers_operation(self):
        failed = subprocess.CompletedProcess([], 124, '', '')
        for problem, op in (('JLinkExe exit 124', failed), ('', subprocess.CompletedProcess([], 0, '', ''))):
            self.assertIs(hil_flash.judged(op, problem), op)

    def test_pyocd_runs_with_this_project_dir(self):
        hil_flash.flash_pyocd(self.board('pyocd'), 'rel/fw.elf')
        hil_flash.reset_pyocd(self.board('pyocd'))
        self.assertEqual([kw['project_dir'] for _, _, kw in self.provider.calls],
                         [str(hil_flash.PYOCD_PROJECT_DIR)] * 2)

    def test_rescue_hands_the_flash_output_over_with_the_bound_and_runner(self):
        hil_flash.rescue_openocd(self.board('openocd'), 'flash output')
        (name, args, kw), = self.provider.calls
        self.assertEqual((name, args), ('rescue_openocd', (BOARDS['openocd'], 'flash output')))
        self.assertEqual(kw, {'timeout': hil_util.CMD_TIMEOUT, 'run': hil_util.run_cmd})


class WchFlashers(unittest.TestCase):
    """The dev-PC flashers no rig roster names: openocd with args_program, which bypasses the
    provider's flash_openocd, and the WCH BSP UART loader, which is tinyusb's own. Driven with
    the runner stubbed: no hardware, no subprocess."""

    OPENOCD_WCH = {'name': 'openocd', 'uid': 'D3008F0657DB', 'args': '-f target/wch-riscv.cfg',
                   'verify': False, 'args_program': '-c "halt" -c "riscv dmi_write 0x10 0"'}

    LOADER_BOARD = {'name': 'b', 'uid': 'U', 'flasher': BOARDS['wch_uart_loader']}

    def setUp(self):
        self.cmds = []
        self.provider = Provider(self)
        # wch-riscv.cfg takes `adapter usb location`: the provider would scan the host's USB for the probe
        busport = mock.patch.object(self.provider.real, '_probe_busport', return_value='1-1')
        busport.start()
        self.addCleanup(busport.stop)

    def record(self, cmd, **kw):
        self.cmds.append(cmd)
        return subprocess.CompletedProcess(args=cmd, returncode=0, stdout='')

    def test_openocd_flash_and_reset_run_args_program_in_one_session(self):
        """The CH569 SDI debug-module quiesce must run in the SAME openocd session as the
        program/reset it follows: a second attach re-activates the DM on running firmware and
        kills the board until the next flash. So: one invocation, args_program before shutdown."""
        board = {'name': 'b', 'flasher': dict(self.OPENOCD_WCH)}
        hil_flash.flash_openocd(board, 'fw.elf', run=self.record)
        hil_flash.reset_openocd(board, run=self.record)
        flash, reset = self.cmds
        self.assertIn('program {fw.elf} reset', flash)   # "verify": false
        self.assertIn('init; reset run', reset)
        for cmd in (flash, reset):
            self.assertEqual(cmd[-6:], ['-c', 'halt', '-c', 'riscv dmi_write 0x10 0', '-c', 'shutdown'])
            self.assertNotIn('exit', ' '.join(cmd))
        self.assertEqual(self.provider.calls, [], 'args_program must not reach the provider')

    def test_openocd_args_program_firmware_path_is_one_tcl_word(self):
        board = {'name': 'b', 'flasher': dict(self.OPENOCD_WCH, verify=True)}
        hil_flash.flash_openocd(board, '/tmp/my fw.elf', run=self.record)
        (cmd,) = self.cmds
        self.assertIn('program {/tmp/my fw.elf} verify reset', cmd)

    def test_wch_uart_loader_flash_runs_helper(self):
        board = {'name': 'b', 'flasher': dict(BOARDS['wch_uart_loader'], uid='X; touch /tmp/pwn')}
        run = mock.Mock(side_effect=self.record)
        with mock.patch.object(hil_util, 'CMD_TIMEOUT', 7):
            hil_flash.flash_wch_uart_loader(board, '/tmp/my fw.bin', run=run)
            hil_flash.flash_wch_uart_loader(board, '/tmp/my fw.bin', timeout=3, run=run)
        script = str(Path(hil_flash.__file__).resolve().parent / 'wch_uart_flash.py')
        cmd = [sys.executable, script, '--uid', 'X; touch /tmp/pwn', '/tmp/my fw.bin']
        self.assertEqual(run.call_args_list, [mock.call(cmd, timeout=7), mock.call(cmd, timeout=3)])

    def park_clock(self, enumerations=lambda now: [1], serial=lambda now, timeout: 'u', read_takes=0):
        """A clock that only sleep() and a serial read (`read_takes` s) advance, the enumerations at each time
        (each on port 2-1), and what reading their serial gives."""
        now = [0.0]

        def read(path, timeout):
            at = now[0]
            now[0] += min(timeout, read_takes)
            return serial(at, timeout)
        clock = types.SimpleNamespace(monotonic=lambda: now[0],
                                      sleep=lambda s: now.__setitem__(0, now[0] + s))
        for obj, name, value in (
                (hil_flash, 'time', clock),
                (usb_observe, 'read_sysfs', read),
                (usb_observe, 'usb_devices', lambda: [
                    {'busport': '2-1', 'ino': i, 'dir': f'/sys/{i}'} for i in enumerations(now[0])])):
            patcher = mock.patch.object(obj, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        return now

    def test_wch_uart_loader_reset_reports_park_result(self):
        """A park that could not be written is a board that was never reset: report it (1)
        rather than masking it. A successful park sits out the BSP's park window first."""
        now = self.park_clock()
        with mock.patch.object(hil_flash, '_wch_uart_park', return_value=False):
            self.assertEqual(1, hil_flash.reset_wch_uart_loader(self.LOADER_BOARD, run=self.record).returncode)
        self.assertEqual(now[0], 0)
        with mock.patch.object(hil_flash, '_wch_uart_park', return_value=True):
            self.assertEqual(0, hil_flash.reset_wch_uart_loader(self.LOADER_BOARD, run=self.record).returncode)
        self.assertAlmostEqual(now[0], hil_flash.WCH_PARK_ENTRY + hil_flash.WCH_PARK_WINDOW)
        self.assertEqual([], self.cmds, 'park is a VCP write, never a shell command')

    def test_wch_uart_park_ends_when_the_board_enumerates_anew(self):
        for name, before in (('enumerated', [1]), ('host example', [])):
            with self.subTest(name), mock.patch.object(hil_flash, '_wch_uart_park', return_value=True):
                now = self.park_clock(lambda t: before if t < 1 else [] if t < 10 else [2])
                self.assertEqual(0, hil_flash.reset_wch_uart_loader(self.LOADER_BOARD).returncode)
                self.assertAlmostEqual(now[0], 10, delta=0.3)

    def test_wch_uart_park_goes_on_past_other_and_unreadable_devices(self):
        """An ignored park leaves the board enumerated; its serial may be unreadable at first."""
        window = hil_flash.WCH_PARK_ENTRY + hil_flash.WCH_PARK_WINDOW
        for name, enumerations, serial in (
                ('unreadable at first', lambda t: [1], lambda t, timeout: None if t < 1 else 'U'),
                ('a peer', lambda t: [1] if t < 5 else [1, 7], lambda t, timeout: 'PEER')):
            with self.subTest(name), mock.patch.object(hil_flash, '_wch_uart_park', return_value=True):
                now = self.park_clock(enumerations, serial)
                self.assertEqual(0, hil_flash.reset_wch_uart_loader(self.LOADER_BOARD).returncode)
                self.assertAlmostEqual(now[0], window)

    def test_wch_uart_park_bounds_slow_serial_reads_by_the_callers_timeout(self):
        now = self.park_clock(lambda t: [1] if t < 1 else [2, 3, 4], lambda t, timeout: None, read_takes=60)
        with mock.patch.object(hil_flash, '_wch_uart_park', return_value=True):
            hil_flash.reset_wch_uart_loader(self.LOADER_BOARD, timeout=4)
        self.assertAlmostEqual(now[0], 4)

    def park_on_tty(self, run, timeout):
        with tempfile.TemporaryDirectory() as tmp:
            tty = os.path.join(tmp, 'usb-WCH_WCH-Link_E8E68F066EEE-if01')
            Path(tty).touch()
            now = self.park_clock()
            with mock.patch.object(hil_flash.hil_util.glob, 'glob', return_value=[tty]):
                rc = hil_flash.reset_wch_uart_loader(self.LOADER_BOARD, timeout=timeout, run=run).returncode
            return rc, tty, Path(tty).read_bytes(), now[0]

    def test_wch_uart_park_runs_stty_and_the_write_through_the_callers_runner(self):
        """The farm check's runner tracks every subprocess for its cleanup: stty and the park
        magic's write to the probe's VCP (if01) both go through it, never in-process."""
        def run(cmd, **kw):
            self.record(cmd)
            return subprocess.run(cmd) if cmd[0] == sys.executable else subprocess.CompletedProcess(cmd, 0)
        rc, tty, written, _ = self.park_on_tty(run, timeout=30)
        self.assertEqual(rc, 0)
        stty, write = self.cmds
        self.assertEqual(stty, ['stty', '-F', tty, '115200', 'raw', '-echo'])
        self.assertEqual(write[-1], tty)
        self.assertEqual(written, b'\x55\xaaFP')

    def test_wch_uart_reset_bounds_the_park_by_the_callers_timeout(self):
        """usbtest budgets this reset as RECOVER_RESET_TIMEOUT: a VCP that stops accepting must
        not hold it past that bound, and the park wait only gets what the write left over."""
        bounds = []

        def run(cmd, timeout, **kw):
            bounds.append(timeout)
            return subprocess.CompletedProcess(cmd, 124 if cmd[0] == sys.executable else 0)
        rc, _, _, slept = self.park_on_tty(run, timeout=3)
        self.assertEqual(rc, 1, 'a write the runner had to kill is no reset')
        self.assertEqual(slept, 0)
        self.assertEqual(len(bounds), 2)
        self.assertTrue(all(0 < b <= 3 for b in bounds), bounds)

        def accepted(cmd, timeout, **kw):
            bounds.append(timeout)
            return self.record(cmd)
        bounds.clear()
        rc, _, _, slept = self.park_on_tty(accepted, timeout=4)
        self.assertEqual(rc, 0)
        self.assertEqual(slept, 4)
        self.assertLessEqual(bounds[0], 4)

    def test_find_firmware_hands_the_uart_loader_its_bin(self):
        """FLASHER_SUFFIX decides which extension a flasher is handed: the UART loader takes
        the raw .bin even when an .elf of the same name sits next to it."""
        with tempfile.TemporaryDirectory() as tmp:
            fw_dir = Path(tmp) / 'cmake-build-synth' / 'device/cdc_msc'
            fw_dir.mkdir(parents=True)
            for ext in ('.elf', '.bin'):
                (fw_dir / f'cdc_msc{ext}').touch()
            with mock.patch.object(hil_flash, 'build_dir', tmp):
                for flasher, ext in (('wch_uart_loader', '.bin'), ('openocd', '.elf')):
                    fw = hil_flash.find_firmware('synth', 'device/cdc_msc', flasher=flasher)
                    self.assertEqual(ext, fw.suffix, flasher)


class FakeWchLoader:
    """CH32H417 on the WCH-LinkE VCP, on a fake fd and clock: deaf until `listen_at` (s), then a
    running image that prints `console` on boot and whose hook enters the loader on the magic; the
    loader banners 'L' every `banner_period` s and for each byte but 'H', and answers the session as
    hw/bsp/ch32h417/family.c's uart_flash_loader does. `noise` is (time, bytes) the line carries
    outside the loader, deaf or not."""

    def __init__(self, listen_at=0.0, console=b'', banner_period=0.5, noise=()):
        self.now = 0.0
        self.listen_at = listen_at
        self.console = console
        self.banner_period = banner_period
        self.noise = list(noise)
        self.in_loader = self.session = False
        self.next_banner = 0.0
        self.rx = bytearray()    # host -> device, not yet consumed
        self.tx = bytearray()    # device -> host
        self.sent = bytearray()  # everything the host wrote
        self.entries = 0         # loader entries (resets the magic caused)
        self.length = self.done = 0

    def monotonic(self):
        return self.now

    def write(self, _fd, data):
        data = bytes(data)
        self.sent += data
        if self.now >= self.listen_at:  # before: previous loader draining / image booting
            self.rx += data
            self._step()
        return len(data)

    def read(self, _fd, n):
        if self.console and not self.in_loader and self.now >= self.listen_at:
            self.tx += self.console
            self.console = b''
        while self.noise and not self.in_loader and self.now >= self.noise[0][0]:
            self.tx += self.noise.pop(0)[1]
        if self.in_loader and not self.session and self.now >= self.next_banner:
            self._banner()
        if not self.tx:
            self.now += 0.1  # VTIME=1 read timeout
            return b''
        out, self.tx = bytes(self.tx[:n]), self.tx[n:]
        return out

    def _banner(self):
        self.tx += b'L'
        self.next_banner = self.now + self.banner_period

    def _step(self):
        magic = wch_uart_flash.MAGIC
        chunk = wch_uart_flash.CHUNK
        while True:
            if not self.in_loader:
                i = self.rx.find(magic)
                if i < 0:
                    return
                del self.rx[:i + len(magic)]
                self.entries += 1
                self.in_loader = True
                self._banner()
            elif self.session:
                if self.rx[:1] != b'C' or len(self.rx) < 3 + chunk:
                    return
                del self.rx[:3 + chunk]
                self.done += chunk
                self.tx += b'KD' if self.done == self.length else b'K'
            elif self.rx[:1] == b'H':
                if len(self.rx) < 9:
                    return
                self.length = int.from_bytes(self.rx[1:5], 'little')
                del self.rx[:9]
                self.session = True
                self.tx += b'A'
            elif self.rx:
                del self.rx[:1]
                self._banner()
            else:
                return


class WchUartFlashImageCheck(unittest.TestCase):
    """The loader overwrites itself with whatever it is sent, so only a raw .bin may reach the port."""

    @staticmethod
    def main(name, data):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / name
            path.write_bytes(data)
            with mock.patch.object(sys, 'argv', ['wch_uart_flash.py', '--port', '/dev/ttyX', str(path)]), \
                 mock.patch.object(wch_uart_flash, 'open_tty', return_value=-1) as open_tty, \
                 mock.patch.object(wch_uart_flash.os, 'close'), \
                 mock.patch.object(wch_uart_flash, 'flash', return_value=True) as flash, \
                 mock.patch('sys.stdout', io.StringIO()), mock.patch('sys.stderr', io.StringIO()):
                return wch_uart_flash.main(), open_tty.called, flash.call_args

    def test_only_a_raw_bin_reaches_the_port(self):
        image = b'\x6f\x00\x00\x01'
        for name, data in (('fw.elf', b'\x7fELF' + image), ('fw.bin', b'\x7fELF' + image), ('fw.hex', b':10'),
                           ('fw', image), ('fw.bin', b'')):
            with self.subTest(name=name, data=data):
                self.assertEqual((1, False, None), self.main(name, data))
        for name in ('fw.bin', 'FW.BIN'):
            with self.subTest(name=name):
                self.assertEqual((0, True, mock.call(-1, image)), self.main(name, image))


class WchUartFlashMagicResend(unittest.TestCase):
    """A back-to-back flash's first magic can land while the previous loader drains its 'D' and
    resets; the magic is resent until the banner shows, within the same 8 s wait."""

    @staticmethod
    def flash(board):
        with mock.patch.object(wch_uart_flash.time, 'monotonic', board.monotonic), \
             mock.patch.object(wch_uart_flash.os, 'read', board.read), \
             mock.patch.object(wch_uart_flash.os, 'write', board.write), \
             mock.patch.object(wch_uart_flash.termios, 'tcflush', lambda *_: None), \
             mock.patch('sys.stderr', io.StringIO()):
            return wch_uart_flash.flash(-1, b'\x01' * 100)

    def test_first_magic_lost_then_resent(self):
        board = FakeWchLoader(listen_at=0.3)
        self.assertTrue(self.flash(board))
        self.assertGreaterEqual(board.sent.count(wch_uart_flash.MAGIC), 2)
        self.assertEqual(1, board.entries)

    def test_no_resend_after_banner(self):
        board = FakeWchLoader()
        self.assertTrue(self.flash(board))
        self.assertTrue(board.sent.startswith(wch_uart_flash.MAGIC + b'H'))
        self.assertEqual(1, board.sent.count(wch_uart_flash.MAGIC))

    def test_console_l_before_banner_is_not_the_loader(self):
        board = FakeWchLoader(listen_at=0.3, console=b'LINK_STATUS FULL\r\n')
        self.assertTrue(self.flash(board))
        self.assertEqual(1, board.entries)

    def test_stale_l_then_console_line_is_not_the_loader(self):
        board = FakeWchLoader(listen_at=4.0, noise=[(0.2, b'XL'), (3.0, b'LINK_STATUS FULL\r\n')])
        self.assertTrue(self.flash(board))
        self.assertEqual(1, board.entries)

    def test_other_byte_after_quiet_l_drops_it(self):
        board = FakeWchLoader(listen_at=2.0, noise=[(0.2, b'L'), (0.6, b'XLINK_STATUS FULL\r\n')])
        self.assertTrue(self.flash(board))
        self.assertEqual(1, board.entries)

    def test_banner_slower_than_confirm_window(self):
        board = FakeWchLoader(banner_period=wch_uart_flash.BANNER_CONFIRM + 0.2)
        self.assertTrue(self.flash(board))
        self.assertEqual(1, board.entries)

    def test_loader_first_heard_near_deadline(self):
        board = FakeWchLoader(listen_at=7.3)
        self.assertTrue(self.flash(board))
        self.assertEqual(1, board.entries)

    def test_dead_board_gives_up_at_deadline(self):
        board = FakeWchLoader(listen_at=float('inf'))
        self.assertFalse(self.flash(board))
        self.assertLess(board.now, 8.5)
        self.assertLessEqual(board.sent.count(wch_uart_flash.MAGIC), 8.0 / wch_uart_flash.MAGIC_RESEND + 1)


_RIG_TREE = tempfile.TemporaryDirectory()


def rig_tree():
    """hil_remote.py's HARNESS_FILES with the agentrc this process loads staged as .agentrc/, as a rig gets them:
    its hil_test.py loads that copy whatever a CI job's variables, which these tests set, would select."""
    root = Path(_RIG_TREE.name)
    if not (root / '.agentrc').is_dir():
        import ast
        wrapper = Path(REPO, '.claude/skills/hil-contract/scripts/hil_remote.py')
        for rel in next(ast.literal_eval(n.value) for n in ast.parse(wrapper.read_text()).body
                        if isinstance(n, ast.Assign) and ast.unparse(n.targets[0]) == 'HARNESS_FILES'):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(Path(REPO, rel), root / rel)
        agentrc.helper().stage(agentrc.identity(), root)
    return root


def hil_test_stdout(case, board: dict, *more: dict, argv=(), **env) -> str:
    """hil_test.py's stdout for a config, board `b` then `more`, it must refuse (exit 1) before
    any board access; run from rig_tree()."""
    with tempfile.TemporaryDirectory() as td:
        cfg = Path(td) / 'c.json'
        boards = [{'name': 'b', 'uid': 'X', 'tests': {'device': True}, **board}, *more]
        cfg.write_text(json.dumps({'boards': boards}))
        r = subprocess.run([sys.executable, str(rig_tree() / 'test/hil/hil_test.py'), *argv, str(cfg)],
                           env={**os.environ, 'HIL_REPORT_DIR': td, **env}, capture_output=True, text=True, timeout=60)
    case.assertEqual(r.returncode, 1, r.stderr)
    return r.stdout


class OpenocdEsp(unittest.TestCase):
    """flash_openocd_esp hands the provider the segments its segments_from_flash_args gives for
    the build (merge-bin through tinyusb's runner, as argv plus env) and the Operation its
    read_security returns, each as a caller that retains the lock; a refusal or a failed step
    stops before the flash. The provider's pending record lives in a temp lock dir."""

    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.fw_dir = Path(td.name) / 'cdc_msc'
        (self.fw_dir / 'bootloader').mkdir(parents=True)
        (self.fw_dir / 'config.env').write_text(json.dumps({'IDF_TARGET': 'esp32p4'}))
        self.write_flash_args('--flash-mode dio --flash-freq 80m --flash-size 2MB')
        self.files = {0x2000: b'\xe9boot', 0x8000: b'part', 0x10000: b'app!' * 3}
        for (o, data), f in zip(self.files.items(), ('bootloader/bootloader.bin', 'pt.bin', 'cdc_msc.bin')):
            (self.fw_dir / f).write_bytes(data)
        self.board = {'name': 'esp', 'flasher': dict(BOARDS['openocd_esp'])}
        self.rewrite = False
        self.calls, self.flashed, self.reads = [], [], []
        self.patch(hil_util, 'run_cmd', self.esptool)
        self.patch(hil_flash, 'OPENOCD_ESP_DIR', Path(td.name) / 'work')
        real = self.real = hil_util.openocd_esp()
        self.session = Path(td.name) / 'session'
        self.session.mkdir()
        self.security = {'flashEncryption': 'off', 'secureBoot': 'off', 'source': 'esptool 5.3.1 on /dev/ttyACM0'}

        def read_security(serial, **kw):
            self.reads.append((serial, kw))
            if isinstance(self.security, Exception):
                raise self.security
            self.read_op = types.SimpleNamespace(returncode=0, cleanup='done', receipts=(), security=self.security,
                                                 serial=serial)
            return self.read_op

        def flash(flasher, segments, **kw):
            if not hil_util.openocd_esp().is_ftdi(flasher):
                admit_flash(flasher, kw['security'])
            self.flashed.append((flasher, segments, kw))
            return types.SimpleNamespace(returncode=0, cleanup='done', receipts=(),
                                         session={'dir': str(self.session)})
        self.fake = fake_openocd_esp(self, Path(td.name) / 'locks', segments_from_flash_args=real.segments_from_flash_args,
                                     read_security=read_security, flash_openocd_esp=flash)

    def patch(self, obj, name, value):
        self.addCleanup(setattr, obj, name, getattr(obj, name))
        setattr(obj, name, value)

    def write_flash_args(self, options):
        (self.fw_dir / 'flash_args').write_text(
            f'{options}\n0x2000 bootloader/bootloader.bin\n0x8000 pt.bin\n0x10000 cdc_msc.bin\n')

    def esptool(self, argv, cwd=None, timeout=None, env=None):
        """tinyusb's runner as the provider calls it: merge-bin lays the files out raw from offset
        0 (a header rewrite when asked)."""
        self.calls.append((argv, cwd, timeout, env))
        out = bytearray()
        for o, f in zip(argv[-6::2], argv[-5::2]):
            out += b'\xff' * (int(o, 0) - len(out)) + Path(f).read_bytes()
        if self.rewrite:
            out[0x2002] ^= 1
        Path(argv[argv.index('-o') + 1]).write_bytes(out)
        return subprocess.CompletedProcess(argv, 0, '', None)

    def flash(self):
        return hil_flash.flash_openocd_esp(self.board, str(self.fw_dir / 'cdc_msc.bin'), timeout=9)

    def test_segments_and_read_security_reach_the_provider_from_a_caller_that_retains_the_lock(self):
        self.assertEqual(self.flash().returncode, 0)
        (flasher, segments, kw), = self.flashed
        self.assertEqual(flasher, self.board['flasher'])
        self.assertEqual([(s['offset'], s['file'], s['size']) for s in segments],
                         [(0x2000, str(self.fw_dir / 'bootloader/bootloader.bin'), 5),
                          (0x8000, str(self.fw_dir / 'pt.bin'), 4), (0x10000, str(self.fw_dir / 'cdc_msc.bin'), 12)])
        self.assertTrue(all(len(s['sha256']) == 64 for s in segments))
        self.assertEqual((kw['timeout'], kw['workdir'], kw['retains_lock']), (9, str(hil_flash.OPENOCD_ESP_DIR), True))
        self.assertIs(kw['security'], self.read_op)
        (argv, cwd, timeout, env), = self.calls
        self.assertEqual((argv[:4], cwd, timeout, env), (['esptool', '--chip', 'esp32p4', 'merge-bin'],
                                                         str(self.fw_dir), 9, {'NO_COLOR': '1'}))
        self.assertIn('--flash-mode=dio', argv)
        (serial, kw), = self.reads
        self.assertEqual((serial, kw['chip'], kw['workdir'], kw['timeout'], kw['retains_lock'], kw['reap_grace'],
                          kw['verbose']),
                         (self.board['flasher']['uid'], 'esp32p4', str(hil_flash.OPENOCD_ESP_DIR), 9, True,
                          hil_util.REAP_GRACE, hil_util.verbose))
        self.assertNotIn('run', kw)       # the provider's own runner, which lists its state dir first

    def test_an_ftdi_route_reads_no_security_over_esptool_and_hands_the_provider_none(self):
        self.board['flasher'] = {'name': 'openocd_esp', 'uid': '86666369', 'args': '-f board/esp32s3-ftdi.cfg'}
        (self.fw_dir / 'config.env').write_text(json.dumps({'IDF_TARGET': 'esp32s3'}))
        self.assertEqual(self.flash().returncode, 0)
        self.assertEqual(self.reads, [])
        (flasher, segments, kw), = self.flashed
        self.assertIsNone(kw['security'])
        self.assertEqual((kw['timeout'], kw['workdir'], kw['retains_lock']), (9, str(hil_flash.OPENOCD_ESP_DIR), True))
        self.assertEqual([s['offset'] for s in segments], [0x2000, 0x8000, 0x10000])

    def real_security_read(self, cleanup):
        """The provider's own read_security over a tracked child that printed off/off evidence and
        ended with `cleanup` (run_tracked's receipt with it unless `done`)."""
        self.patch(self.fake, 'read_security', self.real.read_security)
        self.patch(self.real, 'usj_tty', lambda serial: '/dev/ttyACM9')
        self.patch(self.real.hil_flash, 'tool_python', lambda tool: sys.executable)
        off = {'flashEncryption': 'off', 'secureBoot': 'off'}
        line = json.dumps({'ok': True, 'esptool': '5.3.1', 'results': [
            {'op': 'security', 'flags': 0, 'flashCryptCnt': 0, 'rom': off, 'efuse': off}]})
        self.receipt = None if cleanup == 'done' else {   # run_tracked's receipt schema
            'token': 't0k', 'supervisor': {'pid': 1, 'start': '1', 'lock': [1, 2]}, 'lock': '/s/hil_op_t0k.lock',
            'record': '/s/hil_op_t0k.json', 'log': '/s/hil_op_t0k.log', 'survivors': None}
        tracked = self.tracked = []

        def run_tracked(argv, cwd=None, *, timeout, settle, state_dir, reap_grace, verbose, quiet, env=None):
            tracked.append((argv, state_dir, env, settle, reap_grace, verbose))
            r = subprocess.CompletedProcess(argv, 0, line + '\n', None)
            r.cleanup, r.receipt = cleanup, self.receipt
            return r
        self.patch(hil_util.provider().hil_process, 'run_tracked', run_tracked)
        return tracked

    def test_a_proven_ended_security_read_is_the_flashs_evidence(self):
        tracked = self.real_security_read('done')
        self.assertEqual(self.flash().returncode, 0)
        (argv, state_dir, env, settle, reap_grace, verbose), = tracked
        self.assertEqual((argv[0], argv[-1].endswith('ops.json'), env), (sys.executable, True, {'NO_COLOR': '1'}))
        self.assertEqual((settle, reap_grace, verbose),
                         (self.real.SECURITY_SETTLE, hil_util.REAP_GRACE, hil_util.verbose))
        self.assertEqual(state_dir, str(hil_flash.OPENOCD_ESP_DIR / self.real.SECURITY_STATE))
        self.assertEqual(self.flashed[0][2]['security'].security['flashEncryption'], 'off')

    def test_a_security_read_not_proven_ended_stops_before_the_session_and_is_listed(self):
        # valid evidence, rc 0, but run_tracked found a descendant left: no openocd beside it
        tracked = self.real_security_read('pending')
        with self.assertRaisesRegex(RuntimeError, 'not proven ended') as cm:
            self.flash()
        self.assertEqual(self.flashed, [])
        op = cm.exception.operation
        self.assertEqual((op.cleanup, op.receipts), ('pending', (self.receipt,)))
        serial = hil_flash.openocd_esp_serial(self.board)
        # the child's receipt, its state dir's write-ahead entry withdrawn once the receipt is listed
        self.assertEqual(self.real.pending(serial).read(), [{'receipt': self.receipt}])
        with self.assertRaisesRegex(RuntimeError, 'esptool child, record /s/hil_op_t0k.json'):
            self.flash()                                       # nothing more starts on the board
        self.assertEqual(len(tracked), 1)

    def test_a_security_read_of_unknown_cleanup_stops_too(self):
        self.real_security_read('unknown')
        self.refused(RuntimeError)

    def test_a_callers_runner_runs_the_merge_bin_never_the_security_read(self):
        mine = []

        def run(argv, **kw):
            mine.append(argv[3])
            return self.esptool(argv, **kw)
        hil_flash.flash_openocd_esp(self.board, str(self.fw_dir / 'cdc_msc.bin'), timeout=9, run=run)
        self.assertEqual(mine, ['merge-bin'])
        self.assertNotIn('run', self.reads[0][1])

    def refused(self, exc=(ValueError, RuntimeError)):
        with self.assertRaises(exc):
            self.flash()
        self.assertEqual(self.flashed, [])

    def test_a_pending_record_or_this_runs_latch_refuse_before_any_esptool(self):
        self.real_security_read('done')
        serial = hil_flash.openocd_esp_serial(self.board)
        self.real.pending(serial).add([{'receipt': '/x/receipt.json'}])
        with self.assertRaisesRegex(RuntimeError, 'openocd_esp session, receipt /x/receipt.json'):
            self.flash()
        self.real.pending(serial).clear(lambda e: False, note='test')
        hil_flash.left_pending[serial] = {'receipts': [{'token': 't'}], 'retained': [],
                                          'unrecheckable': []}
        with self.assertRaisesRegex(RuntimeError, 'earlier in this run'):
            self.flash()
        self.assertEqual((self.calls, self.tracked, self.flashed), ([], [], []))   # not even merge-bin

    def test_a_failed_security_read_stops_before_the_flash(self):
        self.security = ValueError('SPI_BOOT_CRYPT_CNT 0x3: neither off (0) nor an odd count')
        self.refused(ValueError)

    def test_a_header_esptool_would_rewrite_is_refused_before_the_security_read(self):
        self.rewrite = True
        self.refused(ValueError)
        self.assertEqual(self.reads, [])

    def test_a_done_session_leaves_no_files(self):
        self.flash()
        self.assertFalse(self.session.exists())

    def test_convoy_safe_on_either_route(self):
        usj = self.board['flasher']
        ftdi = {**usj, 'uid': '86666369', 'args': '-f board/esp32s3-ftdi.cfg'}
        self.assertEqual((hil_flash.convoy_safe(usj), hil_flash.convoy_safe(ftdi)), (True, True))


class ReceiptOrigins(unittest.TestCase):
    """The pending record holds receipts of two origins, which hil_test's verdict splits by the
    provider's receipt_kind: a real run_tracked receipt (an esptool child, ended once its recheck
    answers done) and a real openocd_esp session's, its receipt path or, when that file could
    not be written, the native record."""

    def setUp(self):
        td = tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR'))
        self.addCleanup(td.cleanup)
        self.dir = Path(td.name)

    def test_a_real_run_tracked_receipt_is_an_esptool_childs(self):
        state = self.dir / 'tracked'
        state.mkdir(mode=0o700)
        p = hil_util.provider().hil_process
        # a descendant outliving the settle, its output detached so the child's own exit is seen
        r = p.run_tracked(['sh', '-c', 'sleep 2 >/dev/null 2>&1 &'], timeout=10, settle=0.2, state_dir=str(state))
        self.assertEqual(r.cleanup, 'pending')
        oe = hil_util.openocd_esp()
        self.assertEqual(oe.receipt_kind(r.receipt), 'tracked')
        self.assertEqual(oe.describe(r.receipt), f'esptool child, record {r.receipt["record"]}')
        deadline = time.monotonic() + 10
        while p.recheck(r.receipt) != 'done' and time.monotonic() < deadline:
            time.sleep(0.1)
        p.tidy(r.receipt)

    def test_a_sessions_native_record_and_receipt_path_are_openocds(self):
        real = hil_util.openocd_esp()
        s = real.Session(['sleep', '30'], str(self.dir), 1, 'tok')

        def unwritable(*a, **kw):
            raise OSError('no space left on device')
        with mock.patch.object(real.esp_session, 'write_receipt', unwritable), self.assertRaises(OSError):
            s.start(time.monotonic() + 5)
        try:
            op = s.operation()
        finally:
            s.proc.kill()
            s.proc.wait()
            s.release()
        (native,) = op.receipts
        self.assertEqual((op.cleanup, native['pid']), ('pending', s.proc.pid))
        self.assertEqual(real.receipt_kind(native), 'session')
        self.assertEqual(real.describe(native),
                         f'openocd_esp session pid {s.proc.pid} start {native["startTime"]}, receipt file unwritten, '
                         f'log {self.dir / "openocd.log"}')
        self.assertEqual(real.receipt_kind(s.receipt), 'session')
        self.assertEqual(real.describe(s.receipt), f'openocd_esp session, receipt {self.dir / "receipt.json"}')


class UsbtestRecoveryLeft(unittest.TestCase):
    """What an openocd_esp hang recovery in the usbtest.py child leaves not proven ended reaches the
    parent run: the child's latch (hil_flash.left_pending) ends with it and the provider's record can
    clear the entry before hil_test checks the board, so the battery's JSON carries it and hil_test
    keeps it in its own latch."""

    FLASHER = {'name': 'openocd_esp', 'uid': '86666369', 'args': '-f board/esp32s3-ftdi.cfg'}
    RECEIPT = '/x/receipt.json'   # a session's receipt path

    def setUp(self):
        import usbtest_harness  # noqa: F401 - stubs serial before hil_test is imported
        import hil_test
        import usbtest
        self.h, self.hil_test, self.usbtest = usbtest_harness, hil_test, usbtest
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.fake = fake_openocd_esp(self, Path(td.name) / 'locks')
        usbtest_harness.patch(self, hil_flash, 'OPENOCD_ESP_DIR', Path(td.name) / 'work')
        self.board = {'name': 'esp', 'uid': 'U', 'flasher': dict(self.FLASHER)}

    def battery(self, reset):
        """usbtest.main's --json result for a battery whose one case hangs and whose recovery's reset
        is the provider's `reset`."""
        h, usbtest = self.h, self.usbtest
        self.fake.reset_openocd_esp = reset
        reaped = types.SimpleNamespace(wait=lambda timeout=None: 0)
        h.stub_device(self, usbtest, lambda num, *a: {'num': num, 'name': 'x', 'params': '', 'status': 'HUNG',
                                                      '_proc': reaped})
        h.patch(self, usbtest, 'bind_usbtest', lambda d: None)
        h.patch(self, usbtest, 'RECOVER_SETTLE', 0)
        h.argv(self, '--recover-board', json.dumps(self.board), '--recover-fw', '/x/fw.bin')
        out = h.Out()
        with mock.patch('sys.stdout', out), mock.patch('sys.stderr', io.StringIO()):
            usbtest.main()
        text = out.getvalue()
        return json.loads(text[text.find('{'):])

    def test_the_batterys_json_carries_what_the_recovery_left(self):
        op = types.SimpleNamespace(returncode=0, cleanup='pending', receipts=(self.RECEIPT,), session={})
        data = self.battery(lambda flasher, **kw: op)
        self.assertEqual(data['left_pending'],
                         {self.FLASHER['uid']: {'receipts': [], 'retained': [self.RECEIPT], 'unrecheckable': []}})

    def test_a_recovery_that_raised_is_carried_too(self):
        def reset(flasher, **kw):
            e = RuntimeError('interrupted')
            e.operation = types.SimpleNamespace(returncode=1, cleanup='unknown', receipts=(), session={})
            raise e
        data = self.battery(reset)
        self.assertEqual(data['left_pending'][self.FLASHER['uid']]['unrecheckable'],
                         [{'unreceipted': 'openocd_esp operation: cleanup unknown', 'serial': self.FLASHER['uid']}])

    def test_a_recovery_proven_ended_leaves_nothing(self):
        session = Path(hil_flash.OPENOCD_ESP_DIR) / 's'
        session.mkdir(parents=True)
        op = types.SimpleNamespace(returncode=0, cleanup='done', receipts=(), session={'dir': str(session)})
        self.assertEqual(self.battery(lambda flasher, **kw: op)['left_pending'], {})

    def device_usbtest(self, left):
        """hil_test's usbtest test of the board over a battery that hung and reported `left`."""
        from helper import usb_observe
        h, hil_test = self.h, self.hil_test
        out = json.dumps({'serial': 'U', 'speed': '480', 'tier': 1, 'passed': 0, 'failed': 1, 'notrun': 0,
                          'wedged': False, 'cases': [{'num': 1, 'status': 'HUNG'}], 'left_pending': left})
        h.patch(self, hil_util, 'run_cmd', lambda cmd, **kw: subprocess.CompletedProcess(cmd, 1, out.encode(), b''))
        h.patch(self, usb_observe, 'usb_scan', lambda **kw: [{'busport': '3-1', 'dir': '/x/3-1', 'serial': 'U'}])
        for name, value in (('USBTEST_SETTLE', 0), ('_current_fw', '/x/fw.bin'), ('skip_flash', False),
                            ('board_wedged', ''), ('board_pci', 'P'), ('board_pending', '')):
            h.patch(self, hil_test, name, value)
        self.assertEqual(hil_test.cleanup_pending(self.board), '')     # the provider's record lists nothing
        with self.assertRaises(hil_test.TestFail):
            hil_test.test_device_usbtest(self.board)

    def test_hil_test_latches_it_after_the_record_clears(self):
        self.device_usbtest({self.FLASHER['uid']: {'receipts': [], 'retained': [self.RECEIPT], 'unrecheckable': []}})
        self.assertIn('earlier in this run', self.hil_test.cleanup_pending(self.board))
        self.assertEqual(self.hil_test.pending_evidence(self.board, 'why'), {'receipts': [], 'retained': [self.RECEIPT]})

    def test_a_field_of_another_shape_latches_the_board_unrecheckable(self):
        self.device_usbtest(['not', 'evidence'])
        self.assertIn('earlier in this run', self.hil_test.cleanup_pending(self.board))
        self.assertEqual(self.hil_test.pending_evidence(self.board, 'why')['receipts'], [{'unrecheckable': (
            "an operation that left no receipt: usbtest.py left_pending of another shape: ['not', 'evidence']")}])


class OpenocdEspRoster(unittest.TestCase):
    """The roster lint is the provider's admission: the documented shape passes, a vid_pid,
    other args or a missing uid fail, in hil_test before any board is touched."""
    SHAPE = {'name': 'openocd_esp', 'uid': '30:ED:A0:00:00:01', 'args': '-f board/esp32p4-builtin.cfg'}
    RECOVER = {k: v for k, v in SHAPE.items() if k != 'uid'}   # a recovery entry reaches the primary's probe

    def test_the_documented_shape_is_admitted(self):
        self.assertEqual(hil_flash.openocd_esp_entry_problem(self.SHAPE), '')
        self.assertEqual(hil_flash.openocd_esp_entry_problem(
            {**self.SHAPE, 'args': '-f interface/esp_usb_jtag.cfg -f target/esp32p4.cfg'}), '')

    def test_a_vid_pid_or_other_args_are_refused(self):
        for bad in ({'vid_pid': '0x303a 0x1001'}, {'args': '-f board/esp32p4-builtin.cfg -c init'},
                    {'args': '-f interface/ftdi/esp32_devkitj_v1.cfg -f target/esp32p4.cfg'}, {'uid': ''}):
            with self.subTest(bad=bad):
                self.assertNotEqual(hil_flash.openocd_esp_entry_problem({**self.SHAPE, **bad}), '')
        self.assertIn('vid_pid', hil_flash.openocd_esp_entry_problem({**self.SHAPE, 'vid_pid': '0x303a 0x1001'}))

    def test_roster_openocd_esp_entries_are_admitted(self):
        for path, board in roster_flashers():
            for f in hil_flash.flashers(board, 'openocd_esp'):
                self.assertEqual(hil_flash.openocd_esp_entry_problem(f), '', f"{path}: {board['name']}")

    def test_hil_test_refuses_a_vid_pid_before_touching_a_board(self):
        self.assertIn('ERROR: openocd_esp flasher refused: b: openocd_esp takes no vid_pid',
                      hil_test_stdout(self, {'flasher': {**self.SHAPE, 'vid_pid': '0x303a 0x1001'}}))

    def test_an_entry_point_that_does_not_retain_the_lock_is_refused(self):
        jlink = BOARDS['jlink']
        for board in ({'flasher': self.SHAPE}, {'flasher': jlink, 'flasher_recover': self.SHAPE}):
            self.assertIn('does not declare retains_lock=True', hil_flash.openocd_esp_refused(board, retains_lock=False))
            with mock.patch.dict(os.environ, GITHUB_ACTIONS='true'):     # a CI job is admitted like any other caller
                self.assertEqual(hil_flash.openocd_esp_refused(board, retains_lock=True), '')
        self.assertEqual(hil_flash.openocd_esp_refused({'flasher': jlink}, retains_lock=False), '')


class HilTestRefusesAMalformedPin(unittest.TestCase):
    def test_before_touching_a_board(self):
        jlink = {'name': 'jlink', 'uid': 'S', 'args': '-device x'}
        bad = {'name': 'openocd', 'vid_pid': '0x1a86 0x8010 0x1a86', 'args': '-f interface/jlink.cfg'}
        for board in ({'flasher': {**bad, 'uid': 'S'}}, {'flasher': jlink, 'flasher_recover': bad}):
            with self.subTest(board=board):
                self.assertIn('vid_pid must be "0xVVVV 0xPPPP" pairs', hil_test_stdout(self, board))


class ProviderLoading(unittest.TestCase):
    """hil_util.provider() loads agentrc's hil_flash once per process, with its runner as
    `.hil_process`, and only on first use."""

    def test_one_instance_whose_runner_hil_util_wraps(self):
        p = hil_util.provider()
        self.assertIs(hil_util.provider(), p)
        scripts = Path(agentrc.identity()['root']) / 'skills/hil/scripts'
        self.assertEqual(Path(p.__file__).resolve(), (scripts / 'hil_flash.py').resolve())
        self.assertEqual(Path(p.hil_process.__file__).resolve(), (scripts / 'hil_process.py').resolve())
        seen = []
        with mock.patch.object(p.hil_process, 'run_cmd', lambda cmd, cwd, **kw: seen.append(cmd)):
            hil_util.run_cmd('true')
        self.assertEqual(seen, ['true'])

    def scratch(self, missing=None):
        """A tree holding the selector, the harness's bottom layer and hil_flash, and the agentrc this process
        loads staged as .agentrc/ without `missing` (None: nothing staged)."""
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        root = Path(td.name)
        for rel in [*(f'tools/{p.name}' for p in Path(REPO, 'tools').glob('*.py')),
                    *(f'test/hil/helper/{p.name}' for p in (HIL_DIR / 'helper').glob('*.py')),
                    'test/hil/hil_flash.py', 'test/hil/agentrc.json']:
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(Path(REPO, rel), root / rel)
        if missing is not None:
            agentrc.helper().stage(agentrc.identity(), root)
            if missing:
                (root / agentrc.STAGED / missing).unlink()
        return root

    def python(self, root, code, **env):
        """code in root, on a dev PC whose AGENTRC_DIR holds no agentrc unless env says otherwise."""
        env = {**{k: v for k, v in os.environ.items() if k not in ('CI', 'GITHUB_ACTIONS')},
               'AGENTRC_DIR': str(root / 'no-agentrc'), **env}
        return subprocess.run([sys.executable, '-c', 'import sys; sys.path[:0] = ["test/hil", "tools"]\n' + code],
                              cwd=root, env=env, capture_output=True, text=True, timeout=60)

    def test_selection_imports_where_os_has_no_getuid(self):
        # Windows: the openocd_esp work dir names the uid only when that backend runs
        r = self.python(self.scratch(None), 'import os\ndel os.getuid\nimport hil_flash\nprint("ok")\n')
        self.assertEqual((r.returncode, r.stdout), (0, 'ok\n'), r.stderr)

    def test_selection_runs_without_agentrc(self):
        r = self.python(self.scratch(None), (
            'import change_impact, hil_flash\n'
            'assert hil_flash.flash_primitive("JLink") is hil_flash.flash_jlink\n'
            'assert hil_flash.find_firmware("b", "device/cdc_msc", flasher="jlink") is None\n'
            'assert change_impact.ALL_TESTS["device"]\n'
            'print(sorted(m for m in sys.modules if "provider" in m or m.startswith("agentrc")))\n'))
        self.assertEqual((r.returncode, r.stdout), (0, '[]\n'), r.stderr)

    def test_a_missing_unfetched_or_incomplete_provider_refuses_before_any_tool_runs(self):
        code = ('import hil_flash\n'
                'from helper import hil_util\n'
                'for call in (hil_util.provider, lambda: hil_util.run_cmd("touch ran"),\n'
                '             lambda: hil_flash.reset_stlink({"flasher": {"name": "stlink", "uid": "S"}})):\n'
                '    try:\n'
                '        call()\n'
                '    except ImportError as e:\n'
                '        print(e)\n')
        cases = [(self.scratch(), {}, ('no usable agentrc at', agentrc.INSTALL)),
                 (self.scratch(), {'CI': 'true'}, (f'no usable agentrc at', agentrc.DEP, agentrc.FETCH))]
        # the bootstrap runs hil_load before agentrc_source checks the staged manifest
        cases += [(self.scratch(missing), {}, ('no usable agentrc at' if missing == agentrc.HIL_LOAD
                                               else f'staged agentrc {missing} is missing', 'stage the run again'))
                  for missing in PROVIDER_FILES]
        for root, env, why in cases:
            with self.subTest(why=why):
                r = self.python(root, code, **env)
                self.assertEqual(r.returncode, 0, r.stderr)
                lines = r.stdout.splitlines()
                self.assertEqual(len(lines), 3, r.stdout)
                for line in lines:
                    for text in why:
                        self.assertIn(text, line)
                self.assertFalse((root / 'ran').exists())

    def test_a_complete_provider_loads(self):
        for root, env in ((self.scratch(''), {'CI': 'true'}), (self.scratch(), {'AGENTRC_DIR': agentrc.identity()['root']})):
            with self.subTest(env=env):
                r = self.python(root, 'from helper import hil_util\nprint(hil_util.run_cmd("printf ok").stdout)\n', **env)
                self.assertEqual((r.returncode, r.stdout), (0, 'ok\n'), r.stderr)


class Rosters(unittest.TestCase):
    """The committed rosters, checked by the provider's rules."""

    def test_roster_vid_pid_pins_are_complete_pairs(self):
        # the provider refuses every openocd command over a malformed explicit pin
        for path, board in roster_flashers():
            for f in (board['flasher'], hil_flash.recover_flasher(board)):
                if 'vid_pid' in f:
                    self.assertTrue(hil_flash.valid_vid_pid(f['vid_pid']), f"{path}: {board['name']}")

    def test_roster_pyocd_entries_filter_vid_pid(self):
        # unfiltered, pyocd opens every CMSIS-DAP-class device on the rig (the provider's pyocd launcher)
        for path, board in roster_flashers():
            self.assertFalse(hil_flash.unfiltered_pyocd(board), f"{path}: {board['name']}")

    def test_roster_recover_entries_are_demonstrated_openocd_ones(self):
        """Every `flasher_recover` in a HIL config is openocd over the SAME probe as its jlink
        or lm4flash primary and dispatches. ek_tm4c123gxl's reset 3/3 and reflashed on ci.lan
        2026-10-06, only with its reset-assert-post sleep: without it hla's DEMCR write ~3 ms after
        SYSRESETREQ fails (0x7) and openocd returns rc 1 though the DUT reset. The 100 ms is
        empirical; the datasheet's software reset is ~2 us nominal and the debug registers stay
        reachable in reset, so the ICDI/hla path is the likely party (unverified). The jlink set is
        the boards whose reset over
        openocd+jlink was demonstrated on their roster's rig, and flash too wherever openocd can
        flash the part (ci.lan 2026-08-17, 2026-09-21, 2026-09-22 and 2026-10-02, tusb 2026-09-21 for
        lpcxpresso43s67). A new one is added only
        after the same demonstration. frdm_k64f is host-only, so usbtest never marks
        it; its entry serves a manual reset through the recovery flasher. Left out, and why: stm32f769disco (probe not on the rig to demonstrate).
        ra4m1_ek is reset-only (openocd 0ce743125 has no RA target cfg or flash driver): 20/20
        resets re-enumerated it and its wedge drill passed (2026-10-06); the ~80% seen 2026-09-22
        did not reproduce in 70 resets. ra6m5_ek is reset-only the same way (SYSRESETREQ is an
        internal MCU reset, RA6M5 UM 5.3.7): 20/20 resets re-enumerated it at 480 Mbps and 3/3
        wedge drills passed (ci.lan 2026-10-09). ra4m2_ek (hfp.json) is reset-only like ra4m1_ek:
        3/3 resets each re-enumerated the DUT (tusb 2026-11-17).
        mimxrt1064_evk is reset-only: openocd 0ce743125 has no target cfg and no flash driver for
        it (FlexSPI), so its entry declares a bare SWD DAP and Cortex-M target with SYSRESETREQ;
        3/3 resets each re-enumerated the DUT (2026-09-22). Same trade as
        nrf54lm20dk below. nrf54lm20dk's reset works (libjaylink 0.5.0 finds its PID 0x1069; 0.4.0 did
        not) but its reflash cannot: nrf54l.cfg declares no RRAM flash bank. Accepted trade:
        the entry arms in-run recovery (a reset) where JLinkExe allowed none; a wedge the reset
        does not clear stays wedged for the run. lpcxpresso55s69 is reset-only like mimxrt1064_evk
        (no LPC55 target cfg or flash driver in 0ce743125), its DAP pinned to DPIDR 0x6ba02477 and
        AP 0; SYSRESETREQ is a chip reset (UM11126 4.6.1) and libjaylink finds its LPCXpresso V2
        probe (PID 0x1024) from 0.4.0; 3/3 resets each re-enumerated the DUT (ci.lan 2026-10-17).
        max32666fthr's J-Link: 3/3 resets each re-enumerated the DUT and a reflash of cdc_msc verified
        and re-enumerated (ci.lan 2026-11-11).
        The STM32 entries empty
        their target's reset-init event: stm32f0x/f4x/l4x.cfg set `adapter speed 8000` there,
        these on-board J-Link probes cap at 4000 and fail even at 4000 (auto_probe failed, SWD
        parity mismatch; stm32f407disco and stm32f072disco, 2026-09-22), and `program` runs
        reset-init after anything the args set -- so no `adapter speed` can fix it, and one
        before the cfg is overridden anyway. `adapter speed` goes AFTER a target cfg that pins its
        own: lpc1xxx.cfg sets 10 kHz, which made lpcxpresso11u37's flash take 118 s. The LPC
        entries (lpc11xx, lpc40xx, lpc4357) keep verify off: openocd rewrites the vector checksum word
        the ELF lacks, so read-back never equals the image."""
        demonstrated = {'nrf52840dk', 'metro_m4_express', 'stm32f072disco',
                        'stm32f407disco', 'stm32l476disco', 'lpcxpresso11u37',
                        'ea4088_quickstart', 'nrf54lm20dk', 'nrf5340dk', 'frdm_k64f', 'mimxrt1064_evk',
                        'lpcxpresso43s67', 'ra4m2_ek',   # hfp.json, demonstrated on tusb
                        'ek_tm4c123gxl',
                        'ra4m1_ek', 'ra6m5_ek', 'lpcxpresso55s69', 'max32666fthr'}
        reset_only = {'mimxrt1064_evk': ('-f interface/jlink.cfg -c "transport select swd" -c "adapter speed 1000" '
                                         '-c "swd newdap rt1064 cpu -expected-id 0" '
                                         '-c "dap create rt1064.dap -chain-position rt1064.cpu" '
                                         '-c "target create rt1064.cpu cortex_m -dap rt1064.dap" '
                                         '-c "cortex_m reset_config sysresetreq"'),
                      'ra4m1_ek': ('-f interface/jlink.cfg -c "transport select swd" -c "adapter speed 1000" '
                                   '-c "swd newdap ra4m1 cpu -expected-id 0" '
                                   '-c "dap create ra4m1.dap -chain-position ra4m1.cpu" '
                                   '-c "target create ra4m1.cpu cortex_m -dap ra4m1.dap" '
                                   '-c "cortex_m reset_config sysresetreq"'),
                      'ra4m2_ek': ('-f interface/jlink.cfg -c "transport select swd" -c "adapter speed 1000" '
                                   '-c "swd newdap ra4m2 cpu -expected-id 0" '
                                   '-c "dap create ra4m2.dap -chain-position ra4m2.cpu" '
                                   '-c "target create ra4m2.cpu cortex_m -dap ra4m2.dap" '
                                   '-c "cortex_m reset_config sysresetreq"'),
                      'ra6m5_ek': ('-f interface/jlink.cfg -c "transport select swd" -c "adapter speed 1000" '
                                   '-c "swd newdap ra6m5 cpu -expected-id 0" '
                                   '-c "dap create ra6m5.dap -chain-position ra6m5.cpu" '
                                   '-c "target create ra6m5.cpu cortex_m -dap ra6m5.dap" '
                                   '-c "cortex_m reset_config sysresetreq"'),
                      'lpcxpresso55s69': ('-f interface/jlink.cfg -c "transport select swd" -c "adapter speed 1000" '
                                          '-c "swd newdap lpc55s69 cpu -expected-id 0x6ba02477" '
                                          '-c "dap create lpc55s69.dap -chain-position lpc55s69.cpu" '
                                          '-c "target create lpc55s69.cpu cortex_m -dap lpc55s69.dap -ap-num 0" '
                                          '-c "cortex_m reset_config sysresetreq"')}
        tm4c_args = ('-f interface/ti-icdi.cfg -c "transport select jtag" -c "set WORKAREASIZE 0x8000" '
                     '-c "set CHIPNAME tm4c123gh6pm" -f target/ti/stellaris.cfg -c "reset_config none" '
                     '-c "tm4c123gh6pm.cpu configure -event reset-assert-post {sleep 100}"')
        seen = set()
        for path, board in roster_flashers():
            if 'flasher_recover' not in board:
                continue
            prim, name = board['flasher'], board['name']
            seen.add(name)
            self.assertNotIn('uid', board['flasher_recover'], f'{name}: the probe is the primary\'s')
            rec = hil_flash.recover_flasher(board)
            self.assertEqual(rec['name'], 'openocd', name)
            self.assertEqual(rec['uid'], prim['uid'], name)
            self.assertTrue(hil_flash.convoy_safe(rec), name)
            if prim['name'] == 'lm4flash':
                self.assertEqual(rec['args'], tm4c_args)
            else:
                self.assertEqual(prim['name'], 'jlink', name)
                self.assertIn('interface/jlink.cfg', rec['args'], name)
                self.assertIn('transport select swd', rec['args'], name)
                stm32 = re.search(r'-f target/(stm32(?:f0|f4|l4)x)\.cfg', rec['args'])
                if name in reset_only:
                    self.assertEqual(rec['args'], reset_only[name])
                elif stm32:
                    override = f'-c "{stm32.group(1)}.cpu configure -event reset-init {{}}"'
                    self.assertIn(override, rec['args'], name)
                    self.assertGreater(rec['args'].index(override), stm32.start(), name)
                    self.assertNotIn('adapter speed', rec['args'], name)
                else:
                    self.assertIn('adapter speed', rec['args'], name)
                if name not in reset_only:
                    self.assertIn('-f target/', rec['args'], name)
            for fn in (f'flash_{rec["name"]}', f'reset_{rec["name"]}'):
                self.assertTrue(callable(getattr(hil_flash, fn, None)), f'{name}: {fn}')
            if hil_flash.reset_primitive(rec['name']) is None:   # recover_hang reflashes only then
                self.assertEqual(hil_flash.FLASHER_SUFFIX[rec['name']], hil_flash.FLASHER_SUFFIX[prim['name']],
                                 f'{name}: the recovery reflashes the artifact the primary flashed')
        self.assertEqual(seen, demonstrated)


class TestUsbtestRecoveryCoverage(unittest.TestCase):
    """A usbtest battery that hangs is recovered only through a convoy-safe recovery
    flasher (usbtest.recover_hang); every other board stays wedged for the rest of the run.
    So every board the roster runs usbtest on must have one."""

    # no convoy-safe recovery yet: ch32h417_r0's only reset is the WCH UART park magic, which needs the hung firmware
    # to still service its USART1
    PENDING = {'tinyusb.json': {'ch32h417_r0'}, 'hfp.json': set()}
    # a convoy-safe recovery flasher not yet demonstrated freeing a hung testusb on hardware
    UNPROVEN = {'tinyusb.json': {'adafruit_metro_esp32s3', 'espressif_p4_function_ev'}, 'hfp.json': set()}

    def test_every_usbtest_board_can_be_recovered(self):
        uncovered, eligible = {}, {}
        for name in self.PENDING:
            with open(os.path.join(REPO, 'test/hil', name)) as f:
                boards = hil_util.hil_boards().resolve_roster(json.load(f))['boards']
            usbtest = [b for b in boards if 'device/usbtest' in change_impact.board_tests(b)]
            uncovered[name] = {b['name'] for b in usbtest if not hil_flash.convoy_safe(hil_flash.recover_flasher(b))}
            eligible[name] = {b['name'] for b in usbtest} - uncovered[name]
        self.assertEqual(uncovered, self.PENDING)
        for name, boards in self.UNPROVEN.items():
            self.assertLessEqual(boards, eligible[name], name)


if __name__ == '__main__':
    unittest.main()
