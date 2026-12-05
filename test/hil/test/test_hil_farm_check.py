#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# The farm check's tinyusb side: helper/farm_profile.py's verdicts and helper/hil_farm_check.py's
# wiring to agentrc's engine, with the bus, the flasher and the tracked runner faked and the
# engine's lock dir in a temp dir: no board, no ssh. Run directly:
#   python3 test/hil/test/test_hil_farm_check.py
import io
import json
import os
import runpy
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest
from contextlib import redirect_stderr
from pathlib import Path
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

if sys.platform == 'win32':
    raise unittest.SkipTest("the farm check takes agentrc's fcntl board locks: POSIX only")

from usbtest_harness import patch                  # noqa: E402 - stubs pyserial
import hil_flash                                   # noqa: E402
from helper import agentrc, farm_profile, hil_farm_check, hil_lock, hil_util   # noqa: E402
from test_hil_flash import fake_openocd_esp   # noqa: E402

BOARD = {'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd', 'uid': 'P'}}
STLINK = dict(BOARD, flasher={'name': 'stlink', 'uid': 'P'})
CONTACT = 'Device ID   : 0x413\n'
eng = hil_farm_check.load_engine()


def args(**kw):
    return types.SimpleNamespace(**{'verbose': False, **kw})


def op(rc=0, stdout='', stderr=None):
    return types.SimpleNamespace(returncode=rc, stdout=stdout, stderr=stderr)


def context(test, *cleanups, stdout=''):
    """The engine's own Context for BOARD, run_tracked faked: each run prints `stdout` and ends
    with the next of `cleanups` ('done' once they run out), and a recheck finds it unchanged.
    `calls` lists the runs."""
    queue, ends, calls = list(cleanups), {}, []

    def tracked(cmd, cwd=None, *, timeout, settle, state_dir, **kw):
        calls.append((cmd, cwd, timeout, kw))
        cleanup = queue.pop(0) if queue else 'done'
        r = subprocess.CompletedProcess(cmd, 0, stdout, None)
        r.cleanup, r.receipt = cleanup, None
        if cleanup != 'done':
            r.receipt = {'token': str(len(calls)), 'lock': '/nonexistent'}
            ends[r.receipt['token']] = cleanup
        return r
    patch(test, eng.hil_process, 'run_tracked', tracked)
    patch(test, eng.hil_process, 'recheck', lambda receipt: ends[receipt['token']])
    patch(test, eng, 'RECHECK_WAIT', 0)
    ctx = eng.Context(args(), '/nonexistent')
    ctx.calls = calls
    return ctx


def capture(fn):
    """(fn's return, stdout, stderr) at the fd level: the engine moves fd 1 under --json."""
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        sys.stdout.flush()
        sys.stderr.flush()
        saved = os.dup(1), os.dup(2)
        streams = sys.stdout, sys.stderr
        os.dup2(out.fileno(), 1)
        os.dup2(err.fileno(), 2)
        # onto the fds, whatever a test runner put in sys.stdout/stderr
        sys.stdout, sys.stderr = (open(fd, 'w', encoding='utf-8', closefd=False) for fd in (1, 2))
        try:
            code = fn()
        finally:
            sys.stdout.flush()
            sys.stderr.flush()
            sys.stdout, sys.stderr = streams
            os.dup2(saved[0], 1)
            os.dup2(saved[1], 2)
            os.close(saved[0])
            os.close(saved[1])
        out.seek(0)
        err.seek(0)
        return code, out.read().decode(), err.read().decode()


def runpy_helper():
    """helper/hil_lock.py's own namespace: imported, the module is agentrc's primitive. Run inside
    the helper package, whose agentrc it then imports: no helper/ on sys.path, no second agentrc."""
    return types.SimpleNamespace(**runpy.run_path(str(hil_util.TINYUSB_ROOT / 'test/hil/helper/hil_lock.py'),
                                                  run_name='helper._hil_lock_cli'))


class Busy(unittest.TestCase):
    def test_the_hook_is_the_batterys_own_busy_check(self):
        users = [{'pid': 7, 'cmd': 'openocd -c "adapter serial P"'}]
        seen = []
        patch(self, hil_flash, 'probe_busy', lambda board: seen.append(board) or users)
        self.assertIs(farm_profile.busy(BOARD), users)
        self.assertEqual(seen, [BOARD])

