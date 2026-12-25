#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# The pre-flash sweep for a testusb a cancelled or SIGKILLed run left in D state on a board's
# usbfs node (#4126), and for an MTP/USBTMC session child left alive holding it: /proc, sysfs and
# the udev database are temp trees, flashers are fakes.
# Run directly:
#   python3 test/hil/test/test_hil_wedge_sweep.py
import io
import os
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stdout
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

if sys.platform == 'win32':
    raise unittest.SkipTest("hil_test imports agentrc's rig harness (fcntl locks, process groups): POSIX only")

import usbtest_harness   # noqa: E402 - stubs pyserial before hil_test imports it
import hil_flash         # noqa: E402
import hil_test          # noqa: E402
import usbtest           # noqa: E402
from helper import hil_lock, usb_observe   # noqa: E402

NODE = '/dev/bus/usb/003/007'
TESTUSB_ARGV = ['testusb', '-A', NODE, '-D', NODE, '-t', '11', '-c', '256']

def session_argv(script, uid):
    return ['python3', f'/hil/{script}', '--uid', uid, '--timeout', '16', '--pidfile', '/tmp/mtp-session-x']


RESET_BOARD = {'name': 'b', 'uid': 'ABC123', 'flasher': {'name': 'jlink', 'uid': 'P'},
               'flasher_recover': {'name': 'openocd', 'args': '-f interface/jlink.cfg'}}


class FakeRig:
    """/proc, /sys/dev/char and /run/udev/data under one temp dir."""

    def __init__(self, test):
        tmp = tempfile.TemporaryDirectory()
        test.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for name, attr in (('proc', 'PROC_ROOT'), ('sys', 'SYS_DEV_CHAR'), ('udev', 'UDEV_DATA')):
            (self.root / name).mkdir()
            usbtest_harness.patch(test, usb_observe, attr, str(self.root / name))

    def process(self, pid, comm='testusb', state='D', argv=TESTUSB_ARGV, start='4242'):
        d = self.root / 'proc' / str(pid)
        d.mkdir(exist_ok=True)
        # fields 4..21 are filler; starttime is field 22
        (d / 'stat').write_text(f'{pid} ({comm}) {state} ' + ' '.join(['0'] * 18) + f' {start} 0 0\n')
        (d / 'cmdline').write_bytes(b'\0'.join(a.encode() for a in argv) + b'\0')

    def reap(self, pid):
        d = self.root / 'proc' / str(pid)
        for f in d.iterdir():
            f.unlink()
        d.rmdir()

    def device(self, bus=3, dev=7, serial='ABC123', udev_serial=None):
        devt = f'189:{(bus - 1) * 128 + dev - 1}'
        d = self.root / 'sys' / devt
        d.mkdir()
        if serial is not None:
            (d / 'serial').write_text(f'{serial}\n')
        if udev_serial is not None:
            (self.root / 'udev' / f'c{devt}').write_text(
                f'I:1\nE:ID_SERIAL=X_{udev_serial}\nE:ID_SERIAL_SHORT={udev_serial}\n')


class StraysOnBoard(unittest.TestCase):
    def setUp(self):
        self.rig = FakeRig(self)

    def test_matches_this_boards_node_only(self):
        self.rig.device(serial=None, udev_serial='abc123')
        self.rig.device(dev=8, serial='OTHER')
        self.rig.process(40)
        self.rig.process(41, argv=['testusb', '-D', '/dev/bus/usb/003/008', '-t', '1'])
        self.assertEqual([s['pid'] for s in usbtest.strays_on('ABC123')], [40])
        self.assertEqual([s['pid'] for s in usbtest.strays_on('other')], [41])
        self.assertEqual(usbtest.strays_on('NOPE'), [])

    def test_a_holder_of_a_gone_device_matches_nothing(self):
        self.rig.process(42)
        self.assertEqual(usbtest.strays_on('ABC123'), [])


class SurvivingSessions(unittest.TestCase):
    """An MTP/USBTMC session child an earlier run left alive, found from the --uid it was started with."""

    def setUp(self):
        self.rig = FakeRig(self)

    def test_matches_this_boards_live_session_only(self):
        self.rig.process(60, comm='python3', argv=session_argv('mtp_test.py', 'ABC123'))
        self.rig.process(61, comm='python3', state='S', argv=session_argv('usbtmc_test.py', 'OTHER'))
        self.rig.process(62, comm='python3', argv=['python3', '/hil/net_test.py', '--uid', 'ABC123'])
        self.rig.process(63, comm='python3', state='Z', argv=session_argv('mtp_test.py', 'ABC123'))
        self.rig.process(64, comm='python3', argv=['python3', '/hil/mtp_test.py', '--timeout', 'ABC123'])
        self.assertEqual(hil_test._surviving_sessions('ABC123'), ['mtp_test.py pid 60'])
        self.assertEqual(hil_test._surviving_sessions('OTHER'), ['usbtmc_test.py pid 61'])
        self.assertEqual(hil_test._surviving_sessions('NOPE'), [])

    def test_an_exited_leader_is_read_through_its_live_thread(self):
        # the Z leader serves an empty cmdline; the thread still in its ioctl serves the session's
        self.rig.process(70, comm='python3', state='Z', argv=[])
        task = self.rig.root / 'proc' / '70' / 'task' / '71'
        task.mkdir(parents=True)
        (task / 'stat').write_text('71 (python3) D ' + ' '.join(['0'] * 18) + ' 4243 0 0\n')
        (task / 'cmdline').write_bytes(b'\0'.join(a.encode() for a in session_argv('usbtmc_test.py', 'ABC123')))
        self.assertEqual(hil_test._surviving_sessions('ABC123'), ['usbtmc_test.py pid 70'])


class SurvivingSessionsOnProc(unittest.TestCase):
    @unittest.skipUnless(sys.platform.startswith('linux'), 'Linux /proc')
    def test_a_real_session_behind_an_exited_leader_is_found_until_reaped(self):
        uid = f'SURVIVOR-{os.getpid()}'
        child = ('import ctypes, threading, time\n'
                 'threading.Thread(target=time.sleep, args=(30,)).start()\n'
                 'ctypes.CDLL(None).pthread_exit(None)\n')
        p = subprocess.Popen([sys.executable, '-c', child, 'mtp_test.py', '--uid', uid])
        self.addCleanup(p.wait)
        self.addCleanup(p.kill)
        deadline = time.monotonic() + 10
        while (hil_test.session_child.proc_state_start(f'/proc/{p.pid}/stat') or ('',))[0] != 'Z':
            self.assertLess(time.monotonic(), deadline, 'the leader never exited')
            time.sleep(0.05)
        self.assertEqual(hil_test._surviving_sessions(uid), [f'mtp_test.py pid {p.pid}'])
        p.kill()
        p.wait()
        self.assertEqual(hil_test._surviving_sessions(uid), [], 'a reaped session holds nothing')