class Roster(unittest.TestCase):
    def test_a_rig_host_gets_its_roster(self):
        got = farm_profile.roster('ci', None, args())
        # from test/hil the bare name resolves against the cwd first: the same file either way
        self.assertEqual(Path(got['path']).resolve(), hil_util.TINYUSB_ROOT / 'test/hil/tinyusb.json')
        self.assertTrue(got['boards'])
        self.assertIsInstance(got['named_only'], list)

    def test_an_unknown_host_without_a_roster_is_refused(self):
        # no local.json fallback: a dev PC names its own
        with self.assertRaises(LookupError):
            farm_profile.roster('htpc', None, args())

    def test_an_explicit_roster_is_used_on_any_host(self):
        with tempfile.TemporaryDirectory() as td:
            cfg = Path(td, 'r.json')
            cfg.write_text(json.dumps({'boards': [BOARD], 'boards-skip': [dict(BOARD, name='parked')]}))
            got = farm_profile.roster('htpc', str(cfg), args())
        self.assertEqual((got['path'], [b['name'] for b in got['boards']], [b['name'] for b in got['named_only']]),
                         (str(cfg), ['b'], ['parked']))

    def test_the_probe_is_named_by_its_flasher(self):
        self.assertEqual(farm_profile.probe_name(BOARD), 'openocd')

    def test_a_registered_board_locks_as_agentrcs_name_for_it_and_hold_all_takes_that(self):
        probe, reg = next(iter(hil_util.hil_boards().registry().items()))
        entry = {'name': 'this-repos-name', 'uid': 'U', 'probe': probe}
        self.assertEqual((farm_profile.lock_name(entry), farm_profile.lock_name(BOARD)), (reg['name'], BOARD['name']))
        with tempfile.TemporaryDirectory() as td:
            cfg = Path(td, 'r.json')
            cfg.write_text(json.dumps({'boards': [BOARD], 'boards-skip': [entry]}))
            path, modules = list(sys.path), set(sys.modules)
            helper = runpy_helper()
            self.assertEqual((sys.path, set(sys.modules) - modules), (path, set()), 'the helper run leaked')
            self.assertEqual(helper.boards_from_config(str(cfg)), [BOARD['name'], reg['name']])

    def test_hold_all_reports_a_registry_refusal_as_one(self):
        with tempfile.TemporaryDirectory() as td:
            cfg = Path(td, 'r.json')
            cfg.write_text(json.dumps({'boards': [{'name': 'x', 'uid': 'U', 'probe': 'farm-check-unregistered'}]}))
            with redirect_stderr(io.StringIO()) as err, self.assertRaises(SystemExit):
                runpy_helper().boards_from_config(str(cfg))
        self.assertIn(f"cannot name the board locks of {cfg}: x: probe 'farm-check-unregistered' is not in agentrc",
                      err.getvalue())