class RecoverStrays(unittest.TestCase):
    def setUp(self):
        self.rig = FakeRig(self)
        usbtest_harness.patch(self, usbtest, 'RECOVER_SETTLE', 0)
        usbtest_harness.patch(self, usbtest, 'RECOVER_REAP', 0.2)
        self.rig.process(50)
        self.strays = usb_observe.dstate_holders('testusb')
        self.resets = []

    def recover(self, board):
        with redirect_stdout(io.StringIO()):
            return usbtest.recover_strays(board, self.strays)

    def fake_reset(self, frees):
        def reset(board, timeout=None):
            self.resets.append((board['flasher'], timeout))
            if frees:
                self.rig.reap(50)
        usbtest_harness.patch(self, hil_flash, 'reset_primitive', lambda name: reset)

    def test_reset_through_the_recovery_flasher_frees_the_node(self):
        self.fake_reset(frees=True)
        self.assertEqual(self.recover(RESET_BOARD), '')
        flasher, timeout = self.resets[0]
        self.assertEqual(flasher['name'], 'openocd', 'the convoy-safe flasher_recover, not JLinkExe')
        self.assertEqual(flasher['uid'], 'P', "flasher_recover drives the primary's probe")
        self.assertEqual(timeout, usbtest.RECOVER_RESET_TIMEOUT)

    def test_a_reset_that_leaves_the_holder_reports_the_board_wedged(self):
        self.fake_reset(frees=False)
        why = self.recover(RESET_BOARD)
        self.assertIn('still in D state', why)
        self.assertIn('pid 50', why)

    def test_a_raising_reset_still_gets_its_reap_check(self):
        def boom(board, timeout=None):
            raise RuntimeError('probe gone')
        usbtest_harness.patch(self, hil_flash, 'reset_primitive', lambda name: boom)
        self.assertIn('still in D state', self.recover(RESET_BOARD))

    def test_no_convoy_safe_flasher_never_resets(self):
        self.fake_reset(frees=True)
        board = {'name': 'b', 'uid': 'ABC123', 'flasher': {'name': 'jlink', 'uid': 'P'}}
        self.assertIn('cannot deliver', self.recover(board))
        self.assertEqual(self.resets, [], 'JLinkExe would block on the held node and add a stray')

    def test_a_convoy_safe_flasher_without_reset_leaves_it_to_the_flash(self):
        board = {'name': 'b', 'uid': 'ABC123', 'flasher': {'name': 'esptool', 'uid': 'P'}}
        self.assertEqual(self.recover(board), '')