class Probe(unittest.TestCase):
    def bus(self, devices):
        patch(self, farm_profile, 'scan_usb', lambda: {bp: {'serial': s, 'vidpid': vp} for bp, s, vp in devices})

    def candidates(self, uid, flasher='jlink'):
        return farm_profile.probe_candidates(dict(BOARD, flasher={'name': flasher, 'uid': uid}))

    def test_a_cafe_device_sharing_the_probe_serial_is_never_the_probe(self):
        # an Espressif USB-Serial-JTAG and its DUT share the MAC serial
        self.bus([('1-1', 'p', '303a:1001'), ('1-2', 'p', 'cafe:4001')])
        self.assertEqual(self.candidates('P'), ['1-1'])
        self.bus([('1-2', 'p', 'cafe:4001')])
        self.assertEqual(self.candidates('P'), [])

    def test_a_board_left_on_the_usbtest_firmware_is_never_its_own_probe(self):
        self.bus([('1-1', 'p', '303a:1001'), ('1-2', 'p', '0525:a4a0')])
        self.assertEqual(self.candidates('P'), ['1-1'])
        self.bus([('1-2', 'p', '0525:a4a0')])
        self.assertEqual(self.candidates('P'), [])

    def test_every_exact_match_is_returned_for_the_engine_to_refuse(self):
        self.bus([('1-2', '123', '1366:0101'), ('1-1', '123', '1366:0101'), ('1-3', '000123', '1366:0101')])
        self.assertEqual(self.candidates('123'), ['1-1', '1-2'])

    def test_a_zero_padded_jlink_serial_matches_only_without_an_exact_one(self):
        self.bus([('1-1', '000681295394', '1366:0101'), ('1-2', '0681295394', '1366:0101')])
        self.assertEqual(self.candidates('681295394'), ['1-1', '1-2'])
        self.assertEqual(self.candidates('0681295394'), ['1-2'])

    def test_an_all_zero_uid_never_matches_by_padding(self):
        self.bus([('1-1', '000000', '1366:0101'), ('1-2', '123456', '1366:0101')])
        self.assertEqual(self.candidates('0'), [])

    def test_a_port_uid_names_the_serial_less_adapter_at_its_busport(self):
        # ESP32-S2-Kaluga-1's FT2232 has no EEPROM, so openocd_esp names it port:<busport>
        self.bus([('21-1.3', None, '0403:6010'), ('21-1.4', '7cdfa100a60a', '303a:1001')])
        self.assertEqual(self.candidates('port:21-1.3', 'openocd_esp'), ['21-1.3'])
        self.bus([('21-1.4', '7cdfa100a60a', '303a:1001')])
        self.assertEqual(self.candidates('port:21-1.3', 'openocd_esp'), [])
        self.bus([('21-1.3', None, 'cafe:4001')])
        self.assertEqual(self.candidates('port:21-1.3', 'openocd_esp'), [])

    def test_port_any_names_every_serial_less_ftdi_adapter(self):
        self.bus([('21-1.3', None, '0403:6010'), ('5-4.4', '86666369', '0403:6010'), ('7-1', None, 'cafe:4001')])
        self.assertEqual(self.candidates('port:any', 'openocd_esp'), ['21-1.3'])
        self.assertEqual(self.candidates('port:any'), [])        # a port uid names nothing for another flasher
        self.bus([('5-4.4', '86666369', '0403:6010')])
        self.assertEqual(self.candidates('port:any', 'openocd_esp'), [])

    def test_the_scan_keeps_a_device_without_a_readable_serial(self):
        patch(self, farm_profile.usb_observe, 'usb_devices', lambda: [
            {'busport': '21-1.3', 'vid': '0403', 'pid': '6010'}, {'busport': '1-1', 'vid': '1366', 'pid': '0101'}])
        patch(self, farm_profile.usb_observe, 'usb_scan', lambda: [
            {'busport': '1-1', 'vid': '1366', 'pid': '0101', 'serial': '000681295394'}])
        self.assertEqual(farm_profile.scan_usb(), {'21-1.3': {'serial': None, 'vidpid': '0403:6010'},
                                                   '1-1': {'serial': '000681295394', 'vidpid': '1366:0101'}})


class Reset(unittest.TestCase):
    def test_a_reset_with_the_targets_answer_returns_its_operation(self):
        ctx = context(self, stdout=CONTACT)
        got = farm_profile.reset(ctx, STLINK)
        (cmd, _, timeout, kw), = ctx.calls
        self.assertEqual((cmd, timeout, kw['verbose']),
                         (['STM32_Programmer_CLI', '--connect', 'port=swd', 'sn=P', '--rst', '--go'],
                          hil_util.CMD_TIMEOUT, False))
        self.assertEqual((got.returncode, got.cleanup, len(got.attempts)), (0, 'done', 1))   # a provider Operation

    def test_a_reset_without_the_targets_answer_raises_with_its_operation(self):
        ctx = context(self, stdout='ST-LINK SN  : P\n')
        with self.assertRaises(RuntimeError) as cm:
            farm_profile.reset(ctx, STLINK)
        self.assertEqual(cm.exception.operation.returncode, 0)
        self.assertEqual(len(ctx.calls), 1)

    def test_a_failed_reset_is_returned_for_the_engine_to_fail(self):
        patch(self, hil_flash, 'reset_primitive', lambda name: lambda board, run: op(rc=1, stdout='Error: no target'))
        self.assertEqual(farm_profile.reset(context(self), STLINK).returncode, 1)

    def test_lm4flash_has_no_reset_and_starts_nothing(self):
        ctx = context(self)
        self.assertIsNone(farm_profile.reset(ctx, dict(BOARD, flasher={'name': 'lm4flash', 'uid': 'P'})))
        self.assertEqual(ctx.calls, [])

    def test_esptool_resets_through_the_providers_rom_loader_on_its_port(self):
        seen = []

        def reset_esptool(flasher, *, port, timeout, run):
            seen.append((flasher['uid'], port, timeout))
            return run(['esptool', '-p', port, 'chip_id'], timeout=timeout)
        real = hil_util.provider()
        fake = types.SimpleNamespace(reset_esptool=reset_esptool, reset_problem=real.reset_problem,
                                     hil_process=real.hil_process,
                                     esptool_port=lambda uid: f'/dev/serial/by-id/usb-x_{uid}-if00')
        patch(self, hil_util, 'provider', lambda: fake)
        ctx = context(self, stdout='Hard resetting via RTS pin...\n')
        got = farm_profile.reset(ctx, dict(BOARD, flasher={'name': 'esptool', 'uid': 'E', 'args': ''}))
        self.assertEqual(seen, [('E', '/dev/serial/by-id/usb-x_E-if00', hil_util.CMD_TIMEOUT)])
        self.assertEqual((got.returncode, len(ctx.calls)), (0, 1))
        self.assertIsNone(hil_flash.reset_primitive('esptool'), "hil_test's console callers keep no esptool reset")


class RunPlumbing(unittest.TestCase):
    """tinyusb's hil_flash adapters take a keyword-only run=, which the profile fills with ctx.run;
    without one they keep hil_util.run_cmd, read per call."""

    def test_every_adapter_but_openocd_esp_hands_its_run_to_the_provider(self):
        calls = []

        class Provider:
            esptool_port = staticmethod(lambda uid: '/dev/ttyX')
            esptool_runtime = staticmethod(lambda: {'exe': 'esptool', 'version': '9.9.9'})
            jlink_problem = esptool_problem = staticmethod(lambda *a: '')

            def __getattr__(self, name):
                return lambda *a, **kw: calls.append((name, kw['run'])) or subprocess.CompletedProcess(name, 0)
        patch(self, hil_util, 'provider', Provider)
        hil_flash.esptool_runtime.cache_clear()
        self.addCleanup(hil_flash.esptool_runtime.cache_clear)
        patch(self, hil_flash, '_idf_target', lambda fw_dir: 'esp32s3')
        mine = object()
        board = {'name': 'b', 'flasher': {'name': 'x', 'uid': 'P', 'args': ''}}
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / 'flash_args').write_text('0x0 fw.bin')
            for name in ('jlink', 'stlink', 'openocd', 'lm4flash', 'pyocd', 'esptool'):
                for fn in (hil_flash.flash_primitive(name), hil_flash.reset_primitive(name)):
                    if fn is None:
                        continue
                    a = (str(Path(td) / 'fw.bin'),) if fn.__name__.startswith('flash_') else ()
                    calls.clear()
                    fn(board, *a, run=mine)
                    fn(board, *a)
                    self.assertEqual(calls, [(fn.__name__, mine), (fn.__name__, hil_util.run_cmd)], fn.__name__)
        # openocd_esp's server is the provider's session: run= reaches only its esptool children (test_hil_flash)


class Launcher(unittest.TestCase):
    def test_the_engine_is_the_loaded_agentrcs(self):
        self.assertEqual(Path(eng.__file__), Path(agentrc.identity()['root']) / 'skills/hil/scripts/hil_farm_check.py')
        self.assertEqual(eng.REASON, 'farm_check')
        self.assertIsNone(eng._lock_api_problem(hil_lock))

    def test_the_profile_and_lock_module_are_passed_and_the_exit_status_passed_through(self):
        for code in (0, 1, 2, 4):
            calls = []
            fake = types.SimpleNamespace(main=lambda profile, argv, lock_module: calls.append(
                (profile, argv, lock_module)) or code)
            patch(self, hil_farm_check, 'load_engine', lambda: fake)
            self.assertEqual(hil_farm_check.main(['-b', 'x']), code)
            self.assertEqual(calls, [(farm_profile, ['-b', 'x'], hil_lock)])

    def test_an_engine_that_cannot_load_refuses(self):
        def missing():
            raise ImportError('no usable agentrc at X')
        patch(self, hil_farm_check, 'load_engine', missing)
        code, out, err = capture(lambda: hil_farm_check.main([]))
        self.assertEqual((code, out), (2, ''))
        self.assertIn('no usable agentrc at X', err)


class EngineFixture(unittest.TestCase):
    """The real engine with this profile and tinyusb's own hil_lock, its lock dir and the state
    dir in a temp dir, the bus faked."""

    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.d = Path(td.name)
        self.state = self.d / 'state'
        self.state.mkdir(mode=0o700)
        self.cfg = self.d / 'roster.json'
        self.roster(STLINK)
        patch(self, hil_lock, 'BOARD_LOCK_DIR', str(self.d / 'locks'))
        patch(self, eng, 'RECHECK_WAIT', 0)
        patch(self, farm_profile, 'scan_usb', lambda: {'1-1': {'serial': 'p', 'vidpid': '0483:374b'}})
        patch(self, hil_flash, 'probe_busy', lambda board: [])   # the engine's busy check: never this host's /proc

    def roster(self, board):
        self.cfg.write_text(json.dumps({'boards': [board]}))

    def run_engine(self, *argv, host='htpc'):
        code, out, _ = capture(lambda: eng.main(farm_profile, ['--json', *argv, str(self.cfg)],
                                                state_dir=str(self.state), host=host, lock_module=hil_lock))
        return code, json.loads(out)