class TestBoardSweep(unittest.TestCase):
    """test_board runs the sweep before any flash, and a board it cannot free is skipped
    and counted rather than flashed into its held node."""

    def setUp(self):
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)
        p = lambda obj, name, value: usbtest_harness.patch(self, obj, name, value)  # noqa: E731
        p(hil_test, 'skip_flash', False)
        p(hil_test, 'shuffle_seed', None)
        p(hil_test, 'test_only', [])
        p(hil_test, 'board_test', {})
        p(hil_test, 'log_line', lambda msg: None)
        locks = tempfile.TemporaryDirectory()
        self.addCleanup(locks.cleanup)
        p(hil_lock, 'BOARD_LOCK_DIR', locks.name)
        p(hil_flash, 'probe_busy', lambda board: [])
        self.ran = []
        p(hil_test, 'test_example', lambda board, v, ex: self.ran.append(ex) or (0, 'pass', None))
        p(usbtest, 'strays_on', lambda serial: [{'pid': 1, 'start': '1', 'node': NODE}])
        p(hil_test, '_surviving_sessions', lambda uid: [])
        self.board = {'name': 'b', 'uid': 'ABC123', 'flasher': {'name': 'jlink', 'uid': 'P'},
                      'tests': {'only': ['device/cdc_msc']}}

    def test_an_unfreed_board_is_skipped_and_counted(self):
        usbtest_harness.patch(self, usbtest, 'recover_strays', lambda board, strays: 'b: held')
        name, err, failed, rows, _ = hil_test.test_board(self.board)
        self.assertEqual(err, 1, 'a board left wedged must fail the run')
        self.assertEqual(self.ran, [], 'no test and no park may flash into the held node')
        self.assertIn(hil_test.hil_report.WEDGED_CELL, rows[0][1])
        self.assertEqual(failed, [], 'the whole board re-runs')

    def test_a_freed_board_runs_as_usual(self):
        usbtest_harness.patch(self, usbtest, 'recover_strays', lambda board, strays: '')
        _, err, _, _, _ = hil_test.test_board(self.board)
        self.assertEqual(err, 0)
        self.assertEqual(self.ran, ['device/cdc_msc', 'device/board_test'])

    def test_a_surviving_session_of_an_earlier_run_is_skipped_and_counted(self):
        # the session outlived its SIGKILL, so that run withheld its park and ended; a freed stray changes nothing
        usbtest_harness.patch(self, hil_test, '_surviving_sessions',
                              lambda uid: ['mtp_test.py pid 7'] if uid == 'ABC123' else [])
        usbtest_harness.patch(self, usbtest, 'recover_strays', lambda board, strays: '')
        verdicts = []
        give_verdict = hil_test._give_verdict
        usbtest_harness.patch(self, hil_test, '_give_verdict', lambda task, board, parked, unrestored, exc: (
            verdicts.append(unrestored), give_verdict(task, board, parked, unrestored, exc)))
        name, err, failed, rows, _ = hil_test.test_board(self.board)
        self.assertEqual(self.ran, [], 'no test and no park may flash into the held node')
        self.assertEqual(err, 1, 'a board left wedged must fail the run')
        self.assertIn(hil_test.hil_report.WEDGED_CELL, rows[0][1])
        self.assertEqual(failed, [], 'the whole board re-runs')
        self.assertEqual(len(verdicts), 1)
        self.assertIn('mtp_test.py pid 7 of an earlier run holds the device', verdicts[0], 'the board is not restored')

    def test_a_stray_left_unswept_beside_a_pending_record_blocks_every_later_flash(self):
        # the earlier run's entry ends right after the stray check: the record reads '' from then on
        self.addCleanup(setattr, hil_test, 'board_pending', hil_test.board_pending)
        refusals = iter(['USJ P: an earlier run is not proven ended'])
        record = type('Record', (), {'pending_refusal': staticmethod(lambda serial: next(refusals, ''))})
        usbtest_harness.patch(self, hil_flash, 'openocd_esp_serial', lambda board: 'P')
        usbtest_harness.patch(self, hil_test.hil_util, 'openocd_esp', lambda: record)
        usbtest_harness.patch(self, usbtest, 'recover_strays', lambda board, strays: self.fail('swept'))
        verdicts = []
        give_verdict = hil_test._give_verdict
        usbtest_harness.patch(self, hil_test, '_give_verdict', lambda task, board, parked, unrestored, exc: (
            verdicts.append(unrestored), give_verdict(task, board, parked, unrestored, exc)))
        # two variants put a same-PID boundary park between the tests
        self.board['variant'] = [{'name': 'v1'}, {'name': 'v2'}]
        name, err, failed, rows, _ = hil_test.test_board(self.board)
        self.assertEqual(self.ran, [], 'no test, boundary park or final park may flash past the unswept stray')
        self.assertEqual(err, 1, 'the pending blocker alone')
        self.assertIn(hil_test.hil_report.CLEANUP_PENDING_CELL, rows[-1][1])
        self.assertEqual(len(verdicts), 1)
        self.assertIn('stray testusb not swept', verdicts[0], 'the board is not restored')

    def test_a_parsed_verdict_is_recorded_beside_its_cell(self):
        usbtest_harness.patch(self, usbtest, 'strays_on', lambda serial: [])
        self.board['tests'] = {'only': ['device/usbtest', 'device/cdc_msc']}
        usbtest_harness.patch(self, hil_test, 'test_example', lambda board, v, ex: {
            'device/usbtest': (1, 'final', '❌ 29/30'), 'device/cdc_msc': (1, 'fail', None)}.get(ex, (0, 'pass', None)))
        _, err, failed, rows, _ = hil_test.test_board(self.board)
        self.assertEqual(rows[0][1], {'device/usbtest': '❌ 29/30', 'device/cdc_msc': 'fail',
                                      hil_test.hil_report.FINAL_CELL: 'device/usbtest'})
        self.assertEqual((err, sorted(failed)), (2, ['device/cdc_msc', 'device/usbtest']))

    def test_skip_flash_runs_no_sweep(self):
        hil_test.skip_flash = True
        usbtest_harness.patch(self, usbtest, 'strays_on', lambda serial: self.fail('swept'))
        usbtest_harness.patch(self, hil_test, '_surviving_sessions', lambda uid: self.fail('swept'))
        hil_test.test_board(self.board)


if __name__ == '__main__':
    unittest.main()