class EngineWithProfile(EngineFixture):
    """run_tracked faked: each run prints self.out and exits self.rc."""

    def setUp(self):
        super().setUp()
        patch(self, eng.hil_process, 'run_tracked', self.tracked)
        self.ran, self.out, self.rc = [], CONTACT, 0

    def tracked(self, cmd, cwd=None, *, timeout, settle, state_dir, **kw):
        self.assertEqual(state_dir, str(self.state))
        self.ran.append(cmd[0])
        r = subprocess.CompletedProcess(cmd, self.rc, self.out, None)
        r.cleanup, r.receipt = 'done', None
        return r

    def test_a_board_its_probe_resets_is_ok_and_released(self):
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['status'], r['probe'], r['location'], r['coverage'], self.ran),
                         (0, 'ok', '✅ stlink', '1-1', 'reset-attempted', ['STM32_Programmer_CLI']))
        self.assertEqual((len(r['operations']), r['cleanup']['result'], r['cleanup']['released']), (1, 'released', True))
        self.assertIsNone(hil_lock.read_record('b'))   # no record: free

    def test_a_reset_that_shows_no_target_fails_and_still_releases(self):
        for out, rc, note in (('ST-LINK SN  : P\n', 0, 'no line shows the target answering'),
                              ('Error: No STM32 target found!\n', 1, 'reset rc=1: Error: No STM32 target found!')):
            with self.subTest(rc=rc):
                self.out, self.rc = out, rc
                code, doc = self.run_engine()
                r, = doc['rows']
                self.assertEqual((code, r['status'], len(r['operations']), r['cleanup']['released']),
                                 (1, 'failed', 1, True))
                self.assertIn(note, r['note'][-1])

    def test_a_jlink_reset_judged_incomplete_fails_with_the_reason_and_the_raw_exit(self):
        self.roster(dict(BOARD, flasher={'name': 'jlink', 'uid': 'P', 'args': '-device x'}))
        self.out = ('J-Link>halt\nPC = 00000000, CycleCnt = 00000000\nJ-Link>r\nReset delay: 0 ms\nJ-Link>go\n'
                    'J-Link>exit\nScript processing completed.\n')
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['status'], r['cleanup']['released'], self.ran), (1, 'failed', True, ['JLinkExe']))
        self.assertIn("'r' did not complete", r['note'][-1])
        (o,) = r['operations']
        self.assertEqual((o['returncode'], [a['returncode'] for a in o['attempts']]), (1, [0]))

    def test_an_lm4flash_board_is_unsupported_and_untouched(self):
        self.roster(dict(BOARD, flasher={'name': 'lm4flash', 'uid': 'P'}))
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['status'], r['coverage'], self.ran), (0, 'unsupported', 'unsupported', []))
        self.assertIsNone(hil_lock.read_record('b'))

    def test_a_held_board_is_locked_with_its_probe_shown(self):
        fh = hil_lock.take_board_lock('b', 'hil_test.py')
        self.addCleanup(fh.close)
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['status'], r['probe'], self.ran), (0, 'locked', '✅ stlink', []))

    def test_a_missing_probe_fails_before_any_lock(self):
        patch(self, farm_profile, 'scan_usb', lambda: {'1-1': {'serial': 'p', 'vidpid': 'cafe:4001'}})
        patch(self, hil_lock, 'take_board_lock', lambda *a, **kw: self.fail('locked'))
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['status'], r['probe'], r['coverage'], self.ran),
                         (1, 'failed', '❌ stlink', 'reset-not-attempted', []))

    def test_an_unknown_host_is_refused_before_any_board(self):
        code, out, err = capture(lambda: eng.main(farm_profile, ['--json'], state_dir=str(self.state), host='htpc',
                                                  lock_module=hil_lock))
        self.assertEqual((code, out, self.ran), (2, '', []))
        self.assertIn('host htpc has no roster here', err)

    def test_the_removed_flags_are_refused(self):
        for flag in ('--scan-only', '--no-park', '-B'):
            with self.subTest(flag=flag), self.assertRaises(SystemExit):
                capture(lambda: eng.main(farm_profile, [flag, 'x', str(self.cfg)], state_dir=str(self.state),
                                         host='htpc', lock_module=hil_lock))
        self.assertEqual(self.ran, [])


class Retain(unittest.TestCase):
    """_retain: what the provider's pending_entries (and this run's hil_flash.left_pending) hold open
    for the board's USJ joins the engine's ledger once, so nothing more starts on the board and its
    task ends failed with that evidence: a session retained; a tracked child, once the provider's
    recheck leaves it open past the wait, an unreceipted entry or an unreadable record as a run
    without a receipt, never one the engine rechecks and tidies."""
    TRACKED = {'token': 't', 'supervisor': {'pid': 1, 'start': '1', 'lock': [1, 2]}, 'lock': '/s/r.lock',
               'record': '/s/r.json', 'log': '/s/r.log', 'survivors': None}

    def setUp(self):
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        patch(self, hil_lock, 'BOARD_LOCK_DIR', td.name)
        self.oe = fake_openocd_esp(self, td.name)
        self.board = dict(BOARD, flasher={'name': 'openocd_esp', 'uid': '30:ED:A0:E0:C9:02',
                                          'args': '-f board/esp32p4-builtin.cfg'})
        self.pending = self.oe.pending(self.board['flasher']['uid'])

    def test_a_pending_session_stops_the_reservation(self):
        ctx = context(self)
        farm_profile._retain(ctx, self.board)
        farm_profile._retain(ctx, BOARD)                  # no openocd_esp flasher: no record read
        self.assertEqual(ctx.ledger, [])
        self.pending.add([{'receipt': '/x/receipt.json'}])
        farm_profile._retain(ctx, self.board)
        farm_profile._retain(ctx, self.board)
        self.assertEqual(ctx.ledger, [{'cmd': 'openocd_esp session, receipt /x/receipt.json', 'cleanup': 'pending',
                                       'receipt': None, 'retained': ['/x/receipt.json']}])
        with self.assertRaises(eng.Outstanding):
            ctx.run(['reset'], timeout=1)
        self.assertEqual(ctx.calls, [])

    def test_a_sessions_native_record_is_retained_as_openocd_evidence(self):
        # the provider's Session.operation keeps its record when the receipt file could not be written
        ctx = context(self)
        native = {'pid': 4242, 'startTime': '99', 'argv': ['openocd'], 'ports': [None, None, 6666], 'token': 'x',
                  'log': '/w/openocd.log', 'closed': False, 'tool': 'hil_openocd_esp', 'init': 'ok', 'submitted': 3}
        self.pending.add([{'receipt': native}])
        farm_profile._retain(ctx, self.board)
        self.assertEqual(ctx.ledger, [{'cmd': 'openocd_esp session pid 4242 start 99, receipt file unwritten, '
                                              'log /w/openocd.log',
                                       'cleanup': 'pending', 'receipt': None, 'retained': [native]}])

    def test_a_tracked_child_left_open_is_an_entry_the_engine_never_rechecks(self):
        ctx = context(self)
        patch(self, eng.hil_process, 'recheck', lambda receipt: 'pending')
        patch(self, eng.hil_process, 'tidy', lambda receipt: self.fail(f'tidied {receipt}'))
        self.pending.add([{'receipt': self.TRACKED}])
        farm_profile._retain(ctx, self.board)
        farm_profile._retain(ctx, self.board)
        self.assertEqual(ctx.ledger, [{'cmd': 'esptool child, record /s/r.json', 'cleanup': 'pending',
                                       'receipt': None}])
        with self.assertRaises(eng.Outstanding):
            ctx.run(['reset'], timeout=1)

    def live_child(self):
        """(receipt, end) of a real run_tracked esptool stand-in that runs until end(), listed in the
        USJ's pending record as read_security lists a child its call left open. The call that started
        it never tidies it (tidy patched for its lifetime), as one that returned it pending."""
        state = Path(self.pending.path).parent / 'state'
        state.mkdir(mode=0o700)
        go = state / 'go'
        cmd = [sys.executable, '-c', f'import os, time\nwhile not os.path.exists({str(go)!r}): time.sleep(0.02)']
        untidied = mock.patch.object(eng.hil_process, 'tidy', lambda receipt: None)
        untidied.start()
        call = threading.Thread(target=eng.hil_process.run_tracked, args=(cmd,),
                                kwargs={'timeout': 30, 'settle': 0, 'state_dir': str(state)})
        call.start()
        receipt = None

        def end():
            go.touch()
            call.join()
            # the supervisor holds its lock a moment past its report
            deadline = time.monotonic() + 10
            while receipt and eng.hil_process.recheck(receipt) == 'pending' and time.monotonic() < deadline:
                time.sleep(0.01)
            untidied.stop()
        self.addCleanup(lambda: go.exists() or end())
        for _ in range(500):
            _, found = eng.hil_process.recheck_dir(str(state))
            if found and 'unrecheckable' not in found[0]:
                break
            time.sleep(0.01)
        receipt, = found
        self.pending.add([{'receipt': receipt}])
        return receipt, end

    def test_a_child_ending_after_retain_leaves_its_usj_admitted(self):
        receipt, end = self.live_child()
        patch(self, eng, 'RECHECK_WAIT', 0)
        ctx = eng.Context(args(), str(Path(receipt['lock']).parent))
        farm_profile._retain(ctx, self.board)
        end()
        self.assertEqual([e['cleanup'] for e in ctx.open_runs()], ['pending'])   # the real recheck and tidy
        self.assertTrue(all(Path(receipt[k]).exists() for k in ('lock', 'record', 'log')))
        self.assertEqual(self.oe.pending_refusal(self.board['flasher']['uid']), '')

    def test_a_child_ending_within_the_wait_leaves_nothing_open(self):
        receipt, end = self.live_child()
        patch(self, eng, 'RECHECK_WAIT', 30)
        ctx = eng.Context(args(), str(Path(receipt['lock']).parent))
        timer = threading.Timer(0.3, end)
        timer.start()
        self.addCleanup(timer.join)
        farm_profile._retain(ctx, self.board)
        self.assertEqual((ctx.ledger, ctx.open_runs()), ([], []))
        timer.join()
        self.assertEqual(self.oe.pending_refusal(self.board['flasher']['uid']), '')

    def test_an_unreceipted_entry_or_an_unreadable_record_stays_open(self):
        for name, setup in (('unreceipted', lambda: self.pending.add(
                                [{'receipt': {'unreceipted': 'read_security: cleanup unknown', 'serial': 's'}}])),
                            ('unreadable', lambda: Path(self.pending.path).write_text('{not json'))):
            with self.subTest(name):
                ctx = context(self)
                setup()
                farm_profile._retain(ctx, self.board)
                (entry,) = ctx.ledger
                self.assertEqual((entry['cleanup'], entry['receipt']), ('unknown', None))
                self.assertIn('left no receipt' if name == 'unreceipted' else 'unreadable', entry['cmd'])
                self.assertEqual(len(ctx.open_runs()), 1)
                self.pending.clear(lambda e: False, note='test')


class EngineOpenocdEsp(EngineFixture):
    """An openocd_esp board through the engine: a reset session ended `done` leaves the board
    released, and one the provider left running (listed in its pending record, as the fake's
    latch does) stops the board, logs the receipt and releases the lock with the cleanup
    unproven; a record that still lists it refuses the next check's reset (the fake refuses as
    the provider's _admit_session and pending_refusal do)."""

    def setUp(self):
        super().setUp()
        self.RECEIPT = str(self.d / 'receipt.json')
        patch(self, eng.hil_process, 'run_tracked', lambda *a, **kw: self.fail('ran a tracked child'))
        self.board = dict(BOARD, flasher={'name': 'openocd_esp', 'uid': '30:ED:A0:E0:C9:02',
                                          'args': '-f board/esp32p4-builtin.cfg'})
        self.roster(self.board)
        patch(self, farm_profile, 'scan_usb', lambda: {'1-4': {'serial': '30:ed:a0:e0:c9:02', 'vidpid': '303a:1001'}})
        real = hil_util.openocd_esp()
        patch(self, hil_flash, 'OPENOCD_ESP_DIR', self.d / 'openocd_esp')
        self.sessions, self.outcomes = [], []
        serial = self.board['flasher']['uid']

        def reset(flasher, *, retains_lock, **kw):
            self.assertIs(retains_lock, True)
            real._admit_session(retains_lock)
            if why := real.pending_refusal(serial):
                raise RuntimeError(why)
            self.sessions.append('reset')
            cleanup = self.outcomes.pop(0) if self.outcomes else 'done'
            if isinstance(cleanup, BaseException):
                cleanup.operation = types.SimpleNamespace(cleanup='pending', receipts=(self.RECEIPT,))
                real.latch(serial, cleanup.operation, 'test reset')
                raise cleanup
            op = types.SimpleNamespace(
                returncode=0 if cleanup == 'done' else 1, stdout='', stderr=None, cleanup=cleanup,
                receipts=(self.RECEIPT,) if cleanup == 'pending' else (),
                session={'failure': 'reset run failed', 'log': '/x/openocd.log', 'dir': str(self.d / 'none')})
            real.latch(serial, op, 'test reset')
            return op
        fake_openocd_esp(self, self.d / 'locks', reset_openocd_esp=reset)
        self.real = real

    def test_a_done_session_is_ok_and_released(self):
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['status'], r['cleanup']['result'], r['cleanup']['released'], self.sessions),
                         (0, 'ok', 'released', True, ['reset']))
        self.assertIsNone(hil_lock.read_record('b'))

    def assert_released_with_failure(self, r):
        self.assertEqual(self.sessions, ['reset'])
        self.assertEqual((r['status'], r['coverage'], r['cleanup']['released']), ('blocked', 'blocked-after', True))
        self.assertTrue(any(self.RECEIPT in e for e in r['cleanup']['evidence']), r['cleanup'])
        self.assertIsNone(hil_lock.read_record('b'))
        fh = hil_lock.take_board_lock('b', 'peer')
        try:
            failure, = fh.cleanup_failures
            self.assertIn(self.RECEIPT, failure['detail'])
            self.assertEqual((r['cleanup']['retained'], failure['retained']), ([self.RECEIPT], [self.RECEIPT]))
        finally:
            hil_lock.release_board_lock(fh)

    def test_a_session_left_running_is_logged_and_the_lock_released(self):
        self.outcomes = ['pending']
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['check_status']), (4, 'failed'))
        self.assert_released_with_failure(r)
        code, doc = self.run_engine()                     # the record still lists it: no second session
        self.assertEqual(self.sessions, ['reset'])
        self.assertIn(self.RECEIPT, json.dumps(doc['rows'][0]))

    def test_one_left_running_by_a_raising_reset_is_logged_the_same_way(self):
        self.outcomes = [RuntimeError('interrupted mid-session')]
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual(code, 4)
        self.assert_released_with_failure(r)

    def test_the_next_check_reports_the_open_cleanup_failure(self):
        failure = hil_lock.log_cleanup_failure('b', 'earlier', detail='old session', retained=[self.RECEIPT])
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual((code, r['status']), (0, 'ok'))
        self.assertEqual(r['previousCleanupFailure'], failure)

    def test_a_tracked_or_unreadable_entry_fails_the_cleanup_with_its_evidence(self):
        tracked = dict(Retain.TRACKED)
        serial = self.board['flasher']['uid']
        patch(self, eng.hil_process, 'recheck', lambda receipt: 'pending')
        for name, setup, want in (
                ('tracked', lambda: self.real.pending(serial).add([{'receipt': tracked}]),
                 [{'unrecheckable': ['esptool child, record /s/r.json']}]),
                ('unreadable', lambda: Path(self.real.pending(serial).path).write_text('{not json'), None)):
            with self.subTest(name):
                setup()
                code, doc = self.run_engine()
                r, = doc['rows']
                self.assertEqual((r['cleanup']['result'], r['cleanup']['released'], self.sessions),
                                 ('unresolved', True, []))
                fh = hil_lock.take_board_lock('b', 'peer')
                try:
                    failure = fh.cleanup_failures[-1]
                finally:
                    hil_lock.release_board_lock(fh)
                if want:
                    self.assertEqual(failure['receipts'], want)
                else:
                    (marker,) = failure['receipts']
                    self.assertIn('unreadable', json.dumps(marker))
                self.real.pending(serial).clear(lambda e: False, note='test')
                hil_lock.resolve_restored('b', fh.cleanup_failures, evidence='test')


class RealProcessChain(EngineFixture):
    """profile -> tinyusb's hil_flash adapter -> agentrc's provider -> the real run_tracked: a
    fake STM32_Programmer_CLI on PATH logs its call and prints the device it reached."""

    def setUp(self):
        super().setUp()
        bin_dir = self.d / 'bin'
        bin_dir.mkdir()
        self.log = self.d / 'reset.log'
        tool = bin_dir / 'STM32_Programmer_CLI'
        tool.write_text(f'#!/bin/sh\necho "$*" >> {self.log}\necho "Device ID   : 0x413"\n')
        tool.chmod(0o755)
        env = mock.patch.dict(os.environ, PATH=f'{bin_dir}{os.pathsep}{os.environ["PATH"]}')
        env.start()
        self.addCleanup(env.stop)

    def test_a_real_reset_process_through_the_tracked_runner_is_ok_and_released(self):
        code, doc = self.run_engine()
        r, = doc['rows']
        self.assertEqual(self.log.read_text().split(), ['--connect', 'port=swd', 'sn=P', '--rst', '--go'])
        self.assertEqual((code, r['status'], r['cleanup']['result'], r['cleanup']['released']), (0, 'ok', 'released', True))
        self.assertEqual([o['cleanup'] for o in r['operations']], ['done'])
        self.assertIsNone(hil_lock.read_record('b'))
        self.assertEqual(sorted(p.name for p in self.state.iterdir()), [])   # proven receipts are tidied


if __name__ == '__main__':
    unittest.main()
