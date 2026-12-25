#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Unit tests proving hil_test's storage and MTP helpers cannot hang the worker: a
# wedged device blocks the call in D state forever (child process or in-process ioctl),
# so these paths go through a bounded runner. Fakes stand in for the wedge (a real one
# cannot be manufactured on demand): a PATH-injected `dd` script and a
# PYTHONPATH-injected `pymtp` module, each with a mode that blocks forever.
# Scope: the disk read, the gio unmount, the libmtp session, the arecord/iperf reaps, and the
# printer read (a process now, via run_alongside, so a killed reader takes its fd with
# it -- usblp allows ONE opener, and a blocked thread kept the node for the worker's life).
# Known residue (unbounded, backstopped only by the pool guard): hid open/write and
# midi's read(64).
#
# hil_test imports pyserial, which GitHub's bare pre-commit runner does not have — so
# an inert serial module is stubbed into sys.modules BEFORE the import (nothing here
# exercises serial paths). MTP traffic never touches hil_test: it all goes through the
# mtp_test.py subprocess, which gets the fake pymtp via PYTHONPATH.
# Run directly:
#   python3 test/hil/test/test_hil_bounded.py
import io
import json
import os
import re
import shlex
import shutil
import stat
import signal
import subprocess
import sys
import threading
from contextlib import redirect_stderr, redirect_stdout
import time
import types
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import mock

TEST_DIR = os.path.dirname(os.path.abspath(__file__))
# the modules under test live in the parent dir (test/hil), not here
sys.path.insert(0, os.path.dirname(TEST_DIR))

if sys.platform == 'win32':
    raise unittest.SkipTest("hil_test imports agentrc's rig harness (fcntl locks, process groups): POSIX only")

import usbtest_harness
import hil_flash
import hil_test
import session_child


def write_script(path: Path, body: str) -> None:
    path.write_text('#!/bin/sh\n' + body + '\n')
    path.chmod(path.stat().st_mode | stat.S_IEXEC)


def no_settle(case):
    """Zero test_device_usbtest's post-flash settle for one test.

    Real hardware needs it -- the enumeration can bounce once after a flash, and on
    dual-port parts the stale same-serial node lingers. A fake rig has neither, and ten
    tests drive that path, so leaving it real cost 30s of every suite run.
    """
    case.addCleanup(setattr, hil_test, 'USBTEST_SETTLE', hil_test.USBTEST_SETTLE)
    hil_test.USBTEST_SETTLE = 0


def run_bounded(fn, timeout: float):
    """Run fn in a daemon thread; return (finished, exception). A still-running thread is
    the hang under test — leave it to die with the interpreter."""
    exc = []

    def wrapper():
        try:
            fn()
        except BaseException as e:  # noqa: BLE001 - tests inspect the exception
            exc.append(e)

    t = threading.Thread(target=wrapper, daemon=True)
    t.start()
    t.join(timeout)
    return not t.is_alive(), exc[0] if exc else None


def example_disk(files: dict) -> bytes:
    """The disk of device/cdc_msc and device/msc_dual_lun (their msc_disk*.c): a boot sector, one FAT12 sector, one
    root directory sector after its volume label, then one cluster per file."""
    disk = bytearray(16 * 512)
    disk[11:24] = bytes.fromhex('00020101000110001000f80100')
    disk[510:512] = b'\x55\xaa'
    disk[512:517] = b'\xf8\xff\xff\xff\x0f'
    disk[1024:1036] = b'TinyUSB MSC\x08'
    for i, (name, data) in enumerate(files.items()):
        entry = name + b'\x20' + bytes(14) + (i + 2).to_bytes(2, 'little') + len(data).to_bytes(4, 'little')
        disk[1056 + 32 * i:1088 + 32 * i] = entry
        disk[1536 + 512 * i:1536 + 512 * i + len(data)] = data
    return bytes(disk)


README = b'README  TXT'


class Fat12File(unittest.TestCase):
    def patched(self, at, data):
        disk = bytearray(example_disk({README: b'hello'}))
        disk[at:at + len(data)] = data
        return bytes(disk)

    def test_reads_each_example_name(self):
        disk = example_disk({README: b'R\xffEADME', b'README1 TXT': b'one'})
        self.assertEqual(hil_test.fat12_file(disk, 'README.TXT'), b'R\xffEADME')
        self.assertEqual(hil_test.fat12_file(disk, 'README1.TXT'), b'one')

    def test_skips_the_long_name_entry_that_mtools_writes_out_of_bounds_on(self):
        disk = self.patched(1024, b'\x40' + b'A' * 10 + b'\x0f\0\0' + b'A' * 12 + b'\0\0' + b'A' * 4)
        self.assertEqual(hil_test.fat12_file(disk, 'README.TXT'), b'hello')
        with self.assertRaisesRegex(ValueError, 'no README.TXT'):   # nor is one a file by its name
            hil_test.fat12_file(self.patched(1056 + 11, b'\x0f'), 'README.TXT')

    def test_a_zero_entry_ends_the_directory_and_a_deleted_one_does_not(self):
        with self.assertRaisesRegex(ValueError, 'no README.TXT'):
            hil_test.fat12_file(self.patched(1024, b'\0'), 'README.TXT')
        self.assertEqual(hil_test.fat12_file(self.patched(1024, b'\xe5'), 'README.TXT'), b'hello')

    def test_any_other_image_is_a_value_error(self):
        entry = 1056
        for what, disk in {
            'nothing': b'', 'truncated': example_disk({README: b'hello'})[:-1], 'zeros': bytes(8192),
            'ones': b'\xff' * 8192, 'no signature': self.patched(510, b'\0\0'),
            'sector size': self.patched(11, b'\0\0'), 'cluster size': self.patched(13, b'\x80'),
            'FATs past the end': self.patched(16, b'\xff'), 'FAT size': self.patched(22, b'\xff\xff'),
            'root entries': self.patched(17, b'\xff\xff'), 'reserved': self.patched(14, b'\xff\xff'),
            'cluster 0': self.patched(entry + 26, b'\0\0'), 'cluster 1': self.patched(entry + 26, b'\1\0'),
            'cluster past the end': self.patched(entry + 26, b'\x0f\0'),
            'last cluster': self.patched(entry + 26, b'\xff\xff'),
            'size': self.patched(entry + 28, b'\xff\xff\xff\xff'), 'over a cluster': self.patched(entry + 28, b'\1\2'),
            'directory': self.patched(entry + 11, b'\x10'), 'label': self.patched(entry + 11, b'\x08'),
        }.items():
            with self.subTest(what), self.assertRaises(ValueError):
                hil_test.fat12_file(disk, 'README.TXT')


class ReadDiskFile(unittest.TestCase):
    def setUp(self):
        self.tmp = TemporaryDirectory()
        tmp = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)
        # fake block device node: get_disk_dev is patched to this existing path
        self.dev = tmp / 'fakedev'
        self.dev.write_bytes(example_disk({README: b'R\xffEADME-DATA'}))
        # addCleanup, not tearDown: tearDown does NOT run when setUp raises, and a leaked
        # PATH entry points at a temp bin dir this class already deleted.
        for name in ('get_disk_dev', '_enum_timeout', 'DISK_READ_TIMEOUT'):
            self.addCleanup(setattr, hil_test, name, getattr(hil_test, name))
        hil_test.get_disk_dev = lambda uid, vendor, lun: str(self.dev)
        hil_test._enum_timeout = 1   # the wait these tests must outlast; keep it small
        self.bin = tmp / 'bin'
        self.bin.mkdir()
        self.addCleanup(os.environ.__setitem__, 'PATH', os.environ['PATH'])
        os.environ['PATH'] = f'{self.bin}:{os.environ["PATH"]}'
        self.pidfile = tmp / 'dd.pid'
        self.addCleanup(self._reap_dd)

    def _reap_dd(self):
        if self.pidfile.exists():  # reap a leaked hang-mode dd
            try:
                os.kill(int(self.pidfile.read_text()), 9)
            except (OSError, ValueError):
                pass

    def test_returns_exact_bytes(self):
        self.assertEqual(hil_test.read_disk_file('uid0', 0, 'README.TXT'), b'R\xffEADME-DATA')

    def test_stderr_noise_stays_out_of_the_data(self):
        write_script(self.bin / 'dd', f"printf noise >&2; cat '{self.dev}'")
        self.assertEqual(hil_test.read_disk_file('uid0', 0, 'README.TXT'), b'R\xffEADME-DATA')

    def test_failure_message_carries_dd_stderr_and_fname(self):
        hil_test._enum_timeout = 0   # one attempt
        write_script(self.bin / 'dd', f"cat '{self.dev}'; printf 'dd: cannot read' >&2; exit 1")
        with self.assertRaises(AssertionError) as cm:
            hil_test.read_disk_file('uid0', 0, 'README.TXT')
        self.assertIn('cannot read', str(cm.exception))
        self.assertIn('README.TXT', str(cm.exception))

    def test_the_previous_examples_disk_is_waited_out(self):
        hil_test._enum_timeout = 10
        new, seen = self.dev.with_name('new'), self.dev.with_name('seen')
        new.write_bytes(example_disk({b'README0 TXT': b'LUN0'}))
        write_script(self.bin / 'dd', f"if [ -e '{seen}' ]; then cat '{new}'; else touch '{seen}'; cat '{self.dev}'; fi")
        self.assertEqual(hil_test.read_disk_file('uid0', 0, 'README0.TXT'), b'LUN0')

    def test_an_unsupported_disk_fails_with_why(self):
        hil_test._enum_timeout = 0   # one attempt
        self.dev.write_bytes(bytes(8192))
        with self.assertRaisesRegex(AssertionError, 'README.TXT.*no disk of the MSC examples'):
            hil_test.read_disk_file('uid0', 0, 'README.TXT')

    def test_empty_file_fails_immediately_with_fname(self):
        # an empty file is a real answer, not "not ready": fail at once, don't spin the budget
        self.dev.write_bytes(example_disk({README: b''}))
        t0 = time.monotonic()
        with self.assertRaises(AssertionError) as cm:
            hil_test.read_disk_file('uid0', 0, 'README.TXT')
        # BELOW one full _enum_timeout wait, not above it: "fails immediately" is the
        # claim, and a bound of 1.5 against a 1s budget passes for code that spun the
        # whole budget -- which is the regression this test exists to catch.
        self.assertLess(time.monotonic() - t0, hil_test._enum_timeout,
                        'read_disk_file spun the enumeration budget on a real answer')
        self.assertIn('README.TXT', str(cm.exception))

    def test_hung_dd_cannot_hang_the_worker(self):
        # a D-state child never exits; the bounded runner must give up without it and start no other
        hil_test._enum_timeout = 60
        write_script(self.bin / 'dd', f'echo $$ > {self.pidfile}; exec sleep 1000')
        hil_test.DISK_READ_TIMEOUT = 2
        finished, exc = run_bounded(lambda: hil_test.read_disk_file('uid0', 0, 'README.TXT'), 20)
        self.assertTrue(finished, 'read_disk_file hung on a stuck dd')
        self.assertIsInstance(exc, AssertionError)


class CompactOutput(unittest.TestCase):
    def test_strips_workflow_command_markers(self):
        """Defense-in-depth: the historical marker source was worker-side run_cmd
        (now suppressed at the emitter); anything future that pipes markers into a
        captured stdout would land them mid-row where GitHub renders them literally."""
        raw = '::group::COMMAND TIMEOUT (1s): x\nboom\n::endgroup::\ntail'
        self.assertEqual(hil_test.compact_output(raw), 'COMMAND TIMEOUT (1s): x | boom | tail')


class UsbtestRecovery(unittest.TestCase):
    def test_recovery_flags_and_flash_bound_fit_the_reserve(self):
        """The post-hang reflash plumbing: the CLI flags exist, and the bounded reflash
        and the reserve that pays for them is derived per flasher (see the two tests
        below), not pinned."""
        import subprocess
        hil_dir = Path(TEST_DIR).parents[0]
        r = subprocess.run([sys.executable, str(hil_dir / 'usbtest.py'), '--help'],
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr)
        for flag in ('--recover-board', '--recover-fw'):
            self.assertIn(flag, r.stdout)

    def test_the_reserve_covers_the_window_one_step_and_the_checks_after_it(self):
        """Enumerated from the SIDE EFFECTS usbtest performs, so dropping a step from
        recovery_reserve() fails here. Overrun means run_cmd's outer kill lands MID-STEP and
        orphans the flasher (start_new_session, so killpg misses it) on the probe."""
        import usbtest
        from helper import hil_util as _hu
        fixed = (usbtest.WEDGE_CONFIRM_S + _hu.REAP_GRACE + usbtest.RECOVER_SETTLE
                 + usbtest.RECOVER_REAP + usbtest.RECOVER_OVERHEAD)
        # a flasher with a reset primitive resets, nothing else; one without reflashes
        self.assertEqual(usbtest.recovery_reserve({'name': 'openocd', 'args': '-f target/rp2040.cfg'}),
                         usbtest.RECOVER_RESET_TIMEOUT + fixed)
        self.assertEqual(usbtest.recovery_reserve({'name': 'esptool', 'args': ''}),
                         usbtest.RECOVER_FLASH_TIMEOUT + fixed)
        self.assertEqual(usbtest.recovery_reserve({'name': 'openocd_esp', 'uid': '86666369'}),
                         usbtest.RECOVER_RESET_TIMEOUT + _hu.openocd_esp().CLEANUP_TIMEOUT + fixed)

    def test_the_reserve_leaves_room_for_the_work_no_step_bounds(self):
        """The step timeout does not cover the roster json.loads, the child's first import,
        or the JSON print. With zero margin any env-overridable bound moving up puts the
        outer killpg inside the step."""
        import usbtest
        self.assertGreater(usbtest.RECOVER_OVERHEAD, 0)
        self.assertGreater(usbtest.WEDGE_CONFIRM_S, 5, 'must outlast the 5 s reap that produced HUNG')


class BuildBoardContract(unittest.TestCase):
    def build(self, rc, out):
        from unittest import mock
        proc = mock.Mock(returncode=rc, pid=1)
        proc.communicate.return_value = (out, None)
        with mock.patch.object(hil_test.subprocess, 'Popen', return_value=proc) as popen, \
             redirect_stdout(io.StringIO()) as printed:
            r = hil_test.build_board({'name': 'b'}, Path('rig.json'))
        return r, popen.call_args[0][0], printed.getvalue()

    def test_it_builds_every_variant_through_the_build_contract(self):
        ok = {'pass': True, 'boards': [{'buildDir': 'cmake-build/cmake-build-b', 'status': 'ok'},
                                       {'buildDir': 'cmake-build/cmake-build-b-DMA', 'status': 'ok'}]}
        r, cmd, _ = self.build(0, json.dumps(ok) + '\n')
        self.assertEqual(r, (0, True))
        self.assertEqual(cmd[1:], [str(hil_test.CHECK_BUILD), '--board', 'b', '--shared', '--variants', 'rig.json', '-v'])

    def test_failed_variants_and_refusals_count_as_failures(self):
        bad = {'pass': False, 'boards': [{'buildDir': 'd1', 'status': 'failed', 'firstError': 'x.c:1: error: y'},
                                         {'buildDir': 'd2', 'status': 'error', 'firstError': 'z'},
                                         {'buildDir': 'd3', 'status': 'skipped', 'firstError': 'nothing built'}]}
        r, _, printed = self.build(1, json.dumps(bad))
        self.assertEqual(r, (3, True))
        self.assertIn('d1 failed: x.c:1: error: y', printed)
        r, _, printed = self.build(2, json.dumps({'pass': False, 'boards': [], 'error': 'was configured with CFLAGS_CLI'}))
        self.assertEqual(r, (1, False))
        self.assertIn('was configured with CFLAGS_CLI', printed)
        self.assertEqual(self.build(1, 'Traceback')[0], (1, False))

    def run_main(self, cfg, prior_rows, argv, refuse, results=(), interrupt=None, raises=SystemExit):
        """main() over a fake rig in a temp report dir: (exit code, or what main raised other than
        SystemExit, report dir, run_boards, hints)."""
        from unittest import mock
        from helper import hil_report
        for g in ('verbose', 'test_only', 'max_retry', 'skip_flash'):
            self.addCleanup(setattr, hil_test, g, getattr(hil_test, g))
        self.addCleanup(setattr, hil_test.hil_util, 'verbose', hil_test.hil_util.verbose)
        self.addCleanup(setattr, hil_flash, 'build_dir', hil_flash.build_dir)
        td = TemporaryDirectory()
        self.addCleanup(td.cleanup)
        d = Path(td.name)
        (d / 'rig.json').write_text(json.dumps(cfg))
        hil_report.write_report(d, {'rows': prior_rows, 'scope': '', 'caveat': ''})
        (d / 'rig.json.failed').write_text('--accumulate -b stale')
        def run_boards(boards, deadline, out, seed):
            out.extend(results)
            if interrupt is not None:
                raise interrupt
            return out
        dispatch = mock.Mock(side_effect=run_boards)
        with mock.patch.object(sys, 'argv', ['hil_test.py', str(d / 'rig.json'), '--build', *argv]), \
             mock.patch.dict(os.environ, {'HIL_REPORT_DIR': str(d)}), \
             mock.patch.object(hil_test, 'build_board', lambda b, c: (1, False) if b['name'] in refuse else (0, True)), \
             mock.patch.object(hil_test, 'run_boards', dispatch), \
             mock.patch.object(hil_test, '_load_controller_hints', return_value={}), \
             mock.patch.object(hil_test, '_save_controller_hints') as hints, \
             mock.patch.object(hil_test, 'log_line'), \
             redirect_stdout(io.StringIO()), self.assertRaises(raises) as exited:
            hil_test.main()
        e = exited.exception
        return (e.code if isinstance(e, SystemExit) else e), d, dispatch, hints

    def test_a_refused_board_is_reported_failed_over_its_accumulated_pass(self):
        from helper import hil_report
        cfg = {'boards': [{'name': 'bad', 'uid': '1', 'flasher': {'name': 'jlink', 'uid': 'p'},
                           'variant': [{'name': 'bad-a'}, {'name': 'bad-b'}]},
                          {'name': 'good', 'uid': '2', 'flasher': {'name': 'jlink', 'uid': 'p'}}]}
        prior = [{'board': n, 'cells': {'device/cdc_msc': 'pass'}, 'duration': '1s'}
                 for n in ('bad-a', 'bad-b', 'good')]
        good_row = ('good', 0, [], [('good', {'device/cdc_msc': 'pass'}, '1s')], None)
        rc, d, dispatch, hints = self.run_main(cfg, prior, ['--accumulate'], {'bad'}, [good_row])
        self.assertEqual(rc, 1)
        self.assertEqual([b['name'] for b in dispatch.call_args[0][0]], ['good'])
        self.assertEqual([r[0] for r in hints.call_args[0][0]], ['good'], 'a refused board never ran')
        doc = json.loads((d / hil_report.REPORT_JSON).read_text())
        cells = {r['board']: r['cells'] for r in doc['rows']}
        for n in ('bad-a', 'bad-b'):
            self.assertEqual(cells[n][hil_report.RUN_ABORTED_CELL], hil_report.BUILD_REFUSED)
        verdict = hil_report.summarize(cfg, ['bad', 'good'], doc)
        self.assertFalse(verdict['pass'])
        self.assertEqual([(r['ran'], r['pass']) for r in verdict['results']], [(False, False), (True, True)])
        self.assertEqual((d / 'rig.json.failed').read_text(), '--accumulate -b bad')

    def test_an_interrupted_run_reports_what_finished_and_names_the_rest(self):
        """SIGTERM (or Ctrl-C) reaches main after run_boards stopped its board processes: the rows
        that finished are the report's, the rest are named in its banner and the re-run spec."""
        from helper import hil_report
        cfg = {'boards': [{'name': n, 'uid': f'U{i}', 'flasher': {'name': 'jlink', 'uid': 'p'}}
                          for i, n in enumerate(('done', 'cut'))]}
        done = ('done', 0, [], [('done', {'device/cdc_msc': 'pass'}, '1s')], None)
        for interrupt, rc in ((hil_test.RunInterrupted(signal.SIGTERM), 143), (KeyboardInterrupt(), 130)):
            with self.subTest(rc=rc):
                code, d, _, _ = self.run_main(cfg, [], [], set(), [done], interrupt=interrupt)
                self.assertEqual(code, rc)
                doc = json.loads((d / hil_report.REPORT_JSON).read_text())
                self.assertEqual([r['board'] for r in doc['rows']], ['done'])
                self.assertEqual(doc['_hil']['termination'], 'aborted')
                self.assertIn(f'interrupted by {"SIGTERM" if rc == 143 else "SIGINT"}', doc['caveat'])
                self.assertIn('cut', doc['caveat'])
                self.assertEqual((d / 'rig.json.failed').read_text(), '--accumulate -b cut')

    def test_a_sigterm_as_a_timed_out_or_failed_run_reports_still_writes_it_and_exits_bounded(self):
        """The signal lands inside the abort report's spec write: it must not escape the except
        clause past the spec, the report and _exit_past_left_boards."""
        from unittest import mock
        from helper import hil_report
        cfg = {'boards': [{'name': n, 'uid': f'U{i}', 'flasher': {'name': 'jlink', 'uid': 'p'}}
                          for i, n in enumerate(('done', 'cut'))]}
        done = ('done', 0, [], [('done', {'device/cdc_msc': 'pass'}, '1s')], None)
        write_spec = hil_test._write_failed_spec
        def signalled(*args):
            os.kill(os.getpid(), signal.SIGTERM)
            return write_spec(*args)
        for cause, raised, termination in ((hil_test.PoolGuardExpired(), RuntimeError, 'timeout'),
                                           (ValueError('worker failed'), ValueError, 'aborted')):
            with self.subTest(cause=type(cause).__name__), \
                 mock.patch.object(hil_test, '_write_failed_spec', side_effect=signalled), \
                 mock.patch.object(hil_test, '_exit_past_left_boards') as bounded_exit:
                # BaseException: an escaped RunInterrupted must fail this test, not stop the runner
                e, d, _, _ = self.run_main(cfg, [], [], set(), [done], interrupt=cause, raises=BaseException)
                self.assertIs(type(e), raised)
                bounded_exit.assert_called_once()
                self.assertEqual(bounded_exit.call_args[0][0], 1)
                doc = json.loads((d / hil_report.REPORT_JSON).read_text())
                self.assertEqual([r['board'] for r in doc['rows']], ['done'])
                self.assertEqual(doc['_hil']['termination'], termination)
                self.assertEqual((d / 'rig.json.failed').read_text(), '--accumulate -b cut')

    def all_refused(self, argv):
        from helper import hil_report
        cfg = {'boards': [{'name': 'bad', 'uid': '1', 'flasher': {'name': 'jlink', 'uid': 'p'},
                           'variant': [{'name': 'bad-a'}, {'name': 'bad-b'}]},
                          {'name': 'worse', 'uid': '2', 'flasher': {'name': 'jlink', 'uid': 'p'}}]}
        prior = ([{'board': n, 'cells': {'device/cdc_msc': 'pass'}, 'duration': '1s'}
                  for n in ('bad-a', 'bad-b', 'worse')]
                 + [{'board': 'bad', 'cells': {hil_report.LOCKED_CELL: 'held'}, 'duration': None}])
        rc, d, dispatch, _ = self.run_main(cfg, prior, argv, {'bad', 'worse'})
        self.assertNotIn(rc, (0, None))
        dispatch.assert_not_called()
        doc = json.loads((d / hil_report.REPORT_JSON).read_text())
        cells = {r['board']: r['cells'] for r in doc['rows']}
        for n in ('bad-a', 'bad-b', 'worse'):
            self.assertEqual(cells[n][hil_report.RUN_ABORTED_CELL], hil_report.BUILD_REFUSED)
        self.assertTrue(doc['caveat'].startswith('**HIL run aborted: No boards left: check_build.py refused every '
                                                 'build (bad, worse).**'), doc['caveat'])
        self.assertEqual(doc['_hil']['termination'], 'aborted', 'boards were selected: never no-boards')
        verdict = hil_report.summarize(cfg, ['bad', 'worse'], doc)
        self.assertFalse(verdict['pass'])
        self.assertEqual([(r['ran'], r['pass']) for r in verdict['results']], [(False, False)] * 2)
        self.assertEqual((d / 'rig.json.failed').read_text(), '--accumulate -b bad -b worse')
        return cells

    def test_an_all_refused_accumulate_run_reports_every_board_failed(self):
        from helper import hil_report
        cells = self.all_refused(['--accumulate'])
        self.assertEqual(cells['bad'], {hil_report.LOCKED_CELL: 'held'}, 'an earlier lock cell is kept')
        self.assertEqual(cells['bad-a']['device/cdc_msc'], 'pass', 'test history is kept on --accumulate')

    def test_an_all_refused_fresh_run_reports_only_its_refusals(self):
        from helper import hil_report
        cells = self.all_refused([])
        self.assertEqual(sorted(cells), ['bad-a', 'bad-b', 'worse'])
        for c in cells.values():
            self.assertEqual(c, {hil_report.RUN_ABORTED_CELL: hil_report.BUILD_REFUSED})

    def test_a_refused_roster_entry_aborts_only_the_legs_its_flasher_selects(self):
        """build.yml runs one roster as an --exclude-flasher leg and a --flasher leg: an entry the
        registry refuses aborts the leg its flasher puts it in, reporting that leg's selection."""
        from helper import hil_report
        cfg = {'boards': [{'name': 'bad', 'flasher': {'name': 'esptool', 'uid': 'p1'}},   # no uid
                          {'name': 'good', 'uid': '2', 'flasher': {'name': 'jlink', 'uid': 'p2'}},
                          {'name': 'esp', 'uid': '3', 'flasher': {'name': 'esptool', 'uid': 'p3'}}]}
        good_row = ('good', 0, [], [('good', {'device/cdc_msc': 'pass'}, '1s')], None)
        rc, _, dispatch, _ = self.run_main(cfg, [], ['--exclude-flasher', 'esptool'], set(), [good_row])
        self.assertEqual(rc, 0)
        self.assertEqual([b['name'] for b in dispatch.call_args[0][0]], ['good'])
        rc, d, dispatch, _ = self.run_main(cfg, [], ['--flasher', 'esptool'], set())
        self.assertEqual(rc, 1)
        dispatch.assert_not_called()
        doc = json.loads((d / hil_report.REPORT_JSON).read_text())
        self.assertEqual((doc['_hil']['termination'], doc['_hil']['selection']), ('aborted', ['bad', 'esp']))
        self.assertIn('bad: no uid', doc['caveat'])
        # an unregistered probe names no flasher: the leg that takes every other flasher reports it
        cfg['boards'][0] = {'name': 'bad', 'uid': '1', 'probe': 'hil-bounded-unregistered-probe'}
        esp_row = ('esp', 0, [], [('esp', {'device/cdc_msc': 'pass'}, '1s')], None)
        rc, _, dispatch, _ = self.run_main(cfg, [], ['--flasher', 'esptool', '--skip-flash'], set(), [esp_row])
        self.assertEqual(rc, 0)
        self.assertEqual([b['name'] for b in dispatch.call_args[0][0]], ['esp'])
        rc, d, dispatch, _ = self.run_main(cfg, [], ['--exclude-flasher', 'esptool'], set())
        self.assertEqual(rc, 1)
        doc = json.loads((d / hil_report.REPORT_JSON).read_text())
        self.assertEqual(doc['_hil']['selection'], ['bad', 'good'])

    def test_a_roster_copy_of_dev_attached_aborts_the_leg_selecting_it(self):
        """The attached devices are agentrc's board registry's now: a roster's tests.dev_attached left
        on a selected board aborts its leg rather than being silently ignored."""
        from helper import hil_report
        stale = {'dev_attached': [{'vid_pid': '1a86_55d4', 'serial': 'X'}]}
        cfg = {'boards': [{'name': 'old', 'uid': '1', 'flasher': {'name': 'esptool', 'uid': 'p1'}, 'tests': stale},
                          {'name': 'good', 'uid': '2', 'flasher': {'name': 'jlink', 'uid': 'p2'}}]}
        good_row = ('good', 0, [], [('good', {'device/cdc_msc': 'pass'}, '1s')], None)
        rc, _, dispatch, _ = self.run_main(cfg, [], ['--exclude-flasher', 'esptool'], set(), [good_row])
        self.assertEqual(rc, 0)
        rc, d, dispatch, _ = self.run_main(cfg, [], ['--flasher', 'esptool'], set())
        self.assertEqual(rc, 1)
        dispatch.assert_not_called()
        self.assertIn('old: tests.dev_attached is now', json.loads((d / hil_report.REPORT_JSON).read_text())['caveat'])

    def test_an_unreadable_registry_aborts_every_leg_naming_it(self):
        """Without the registry no probe board names its flasher: a --flasher leg must not drop them
        all and report 'No boards left' instead of the registry's problem."""
        from unittest import mock
        from helper import hil_report
        cfg = {'boards': [{'name': 'a', 'uid': '1', 'probe': 'p1'}, {'name': 'b', 'uid': '2', 'probe': 'p2'}]}
        why = 'board registry /x/boards.json: Expecting value: line 1 column 1 (char 0)'
        with mock.patch.object(hil_test.hil_util.hil_boards(), 'registry', side_effect=ValueError(why)):
            for argv in (['--flasher', 'esptool', '--flasher', 'openocd_esp'], ['--exclude-flasher', 'esptool']):
                rc, d, dispatch, _ = self.run_main(cfg, [], argv, set())
                self.assertEqual(rc, 1)
                dispatch.assert_not_called()
                doc = json.loads((d / hil_report.REPORT_JSON).read_text())
                self.assertEqual(doc['_hil']['termination'], 'aborted', argv)
                self.assertIn(why, doc['caveat'])

    def test_an_unreadable_registry_aborts_a_roster_with_a_nameless_entry(self):
        from unittest import mock
        from helper import hil_report
        cfg = {'boards': ['oops', {'probe': 'p0'}, {'name': 'good', 'uid': '2', 'probe': 'p2'}]}
        why = 'board registry /x/boards.json: Expecting value: line 1 column 1 (char 0)'
        with mock.patch.object(hil_test.hil_util.hil_boards(), 'registry', side_effect=ValueError(why)):
            rc, d, dispatch, _ = self.run_main(cfg, [], [], set())
        self.assertEqual(rc, 1)
        dispatch.assert_not_called()
        doc = json.loads((d / hil_report.REPORT_JSON).read_text())
        self.assertEqual((doc['_hil']['termination'], doc['_hil']['selection']), ('aborted', ['good']))
        self.assertIn(why, doc['caveat'])

    def test_a_refused_entry_without_a_name_reaches_the_abort(self):
        from helper import hil_report
        cfg = {'boards': ['oops', {'probe': 'hil-bounded-unregistered-probe'},
                          {'name': 'good', 'uid': '2', 'flasher': {'name': 'jlink', 'uid': 'p2'}}]}
        rc, d, dispatch, _ = self.run_main(cfg, [], [], set())
        self.assertEqual(rc, 1)
        dispatch.assert_not_called()
        doc = json.loads((d / hil_report.REPORT_JSON).read_text())
        self.assertEqual((doc['_hil']['termination'], doc['_hil']['selection']), ('aborted', ['good']))
        self.assertIn('<unnamed>: not an object', doc['caveat'])
        self.assertIn('<unnamed>: no uid', doc['caveat'])

    def test_an_unselected_malformed_variant_does_not_crash_the_report(self):
        from helper import hil_report
        cfg = {'boards': [{'name': 'good', 'uid': '1', 'flasher': {'name': 'jlink', 'uid': 'p'}},
                          {'name': 'owner', 'uid': '3', 'flasher': {'name': 'jlink', 'uid': 'p'},
                           'variant': [None, {'name': 'owner-a'}]},
                          {'name': 'unselected', 'uid': '2', 'flasher': {'name': 'jlink', 'uid': 'p'}, 'variant': [None]}]}
        good_row = ('good', 0, [], [('good', {'device/cdc_msc': 'pass'}, '1s')], None)
        for refuse, results, cell in (({'good'}, [], {hil_report.RUN_ABORTED_CELL: hil_report.BUILD_REFUSED}),
                                      (set(), [good_row], {'device/cdc_msc': 'pass'})):
            rc, d, _, _ = self.run_main(cfg, [], ['-b', 'good'], refuse, results)
            doc = json.loads((d / hil_report.REPORT_JSON).read_text())
            self.assertEqual({r['board']: r['cells'] for r in doc['rows']}, {'good': cell})
            self.assertEqual(rc, 1 if refuse else 0)


    def test_an_abort_banner_does_not_count_a_refused_board_as_finished(self):
        from helper import hil_report
        refused = ('bad', 1, [], [('bad', {hil_report.RUN_ABORTED_CELL: hil_report.BUILD_REFUSED}, None)], None)
        good = ('good', 0, [], [('good', {'device/cdc_msc': 'pass'}, '1s')], None)
        with TemporaryDirectory() as td:
            rd = Path(td)
            hil_test._abort_report('aborted: a worker raised ValueError: x', [refused, good],
                                   [{'name': 'good'}, {'name': 'stuck'}], rd / 'rig.json.failed',
                                   rd, True, '')
            caveat = json.loads((rd / hil_report.REPORT_JSON).read_text())['caveat']
            spec = (rd / 'rig.json.failed').read_text()
        self.assertTrue(caveat.startswith('**HIL run aborted: a worker raised ValueError: x.** '
                                          '1 board(s) below finished'), caveat)
        self.assertIn('1 never reported and are NOT in the table: stuck.', caveat)
        self.assertIn("check_build.py refused: bad", caveat)
        self.assertEqual(spec, '--accumulate -b stuck -b bad')

class RemoteStaging(unittest.TestCase):
    def test_import_closure_is_staged_to_the_rig(self):
        # hil_remote.py stages an explicit whitelist; a module that is not on it exists
        # locally and in CI checkouts but silently never reaches the remote rig (how
        # mtp_test.py was first missed). Walk the local-import closure of everything
        # the rig executes and require each file in HARNESS_FILES, read by ast so this
        # suite needs nothing the wrapper imports.
        import ast
        hil_dir = Path(TEST_DIR).parents[0]
        repo = hil_dir.parents[1]
        wrapper = repo / '.claude/skills/hil-contract/scripts/hil_remote.py'
        staged = next(ast.literal_eval(n.value) for n in ast.parse(wrapper.read_text()).body
                      if isinstance(n, ast.Assign) and ast.unparse(n.targets[0]) == 'HARNESS_FILES')

        def imported_paths(pyfile):
            # ast, not regex: an earlier regex walker went silently vacuous on a
            # multi-line import. ast also sees function-local deferred imports
            # (usbtest.py's `import hil_flash` inside the recovery branch).
            for node in ast.walk(ast.parse(pyfile.read_text())):
                if isinstance(node, ast.Import):
                    for a in node.names:
                        yield a.name.replace('.', '/') + '.py'
                elif isinstance(node, ast.ImportFrom) and node.module:
                    if node.module == 'helper':
                        for a in node.names:
                            yield f'helper/{a.name}.py'
                    else:
                        yield node.module.replace('.', '/') + '.py'

        seeds = ['hil_test.py', 'usbtest.py', 'mtp_test.py', 'net_test.py', 'usbtmc_test.py',  # CLI + spawned helpers
                 'wch_uart_flash.py']
        for f in seeds:  # a renamed seed must fail loudly, not fall out of the walk
            self.assertTrue((hil_dir / f).exists(), f'stale RemoteStaging seed: {f}')
        todo, seen = list(seeds), set()
        while todo:
            f = todo.pop()
            if f in seen or not (hil_dir / f).exists():
                continue  # stdlib/site-packages imports have no test/hil file
            seen.add(f)
            todo += list(imported_paths(hil_dir / f))
        for f in sorted(seen):
            self.assertIn(f'test/hil/{f}', staged,
                          f'{f} runs on the rig but hil_remote.py does not stage it')
        # agentrc reaches the rig as the staged closure of the bootstrap's SCRIPTS, not by HARNESS_FILES
        self.assertIn('test/hil/helper/agentrc.py', staged)
        self.assertFalse([f for f in staged if f.startswith(('lib/', '.agentrc/'))], 'agentrc is staged as .agentrc/')
        # test/hil/pyocd/ is pyocd's project dir, which the provider requires to exist on the rig
        self.assertIn('test/hil/pyocd/README.md', staged, 'the pyocd project dir does not reach the rig')

    def test_every_agentrc_file_a_script_loads_is_in_the_closure_of_scripts(self):
        # agentrc.load/load_file/path_of('<rel>') bring in agentrc files no import walk can see: each target must
        # be one of the bootstrap's SCRIPTS, whose closure (their FILES, transitively) is the identity a receipt
        # binds and the rig gets staged; a target elsewhere loads on a dev PC and is refused there
        import ast
        from helper import agentrc
        repo = Path(TEST_DIR).parents[2]
        env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
        tracked = subprocess.run(['git', '-C', str(repo), 'ls-files', '*.py'], capture_output=True, text=True,
                                 env=env, check=True).stdout.split()

        def value(node, consts):
            if isinstance(node, ast.Constant) and isinstance(node.value, str):
                return node.value
            if isinstance(node, ast.Name):
                return consts.get(node.id)
            if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
                a, b = value(node.left, consts), value(node.right, consts)
                return a + b if a is not None and b is not None else None
            return None

        targets = {}
        for rel in tracked:
            if rel.startswith(('lib/', 'hw/', 'test/hil/test/', '.claude/test/')):
                continue   # vendored code, and tests, which stub these calls
            tree = ast.parse((repo / rel).read_text(encoding='utf-8'))
            consts = {t.id: n.value.value for n in tree.body if isinstance(n, ast.Assign)
                      and isinstance(n.value, ast.Constant) and isinstance(n.value.value, str)
                      for t in n.targets if isinstance(t, ast.Name)}
            for node in ast.walk(tree):
                if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                        and node.func.attr in ('load', 'load_file', 'path_of') and node.args
                        and ast.unparse(node.func.value) in ('agentrc', "helper('agentrc')")):
                    target = value(node.args[0], consts)
                    self.assertIsNotNone(target, f'{rel}:{node.lineno}: {ast.unparse(node)} names no literal path')
                    targets.setdefault(target, rel)
        self.assertIn('skills/target-debug/scripts/sysview_record.py', targets, 'the SCRIPTS + "..." walk went vacuous')
        for f in ('hil_tt.py', 'hil_usbtest.py', 'hil_lock.py', 'usb_observe.py', 'hil_remote_core.py'):
            self.assertIn(f'skills/hil/scripts/{f}', targets, f'the load walk missed {f}')
        for target, rel in sorted(targets.items()):
            self.assertIn(target, agentrc.SCRIPTS, f'{rel} loads {target}, which is not in helper/agentrc.py SCRIPTS')
        ident = agentrc.identity()
        # FILES is a script's by-path closure (agentrc's tests/test_hil_load.py checks it)
        for f in ('skills/hil/scripts/pyocd/user_script.py', 'skills/target-debug/scripts/esp_session.py',
                  agentrc.HIL_LOAD, agentrc.SOURCE):
            self.assertIn(f, ident['files'], f'the closure missed {f}')
        with TemporaryDirectory() as td:
            agentrc.helper().stage(ident, td)
            self.assertEqual(agentrc.helper().read_staged(Path(td) / '.agentrc', agentrc.SCRIPTS)['files'],
                             ident['files'], 'the staged closure is the identity\'s')

    def test_the_staged_tree_runs_without_the_checkout(self):
        # HARNESS_FILES and the staged .agentrc alone, where the rig gets them: hil_test loads the flash
        # provider from the staged copy at import, whatever CI or AGENTRC_DIR say, and a staged copy that is
        # not its manifest's refuses there, never falling back to another agentrc
        import ast
        from helper import agentrc
        repo = Path(TEST_DIR).parents[2]
        wrapper = repo / '.claude/skills/hil-contract/scripts/hil_remote.py'
        staged = next(ast.literal_eval(n.value) for n in ast.parse(wrapper.read_text()).body
                      if isinstance(n, ast.Assign) and ast.unparse(n.targets[0]) == 'HARNESS_FILES')
        code = ('import sys; sys.path.insert(0, "test/hil"); import hil_test; from helper import hil_util\n'
                'p, e = hil_util.provider(), hil_util.openocd_esp()\n'
                'print(p.__file__, p.hil_process.__file__, p.PYOCD_LAUNCHER, e.__file__, e.esp_session.__file__,'
                ' hil_test.hil_tt.__file__, hil_test.usbtest.hil_usbtest.__file__, sep="\\n")\n')
        with TemporaryDirectory() as td:
            root = Path(td).resolve()
            for rel in staged:
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copy(repo / rel, root / rel)
            agentrc.helper().stage(agentrc.identity(), root)
            env = {k: v for k, v in os.environ.items() if k != 'PYTHONPATH'}
            env.update(CI='true', AGENTRC_DIR=str(root / 'no-agentrc'))

            def run():
                return subprocess.run([sys.executable, '-c', code], cwd=root, env=env,
                                      capture_output=True, text=True, timeout=60)
            r = run()
            self.assertEqual(r.returncode, 0, r.stderr)
            scripts = root / '.agentrc/skills/hil/scripts'
            self.assertEqual(r.stdout.splitlines()[:4], [str(scripts / 'hil_flash.py'), str(scripts / 'hil_process.py'),
                                                         str(scripts / 'pyocd/run_pyocd.py'),
                                                         str(scripts / 'hil_openocd_esp.py')])
            esp_session = root / '.agentrc/skills/target-debug/scripts/esp_session.py'
            self.assertEqual(os.path.normpath(r.stdout.splitlines()[4]), str(esp_session))
            self.assertEqual(r.stdout.splitlines()[5:], [str(scripts / 'hil_tt.py'), str(scripts / 'hil_usbtest.py')])
            saved = esp_session.read_bytes()
            esp_session.unlink()
            r = run()
            self.assertNotEqual(r.returncode, 0)
            self.assertIn('ImportError: staged agentrc skills/target-debug/scripts/esp_session.py is missing',
                          r.stderr.strip().splitlines()[-1])
            esp_session.write_bytes(saved + b'\n')
            r = run()
            self.assertNotEqual(r.returncode, 0)
            self.assertIn('differ from their manifest: skills/target-debug/scripts/esp_session.py',
                          r.stderr.strip().splitlines()[-1])
            self.assertIn('stage the run again', r.stderr.strip().splitlines()[-1])


class _MtpFakeRig:
    """The fake rig shared by the MTP cases: a udev-marker tree under one tmp root and
    the scripted pymtp on PYTHONPATH. A plain mixin, NOT a TestCase -- subclassing a
    TestCase to reuse a fixture re-runs every inherited test in each subclass."""

    @classmethod
    def setUpClass(cls):
        # both file fixtures come from the example's sources, so drift there fails here:
        # file id 1 is README.TXT (C define), file id 2 is logo.png (C byte array)
        import hashlib
        import re
        src = Path(TEST_DIR).parents[2] / 'examples/device/mtp/src'
        m = re.search(r'#define README_TXT_CONTENT "([^"]+)"', (src / 'mtp_fs_example.c').read_text())
        assert m, 'README_TXT_CONTENT define not found in mtp_fs_example.c'
        cls.readme = m.group(1)
        data = bytes(int(x, 16) for x in
                     re.findall(r'0x([0-9a-fA-F]{2})', (src / 'tinyusb_logo_png.h').read_text()))
        assert hashlib.md5(data).hexdigest() == '40ef23fc2891018d41a05d4a0d5f822f'
        cls.logo = data

    def setUp(self):
        self.tmp = TemporaryDirectory()
        tmp = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)
        logo = tmp / 'logo.bin'
        logo.write_bytes(self.logo)
        self.board = {'uid': 'CAFE01', 'name': 'fakeboard'}
        # addCleanup, not tearDown: tearDown does NOT run when setUp raises, and a leaked
        # chdir into a deleted temp dir breaks every test after it.
        self.saved_env = {k: os.environ.get(k) for k in
                          ('FAKE_PYMTP_MODE', 'FAKE_PYMTP_UID', 'FAKE_PYMTP_LOGO',
                           'FAKE_PYMTP_FILE1', 'PYTHONPATH', 'PYTHONSAFEPATH',
                           'HIL_MTP_FAKE_ROOT', 'FAKE_PYMTP_ERRED_MARKER')}
        self.addCleanup(self._restore_env)
        # A udev-ready marker tree: libmtp-runtime publishes /dev/libmtp-<sysname> only
        # after mtp-probe accepts a device, and mtp_test opens THAT device directly rather
        # than probing every MTP device on the rig (the parallel-probe race #3790 fixed).
        # mirrors the real layout under one root, so <tmp>/sys/bus/usb/devices/1-1 reads
        # as the stand-in for /sys/bus/usb/devices/1-1 that it is
        dev = tmp / 'sys/bus/usb/devices/1-1'
        usbdev = tmp / 'dev/bus/usb/001'
        markers = tmp / 'dev'                  # created by usbdev's parents=True
        dev.mkdir(parents=True); usbdev.mkdir(parents=True)
        (dev / 'idVendor').write_text('cafe\n')
        (dev / 'idProduct').write_text('4017\n')
        (dev / 'serial').write_text(self.board['uid'] + '\n')
        (dev / 'busnum').write_text('1\n')
        (dev / 'devnum').write_text('2\n')
        node = usbdev / '002'
        node.write_bytes(b'')
        (markers / 'libmtp-1-1').symlink_to(node)
        os.environ['HIL_MTP_FAKE_ROOT'] = str(tmp)
        os.environ['FAKE_PYMTP_ERRED_MARKER'] = str(tmp / 'erred')
        os.environ['FAKE_PYMTP_UID'] = self.board['uid']
        os.environ['FAKE_PYMTP_LOGO'] = str(logo)
        os.environ['FAKE_PYMTP_FILE1'] = self.readme
        stubs = os.path.join(TEST_DIR, 'stubs')
        pp = self.saved_env['PYTHONPATH']
        os.environ['PYTHONPATH'] = stubs if not pp else f'{stubs}:{pp}'
        # pymtp is vendored next to mtp_test.py, and a script's own dir (sys.path[0])
        # outranks PYTHONPATH — safe-path mode (3.11+) drops it so the fake wins there
        os.environ['PYTHONSAFEPATH'] = '1'
        for name in ('_enum_timeout', 'MTP_SESSION_MARGIN'):
            self.addCleanup(setattr, hil_test, name, getattr(hil_test, name))
        hil_test._enum_timeout = 1   # the wait these tests must outlast; keep it small
        # the session scratch files land in cwd
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(tmp)

    def _restore_env(self):
        for k, v in self.saved_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


@unittest.skipIf(sys.version_info < (3, 11), 'fake-pymtp steering needs PYTHONSAFEPATH')
@unittest.skipUnless(sys.platform.startswith('linux'), 'Linux /proc: mtp_test.py --pidfile reads /proc/self/stat')
class DeviceMtp(_MtpFakeRig, unittest.TestCase):
    """test_device_mtp end to end: the real mtp_test.py subprocess under run_cmd,
    with the scripted pymtp fake steered in via PYTHONPATH."""

    def test_mtp_session_passes_against_scripted_device(self):
        os.environ['FAKE_PYMTP_MODE'] = 'ok'
        hil_test.test_device_mtp(self.board)  # no exception

    def test_absent_device_fails_cleanly(self):
        os.environ['FAKE_PYMTP_MODE'] = 'absent'
        finished, exc = run_bounded(lambda: hil_test.test_device_mtp(self.board), 30)
        self.assertTrue(finished)
        self.assertIsInstance(exc, AssertionError)
        self.assertIn('MTP device not found', str(exc))

    def test_libmtp_error_on_one_poll_retries_instead_of_dying(self):
        """pymtp raises for USB_LAYER/PTP_LAYER errors -- routine on the first poll
        after a flash. An unguarded raise skipped the whole enumeration budget."""
        os.environ['FAKE_PYMTP_MODE'] = 'error_then_ok'
        hil_test.test_device_mtp(self.board)   # retries past the error, then passes

    def test_libmtp_error_every_poll_fails_cleanly(self):
        os.environ['FAKE_PYMTP_MODE'] = 'error'
        finished, exc = run_bounded(lambda: hil_test.test_device_mtp(self.board), 30)
        self.assertTrue(finished)
        self.assertIsInstance(exc, AssertionError)

    def _timed_out_session(self, alive):
        """test_device_mtp over a session run_cmd times out, `alive` standing in for the survival check."""
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)
        hil_test.board_wedged = ''
        os.environ['FAKE_PYMTP_MODE'] = 'hang'
        hil_test.MTP_SESSION_MARGIN = 3
        recorded = []

        def check(pidfile):
            recorded.append(Path(pidfile).read_text().split())
            return alive(pidfile)
        usbtest_harness.patch(self, hil_test, '_session_alive', check)
        finished, exc = run_bounded(lambda: hil_test.test_device_mtp(self.board), 25)
        self.assertTrue(finished)
        self.assertIsInstance(exc, AssertionError)
        self.assertEqual([len(r) for r in recorded], [2], 'the child records "<pid> <starttime>" first')
        return exc

    def test_a_reaped_timeout_latches_no_wedge(self):
        exc = self._timed_out_session(hil_test._session_alive)
        self.assertIn('the session was reaped', str(exc))
        self.assertEqual(hil_test.board_wedged, '')

    def test_a_session_that_outlives_its_kill_latches_the_wedge(self):
        # rc 124 alone is not the wedge: only a session still holding the device stops retries and the park
        exc = self._timed_out_session(lambda pidfile: 'pid 4242')
        self.assertIn('MTP session pid 4242 outlived SIGKILL', str(exc))
        self.assertEqual(hil_test.board_wedged, 'fakeboard: MTP session pid 4242 outlived SIGKILL and holds the device')
        self.assertFalse(hil_test._should_park(self.board, False), 'no park through the held node')



class SessionPidfile(unittest.TestCase):
    """session_child.write_pidfile's record, read back by hil_test._session_alive."""

    @unittest.skipUnless(sys.platform.startswith('linux'), 'Linux /proc')
    def test_the_record_round_trips_and_a_recycled_or_missing_pid_is_told_apart(self):
        with TemporaryDirectory() as d:
            pidfile = Path(d) / 'pid'
            session_child.write_pidfile(str(pidfile))
            self.assertEqual(hil_test._session_alive(str(pidfile)), f'pid {os.getpid()}')
            pid, start = pidfile.read_text().split()
            pidfile.write_text(f'{pid} {int(start) + 1}\n')
            self.assertEqual(hil_test._session_alive(str(pidfile)), '', 'another starttime is a recycled pid')
            pidfile.write_text('')
            self.assertEqual(hil_test._session_alive(str(pidfile)), 'with an unrecorded pid')

    def test_stat_fields_are_split_after_the_last_paren(self):
        with TemporaryDirectory() as d:
            stat = Path(d) / 'stat'
            stat.write_text('42 (a) b) S ' + ' '.join(map(str, range(4, 22))) + ' 777 0\n')
            self.assertEqual(session_child.proc_state_start(str(stat)), ('S', '777'))
            stat.write_text('42 (a) S 1 2\n')
            self.assertIsNone(session_child.proc_state_start(str(stat)), 'a short record')
            stat.write_text('42 a S ' + ' '.join(map(str, range(4, 24))) + '\n')
            self.assertIsNone(session_child.proc_state_start(str(stat)), 'a record without the comm parenthesis')
            self.assertIsNone(session_child.proc_state_start(str(Path(d) / 'gone')))

    def test_an_unreadable_identity_writes_no_record(self):
        usbtest_harness.patch(self, session_child, 'proc_state_start', lambda path: None)
        with TemporaryDirectory() as d:
            pidfile = Path(d) / 'pid'
            with self.assertRaises(RuntimeError):
                session_child.write_pidfile(str(pidfile))
            self.assertFalse(pidfile.exists())

    @unittest.skipUnless(sys.platform.startswith('linux'), 'Linux /proc')
    def test_a_live_thread_behind_an_exited_leader_keeps_the_session_alive(self):
        # defensive: a live non-leader thread behind an exited (Z) leader still counts as the session alive
        child = ('import ctypes, sys, threading, time\n'
                 'import session_child\n'
                 'session_child.write_pidfile(sys.argv[1])\n'
                 'threading.Thread(target=time.sleep, args=(30,)).start()\n'
                 'ctypes.CDLL(None).pthread_exit(None)\n')
        with TemporaryDirectory() as d:
            pidfile = Path(d) / 'pid'
            p = subprocess.Popen([sys.executable, '-c', child, str(pidfile)], cwd=os.path.dirname(TEST_DIR))
            self.addCleanup(p.wait)
            self.addCleanup(p.kill)
            deadline = time.monotonic() + 10
            while (session_child.proc_state_start(f'/proc/{p.pid}/stat') or ('',))[0] != 'Z':
                self.assertLess(time.monotonic(), deadline, 'the leader never exited')
                time.sleep(0.05)
            self.assertEqual(hil_test._session_alive(str(pidfile)), f'pid {p.pid}')
            p.kill()
            p.wait()
            self.assertEqual(hil_test._session_alive(str(pidfile)), '', 'a reaped session is not alive')


class ThroughputPayloadBound(unittest.TestCase):
    """An unknown link speed must pick the FS payload, and each dd must be bounded by the
    payload actually requested."""

    def test_only_a_read_high_speed_gets_the_big_payload(self):
        for speed in (None, '12', '1.5'):
            self.assertTrue(hil_test.link_is_fs(speed), f'{speed!r} must scale as FS')
        for speed in ('480', '5000', '10000'):
            self.assertFalse(hil_test.link_is_fs(speed))

    def test_dd_bound_scales_with_the_payload_and_stays_bounded(self):
        self.assertGreater(hil_test.dd_timeout(16), hil_test.dd_timeout(1))
        self.assertGreaterEqual(hil_test.dd_timeout(1), 30)  # setup + flush floor
        # still an INNER bound: run_cmd's own timeout must stay the outer one
        self.assertLess(hil_test.dd_timeout(16), hil_test.hil_util.CMD_TIMEOUT)


class ThroughputScratchFile(unittest.TestCase):
    """The MSC read-back file is private to its attempt and removed however the attempt ends."""

    def setUp(self):
        from helper import hil_util, usb_observe
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        node = str(Path(tmp.name) / 'node')
        Path(node).touch()
        usbtest_harness.patch(self, hil_test, 'get_disk_dev', lambda *a: node)
        usbtest_harness.patch(self, hil_util, 'get_serial_dev', lambda *a: node)
        usbtest_harness.patch(self, usb_observe, 'usb_scan', lambda **k: [])
        usbtest_harness.patch(self, sys, 'stdout', usbtest_harness.Out())
        # a space in the scratch dir makes the dd commands carry a shell-quoted path
        spaced = Path(tmp.name) / 'tmp dir'
        spaced.mkdir()
        usbtest_harness.patch(self, hil_test.tempfile, 'tempdir', str(spaced))
        self.cmds, self.fail = [], ''

        def run_cmd(cmd, **k):
            self.cmds.append(cmd)
            rc = 1 if self.fail and self.dd_scratch(cmd, (f'{self.fail}=',)) else 0
            return types.SimpleNamespace(returncode=rc, stdout=b'1048576 bytes copied, 1 s, 1.0 MB/s')
        usbtest_harness.patch(self, hil_util, 'run_cmd', run_cmd)

    @staticmethod
    def dd_scratch(cmd, ops=('if=', 'of=')):
        """The scratch path a dd command names in one of `ops`, decoded from its shell quoting."""
        if not isinstance(cmd, str) or 'cdc_msc_tp_' not in cmd:
            return None
        return next((t.split('=', 1)[1] for t in shlex.split(cmd)
                     if t.startswith(ops) and 'cdc_msc_tp_' in t), None)

    def scratch(self):
        return [p for p in map(self.dd_scratch, self.cmds) if p]

    def test_each_attempt_gets_its_own_file_and_removes_it(self):
        seen = set()
        for fail in ('', 'of', 'if', ''):   # pass, failed read, failed write, pass
            with self.subTest(fail=fail):
                self.cmds, self.fail = [], fail
                if fail:
                    with self.assertRaisesRegex(AssertionError, 'MSC dd (read|write) failed'):
                        hil_test.test_device_cdc_msc_throughput({'uid': 'U'})
                else:
                    hil_test.test_device_cdc_msc_throughput({'uid': 'U'})
                path, = set(self.scratch())
                self.assertFalse(os.path.exists(path))
                seen.add(path)
        self.assertEqual(len(seen), 4, "a later attempt reused an earlier one's file")


class UsbtmcCell(unittest.TestCase):
    """A session that exits 0 must have reported a case: an empty one is no pass."""

    def cell(self, out):
        usbtest_harness.patch(self, hil_test, '_run_session', lambda *a: (0, out))
        return hil_test.test_device_usbtmc({'name': 'b', 'uid': 'U'})

    def test_empty_output_fails_and_passes_and_skips_count(self):
        for out in ('', 'found device U\n'):
            with self.subTest(out=out), self.assertRaisesRegex(AssertionError, 'no case results'):
                self.cell(out)
        self.assertEqual(self.cell('PASS a\nPASS b\n'), '✅ 2/2')
        self.assertEqual(self.cell('PASS a\nSKIP b (high speed)\n'), '✅ 1/2 (1 skipped)')
        self.assertEqual(self.cell('SKIP b (high speed)\n'), '✅ 0/1 (1 skipped)')


class MidiDevice(unittest.TestCase):
    """The by-id lookup survives a link that vanishes or names no control node."""

    def lookup(self, links):
        def readlink(path):
            target = links[path]
            if isinstance(target, Exception):
                raise target
            return target
        usbtest_harness.patch(self, hil_test.glob, 'glob', lambda pattern: list(links))
        usbtest_harness.patch(self, hil_test.os, 'readlink', readlink)
        usbtest_harness.patch(self, hil_test.os.path, 'exists', lambda p: p == '/dev/snd/midiC3D0')
        return hil_test.get_midi_dev('U')

    def test_a_vanished_or_malformed_link_is_skipped(self):
        self.assertEqual(self.lookup({'a': FileNotFoundError('gone'), 'b': '../controlC3'}), '/dev/snd/midiC3D0')
        self.assertEqual(self.lookup({'a': '../pcmC3D0p', 'b': '../controlCx', 'c': '../controlC3'}),
                         '/dev/snd/midiC3D0')
        self.assertIsNone(self.lookup({'a': FileNotFoundError('gone')}))
        self.assertIsNone(self.lookup({'a': '../controlC4'}))   # its midi node is not there yet


class FindDeviceCache(unittest.TestCase):
    """usbtest.find_device is agentrc's hil_usbtest.find_device for 0525:a4a0, reading the sysfs
    root the harness's usb_observe names: one module, so a patched root reaches it."""

    def setUp(self):
        import usbtest
        from helper import usb_observe
        self.usbtest = usbtest
        self.tmp = TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        usbtest_harness.patch(self, usb_observe, 'SYS_USB_DEVICES', self.tmp.name)
        cache = usbtest.hil_usbtest._DEV_CACHE
        cache.clear()
        self.addCleanup(cache.clear)
        self._dev('1-2', 'AAAA', devnum=2)
        self._dev('1-3', 'BBBB', devnum=3)

    def _dev(self, sysname, serial, devnum):
        d = Path(self.tmp.name) / sysname
        shutil.rmtree(d, ignore_errors=True)   # a re-enumeration: a new sysfs node
        d.mkdir()
        for name, val in (('idVendor', self.usbtest.VID), ('idProduct', self.usbtest.PID),
                          ('serial', serial), ('busnum', '1'), ('devnum', str(devnum)),
                          ('speed', '480'), ('bcdDevice', '0104')):
            (d / name).write_text(val + '\n')

    def found(self, serial='BBBB'):
        dev = self.usbtest.find_device(serial)
        return dev and dev.get('ambiguous') or dev and (dev['sysname'], dev['serial'], dev['node'])

    def test_it_is_the_providers_lookup_over_the_harness_usb_observe(self):
        # the provider's own suite owns the cache (renumber, re-enumeration, vanished device)
        self.assertEqual(self.found(), ('1-3', 'BBBB', '/dev/bus/usb/001/003'))
        self.assertEqual(self.usbtest.find_device('BBBB')['tier'], 4)
        self._dev('1-4', 'bbbb', devnum=6)   # a dual-port part's stale port: reported, never resolved
        self.assertEqual(self.found(), ['1-3', '1-4'])


class ReRunSpecNamesOnlyWhatFailed(unittest.TestCase):
    """The pool-guard path used to leave this unwritten -- and a fresh run has already
    unlinked it -- so build.yml's re-run step found nothing and GitHub re-tested all ~26
    boards to find the one that wedged."""

    def test_only_failed_boards_and_their_failed_tests(self):
        with TemporaryDirectory() as td:
            d = Path(td)
            spec = d / 'cfg.failed'
            hil_test._write_failed_spec(spec, d, [
                ('good', 0, [], None, 1.0),
                ('bad', 2, ['device/cdc_msc'], None, 1.0),
                ('wedged', 1, [], None, 0.0),          # never reported: no test list
            ])
            got = spec.read_text()
        self.assertIn('-b bad', got)
        self.assertIn('-bt bad:device/cdc_msc', got)
        self.assertIn('-b wedged', got)
        self.assertNotIn('good', got)

    def test_an_all_green_run_removes_a_stale_spec(self):
        with TemporaryDirectory() as td:
            d = Path(td)
            spec = d / 'cfg.failed'
            spec.write_text('--accumulate -b stale')
            hil_test._write_failed_spec(spec, d, [('good', 0, [], None, 1.0)])
            self.assertFalse(spec.exists(), 'a stale spec would re-run last time\'s boards')


class _FakeProc:
    """A killed testusb child: `reaps` says whether wait() returns or times out."""
    def __init__(self, reaps: bool):
        self.reaps, self.waits = reaps, []

    def wait(self, timeout=None):
        self.waits.append(timeout)
        if not self.reaps:
            raise subprocess.TimeoutExpired('testusb', timeout)


class RunCaseConfirmsByReap(unittest.TestCase):
    """HUNG is 'SIGKILL not reaped in 5 s', which a finite hold on the DUT's device lock also
    produces. The provider watches our child for WEDGE_CONFIRM_S to tell the two apart (#3944,
    tested in agentrc); through usbtest's run_case the watch is this harness's window and a
    HUNG case keeps the child handle main() watches after the recovery step."""

    def test_a_child_still_stuck_after_the_window_is_hung_with_its_handle(self):
        import usbtest

        class Popen:
            def __init__(self, cmd, **kw):
                self.cmd = cmd

            def communicate(self, timeout=None):
                raise subprocess.TimeoutExpired(self.cmd, timeout)

            def kill(self):
                pass

            def wait(self, timeout=None):
                self.waited = timeout
                raise subprocess.TimeoutExpired(self.cmd, timeout)

        usbtest_harness.patch(self, usbtest.hil_usbtest.subprocess, 'Popen', Popen)
        usbtest_harness.patch(self, usbtest.hil_usbtest, 'dmesg_tail', lambda: '')
        usbtest_harness.patch(self, usbtest.hil_usbtest, 'node_writable', lambda node: True)
        r = usbtest.run_case(1, dict(usbtest_harness.DEV), '/bin/true', False, 7)
        self.assertEqual((r['status'], r['num']), ('HUNG', 1))
        self.assertEqual(r['_proc'].waited, usbtest.WEDGE_CONFIRM_S)


class HangRecoveryOnTheMainPath(unittest.TestCase):
    """The transitions through usbtest.main(): a HUNG case aborts the battery; ONE recovery
    step runs through the convoy-safe flasher (reset where it has one, else reflash); the
    child reaping afterwards is the only thing that clears `wedged`; a late-cleared timeout
    also aborts but is not a wedge."""

    def _main(self, proc=None, recover=None, reset=True, raising_reset=False, late=False):
        """Returns (json or None, stderr, exception or None, sysfs writes). self.ladder
        records the recovery's lookups, resets, settles and reflashes in order."""
        import usbtest
        writes = []
        self.ladder = []

        def patch(obj, name, value):
            usbtest_harness.patch(self, obj, name, value)

        def run_case(num, d, tu, quick, timeout):
            if late:
                return {'num': num, 'name': 'x', 'params': '', 'status': 'FAIL', 'late_cleared': True,
                        'detail': 'timeout after 7s (the kill landed 3s late)'}
            return {'num': num, 'name': 'x', 'params': '', 'status': 'HUNG',
                    'detail': f'testusb stuck in D state after {timeout}s', '_proc': proc}
        usbtest_harness.stub_device(self, usbtest, run_case)
        patch(usbtest, 'bind_usbtest', lambda d: None)
        patch(usbtest.hil_usbtest, 'sysfs_write', lambda verb, *args: writes.append((verb, *args)))
        patch(usbtest.time, 'sleep', lambda s: self.ladder.append(('sleep', s)))
        if recover:
            # a convoy-safe openocd board whose reset and reflash are stubs
            patch(hil_flash, 'convoy_safe', lambda f: True)
            self.flashed = []          # every in-run reflash attempted
            patch(hil_flash, 'flash_openocd', lambda board, fw, **kw: self.flashed.append((fw, kw.get('timeout')))
                  or self.ladder.append('flash') or types.SimpleNamespace(returncode=0, stdout=b'', stderr=b''))

            def reset_primitive(name):
                self.ladder.append(('lookup', name))
                if not reset:
                    return None

                def _reset(board, timeout):
                    self.ladder.append(('reset', board['name'], timeout))
                    if raising_reset:
                        raise RuntimeError('probe gone')
                    return types.SimpleNamespace(returncode=0)
                return _reset
            patch(hil_flash, 'reset_primitive', reset_primitive)
        usbtest_harness.argv(self, '--timeout', '7')
        if recover:
            sys.argv += ['--recover-board', json.dumps({'name': 'b', 'flasher': {
                'name': 'openocd', 'vid_pid': '0x1 0x2', 'args': '', **(recover if isinstance(recover, dict) else {})}}),
                         '--recover-fw', '/tmp/fw.elf']
        out, err, exc = usbtest_harness.Out(), io.StringIO(), None
        with redirect_stdout(out), redirect_stderr(err):
            try:
                usbtest.main()
            except Exception as e:   # noqa: BLE001 - the test inspects it
                exc = e
        data = json.loads(out.getvalue()) if out.getvalue().strip() else None
        return data, err.getvalue(), exc, writes

    def test_a_late_cleared_timeout_aborts_the_battery_but_is_not_a_wedge(self):
        data, err, exc, writes = self._main(late=True)
        self.assertIsNone(exc)
        self.assertFalse(data['wedged'])
        self.assertEqual(data['cases'][0]['status'], 'FAIL')
        self.assertIn('not a wedge', err)
        self.assertNotIn('unrecovered hang', err)
        self.assertEqual(writes, [], 'a standalone run wrote to sysfs')

    def test_a_hang_without_recovery_flags_stays_wedged_and_nothing_is_written(self):
        data, err, _exc, writes = self._main(proc=_FakeProc(reaps=True))
        self.assertTrue(data['wedged'])
        self.assertEqual(data['cases'][0]['status'], 'HUNG')
        self.assertNotIn('_proc', data['cases'][0])
        self.assertIn('unrecovered hang', err)
        self.assertEqual(writes, [])

    def test_an_unknown_recovery_flasher_leaves_the_wedge_unrecovered(self):
        data, err, exc, writes = self._main(proc=_FakeProc(reaps=True), recover={'name': 'nosuch'})
        self.assertIsNone(exc)
        self.assertTrue(data['wedged'])
        self.assertIn('recovery unavailable', err)
        self.assertEqual(self.ladder, [], 'an unknown flasher must not reach the reset or the reflash')
        self.assertEqual(writes, [])

    def _steps(self):
        import usbtest
        names = {('reset', 'b', usbtest.RECOVER_RESET_TIMEOUT): 'reset',
                 ('sleep', usbtest.RECOVER_SETTLE): 'settle', 'flash': 'flash'}
        return [names.get(e, e) for e in self.ladder if e[0] != 'lookup']

    def test_a_reset_that_frees_the_child_clears_the_wedge(self):
        proc = _FakeProc(reaps=True)
        data, err, exc, _w = self._main(proc=proc, recover=True)
        self.assertIsNone(exc)
        self.assertFalse(data['wedged'])
        self.assertEqual(self._steps(), ['reset', 'settle'], 'reset first, then settle, never a reflash')
        self.assertEqual(self.flashed, [])
        self.assertEqual(proc.waits, [__import__('usbtest').RECOVER_REAP])
        self.assertIn('recovery freed the device', err)

    def test_a_reset_that_leaves_the_child_stuck_keeps_the_wedge(self):
        data, err, _exc, _w = self._main(proc=_FakeProc(reaps=False), recover=True)
        self.assertTrue(data['wedged'])
        self.assertEqual(self._steps(), ['reset', 'settle'])
        self.assertIn('still in D state', err)
        self.assertIn('unrecovered hang', err)

    def test_no_reset_primitive_reflashes_the_firmware_under_test(self):
        import usbtest
        data, _err, exc, _w = self._main(proc=_FakeProc(reaps=True), recover=True, reset=False)
        self.assertIsNone(exc)
        self.assertFalse(data['wedged'])
        self.assertEqual(self._steps(), ['flash', 'settle'])
        self.assertEqual(self.flashed, [('/tmp/fw.elf', usbtest.RECOVER_FLASH_TIMEOUT)])

    def test_a_step_that_raises_still_settles_and_checks_the_child(self):
        proc = _FakeProc(reaps=True)
        data, err, exc, _w = self._main(proc=proc, recover=True, raising_reset=True)
        self.assertIsNone(exc)
        self.assertIn('recovery step raised', err)
        self.assertEqual(self._steps(), ['reset', 'settle'])
        self.assertFalse(data['wedged'], 'the reset landed before the flasher raised')

    def test_the_settle_keeps_its_validated_minimum(self):
        import usbtest
        self.assertGreaterEqual(usbtest.RECOVER_SETTLE, 5, 'validated minimum: metro_m4_express UF2 double-tap')


class UnidentifiedDeviceIsNotAHang(unittest.TestCase):
    """The ambiguous and unreadable-serial aborts latch `wedged` with no HUNG case, so
    nothing is known to hold the usbfs lock: stderr names the abort, not the lock."""

    def _stderr(self, live, stranded):
        import usbtest

        def patch(obj, name, value):
            usbtest_harness.patch(self, obj, name, value)
        usbtest_harness.stub_device(self, usbtest, lambda num, d, tu, quick, timeout: {
            'num': num, 'name': 'x', 'params': '', 'status': 'PASS'})
        found = iter([dict(usbtest_harness.DEV), live])
        patch(usbtest, 'find_device', lambda serial: next(found))
        patch(usbtest, '_uo', lambda: types.SimpleNamespace(path_stranded=lambda p: stranded,
                                                           SYS_USB_DEVICES='/sys/bus/usb/devices'))
        patch(usbtest, 'bind_usbtest', lambda d: None)
        usbtest_harness.argv(self)
        out, err = usbtest_harness.Out(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            usbtest.main()
        self.assertTrue(json.loads(out.getvalue())['wedged'])
        self.assertNotIn('usbfs lock', err.getvalue())
        return err.getvalue()

    def test_an_ambiguous_serial_names_the_abort(self):
        self.assertIn('matches more than one device', self._stderr({'ambiguous': ['1-1', '1-2']}, False))

    def test_an_unreadable_serial_names_the_abort(self):
        self.assertIn('its serial read gave up', self._stderr(None, True))


@unittest.skipUnless(sys.platform.startswith('linux'), 'Linux /proc: mtp_test.py --pidfile reads /proc/self/stat')
class MtpGioOrdering(_MtpFakeRig, unittest.TestCase):
    """gio must not run until the device is READY.

    gvfs claims an MTP device only AFTER udev probing, so the mount this unmounts cannot
    exist before /dev/libmtp-<sysname> is published -- an unmount issued earlier is a
    guaranteed no-op that still forks a process, and it leaves the window between the
    unmount and the open unprotected, which is the hang it exists to prevent. Running it
    per poll iteration also forks one gio per second of the enumeration budget."""

    def setUp(self):
        super().setUp()
        tmp = Path(self.tmp.name)
        self.gio_log = tmp / 'gio.log'
        binn = tmp / 'bin'; binn.mkdir()
        (binn / 'gio').write_text('#!/bin/sh\necho "$@" >> "$GIO_LOG"\n')
        (binn / 'gio').chmod(0o755)
        for k in ('PATH', 'GIO_LOG'):
            old = os.environ.get(k)
            self.addCleanup(lambda k=k, v=old: os.environ.__setitem__(k, v)
                            if v is not None else os.environ.pop(k, None))
        os.environ['GIO_LOG'] = str(self.gio_log)
        os.environ['PATH'] = f'{binn}:{os.environ["PATH"]}'

    def _gio_calls(self):
        return self.gio_log.read_text().splitlines() if self.gio_log.exists() else []

    def test_gio_does_not_run_before_the_device_is_ready(self):
        (Path(self.tmp.name) / 'dev' / 'libmtp-1-1').unlink()   # never becomes ready
        os.environ['FAKE_PYMTP_MODE'] = 'absent'
        run_bounded(lambda: hil_test.test_device_mtp(self.board), 30)
        calls = self._gio_calls()
        self.assertEqual(calls, [], f'gio ran {len(calls)}x with no device ready: {calls}')

    def test_gio_still_runs_once_the_device_is_ready(self):
        """The guard must delay the unmount, not delete it."""
        os.environ['FAKE_PYMTP_MODE'] = 'ok'
        hil_test.test_device_mtp(self.board)
        self.assertTrue(self._gio_calls(), 'gio never ran for a ready device')


class MtpGioFallthrough(unittest.TestCase):
    """The missing-gio path must fall THROUGH to detection. `continue` there skips the
    deadline check and the sleep as well, spinning at 100% CPU until the caller's outer
    kill — reported as a wedged DUT for a missing apt package."""

    def test_a_missing_gio_still_bounds_the_session(self):
        import subprocess
        with TemporaryDirectory() as td:
            env = {**os.environ, 'PATH': td,          # no gio, no anything
                   'PYTHONPATH': os.path.join(TEST_DIR, 'stubs'),
                   'FAKE_PYMTP_MODE': 'none', 'PYTHONSAFEPATH': '1'}
            t0 = time.monotonic()
            r = subprocess.run([sys.executable,
                                str(Path(TEST_DIR).parents[0] / 'mtp_test.py'),
                                '--uid', 'CAFE01', '--timeout', '1'],
                               capture_output=True, text=True, timeout=60, env=env)
            elapsed = time.monotonic() - t0
        self.assertLess(elapsed, 30, f'did not honour --timeout 1 ({elapsed:.1f}s)')
        self.assertNotEqual(r.returncode, 0)
        # The assertions above are satisfied by an immediate CRASH, which is exactly what
        # shipped through this test once: `pass` left gio unbound and the next line
        # dereferenced it. Assert the behaviour the docstring names -- it POLLED for the
        # device (so it spent its budget) and did not die on a traceback.
        self.assertGreater(elapsed, 0.8,
                           f'exited without polling ({elapsed:.1f}s) -- it crashed')
        self.assertNotIn('Traceback', r.stderr)
        self.assertIn('MTP device not found', r.stdout + r.stderr)


class RunWhileContract(unittest.TestCase):
    """The read-while-we-write runner. Its child can still outlast SIGKILL, and is then
    abandoned with our pipe ends closed."""

    def setUp(self):
        from helper import hil_util
        self.hil_util = hil_util

    def test_an_error_in_work_is_not_swallowed(self):
        """A `return` inside the reap's `finally` discarded it: an assert in the CDC
        write half vanished and the caller went on to compare data it never sent."""
        def boom():
            raise AssertionError('the write failed')
        with self.assertRaises(AssertionError):
            self.hil_util.run_alongside(['sh', '-c', 'printf X'], boom, 5)

    def test_the_child_is_reaped_even_when_work_raises(self):
        """Checked on our own child, never by a machine-wide pgrep: an identical child of
        another run (parallel pre-commit in another worktree) read as our leak."""
        argv = ['sleep', '20']
        stranger = subprocess.Popen(argv)
        self.addCleanup(stranger.wait)
        self.addCleanup(stranger.kill)
        children = []
        real_popen = subprocess.Popen

        def spy(a, **kw):
            children.append(real_popen(a, **kw))
            return children[-1]

        def boom():
            raise AssertionError('x')
        usbtest_harness.patch(self, subprocess, 'Popen', spy)
        with self.assertRaises(AssertionError):
            self.hil_util.run_alongside(argv, boom, 1)
        (child,) = children
        # read before any poll()/wait() of ours, which would reap a leaked child itself
        self.assertIsNotNone(child.returncode, 'work() raising leaked the child')
        with self.assertRaises(ChildProcessError):
            os.waitpid(child.pid, os.WNOHANG)

    def test_an_abandoned_child_is_in_its_own_session(self):
        """killpg on it reaps whatever it spawned, and it cannot take our group with it."""
        import subprocess
        pgids = {}

        def check():
            time.sleep(0.2)
            pgids['child'] = os.getpgid(self._proc_pid)

        real_popen = subprocess.Popen

        def spy(argv, **kw):
            p = real_popen(argv, **kw)
            self._proc_pid = p.pid
            return p
        self.addCleanup(setattr, subprocess, 'Popen', real_popen)
        subprocess.Popen = spy
        self.hil_util.run_alongside(['sleep', '0.5'], check, 5)
        subprocess.Popen = real_popen
        self.assertNotEqual(pgids['child'], os.getpgid(0))


class UsbtestOuterBoundIsOneValue(unittest.TestCase):
    """run_cmd's kill is the ONE bound, and it must carry a recovery reserve only when a
    recovery can actually run. Otherwise a board on a path that cannot recover holds its
    board process idle for the difference."""

    def _invoke(self, flasher, skip_flash=False, recover=None):
        from helper import hil_util, usb_observe

        td = TemporaryDirectory()
        self.addCleanup(td.cleanup)
        dev = Path(td.name) / '1-1'
        dev.mkdir()
        for attr, val in (('serial', 'UID1'), ('idVendor', '0525'), ('idProduct', 'a4a0')):
            (dev / attr).write_text(val + '\n')

        def patch(obj, name, value):
            self.addCleanup(setattr, obj, name, getattr(obj, name))
            setattr(obj, name, value)

        seen = {}

        def fake_run(cmd, **kw):
            import subprocess
            seen['cmd'], seen['timeout'] = cmd, kw.get('timeout')
            return subprocess.CompletedProcess(cmd, 1, stdout=b'', stderr=b'stub')

        patch(usb_observe, 'SYS_USB_DEVICES', str(dev.parent))
        patch(hil_test, 'USBTEST_SETTLE', 0)   # see no_settle
        patch(hil_test, 'skip_flash', skip_flash)
        patch(hil_test, '_current_fw', '/tmp/fw.elf')
        patch(hil_util, 'run_cmd', fake_run)
        board = {'name': 'b', 'uid': 'UID1', 'flasher': flasher}
        if recover is not None:
            board['flasher_recover'] = recover
        with self.assertRaises(hil_test.TestFail):
            hil_test.test_device_usbtest(board)
        return seen

    def test_a_recoverable_board_reserves_the_recovery_budget(self):
        import usbtest
        flasher = {'name': 'openocd', 'vid_pid': '0x1366 0x1024',
                   'args': '-f target/rp2040.cfg'}
        seen = self._invoke(flasher)
        want = (hil_test.USBTEST_BATTERY_BUDGET + hil_test.USBTEST_OVERSHOOT
                + usbtest.recovery_reserve(flasher))
        self.assertEqual(seen['timeout'], want)

    def test_the_reserve_follows_the_flasher_not_a_fleet_constant(self):
        """A flasher with a reset primitive reserves the reset bound, one without (esptool)
        the reflash bound: the difference is dead time a board process would otherwise hold."""
        import usbtest
        ocd = self._invoke({'name': 'openocd', 'vid_pid': '0x1366 0x1024',
                            'args': '-f target/rp2040.cfg'})
        esp = self._invoke({'name': 'esptool', 'args': ''})
        self.assertEqual(esp['timeout'] - ocd['timeout'],
                         usbtest.RECOVER_FLASH_TIMEOUT - usbtest.RECOVER_RESET_TIMEOUT)

    def test_a_board_with_no_recovery_does_not_pay_for_one(self):
        import usbtest
        seen = self._invoke({'name': 'jlink', 'uid': 'X'})   # never convoy_safe
        # It does not carry the RECOVERY reserve it cannot spend, only the window in which
        # the child watches a HUNG node before calling it a wedge (#3944): that runs on
        # every path, and an outer kill inside it loses the JSON and the verdict.
        self.assertEqual(seen['timeout'],
                         hil_test.USBTEST_BATTERY_BUDGET + hil_test.USBTEST_OVERSHOOT
                         + usbtest.WEDGE_CONFIRM_S)
        # ...but it MUST still exceed the child's own --budget. The battery checks the
        # budget before dispatching, so it can overshoot by one already-started case; an
        # equal bound SIGKILLs it just as it goes to print, turning ~29 real per-case
        # verdicts into "usbtest did not run" and re-paying the whole battery on retry.
        toks = seen['cmd'].split()
        budget = int(toks[toks.index('--budget') + 1])
        case_timeout = int(toks[toks.index('--timeout') + 1])
        self.assertGreaterEqual(seen['timeout'] - budget, case_timeout,
                                'the outer kill can land mid-case, before the JSON')

    def test_a_jlink_board_recovers_through_its_flasher_recover_entry(self):
        """The roster's optional second flasher (#3945): the primary stays JLinkExe, which
        is never convoy-safe, so the reserve and the --recover-board JSON both follow the
        openocd entry -- with the firmware jlink flashed, not a re-derived one."""
        import json
        import shlex
        import usbtest
        prim = {'name': 'jlink', 'uid': '779541626', 'args': '-device stm32f072rb'}
        rec = {'name': 'openocd', 'uid': '779541626',
               'args': '-f interface/jlink.cfg -c "adapter speed 4000" -f target/stm32f0x.cfg'}
        alone = self._invoke(prim)
        self.assertNotIn('--recover-board', alone['cmd'])
        seen = self._invoke(prim, recover=rec)
        self.assertEqual(seen['timeout'], hil_test.USBTEST_BATTERY_BUDGET
                         + hil_test.USBTEST_OVERSHOOT + usbtest.recovery_reserve(rec))
        toks = shlex.split(seen['cmd'])
        shipped = json.loads(toks[toks.index('--recover-board') + 1])
        self.assertEqual(shipped, {'name': 'b', 'flasher': rec})
        self.assertEqual(toks[toks.index('--recover-fw') + 1], '/tmp/fw.elf')
        # the reset step is reserved, not a reflash: reset_openocd exists, unlike esptool's
        self.assertEqual(usbtest.recovery_reserve(rec) - usbtest.recovery_reserve({'name': 'esptool'}),
                         usbtest.RECOVER_RESET_TIMEOUT - usbtest.RECOVER_FLASH_TIMEOUT)

    def test_skip_flash_still_bounds_the_child(self):
        """--skip-flash disables recovery, so the child must not be given a reserve it
        cannot spend -- but it MUST still be bounded, and the bound still covers the window
        in which the child watches a HUNG node before calling it a wedge."""
        import usbtest
        seen = self._invoke({'name': 'openocd', 'vid_pid': '0x1366 0x1024'}, skip_flash=True)
        self.assertEqual(seen['timeout'],
                         hil_test.USBTEST_BATTERY_BUDGET + hil_test.USBTEST_OVERSHOOT
                         + usbtest.WEDGE_CONFIRM_S)


class UsbtestRetryPolicy(unittest.TestCase):
    """The pool guard bounds ONE battery; the retry loop multiplies it by max_retry.
    So the loop must retry only what a retry can fix."""

    def _patch(self, obj, name, value):
        # addCleanup, not a finally: a failing assert must not leave the real module
        # patched for whatever test runs next (max_retry only exists once main() ran,
        # so restoring it means DELETING it again)
        if hasattr(obj, name):
            self.addCleanup(setattr, obj, name, getattr(obj, name))
        else:
            self.addCleanup(delattr, obj, name)
        setattr(obj, name, value)

    def _attempts(self, exc):
        """How many times test_example runs the test fn before giving up."""
        import hil_flash
        calls = []

        def fake_test(board):
            calls.append(1)
            raise exc

        self._patch(hil_flash, 'find_firmware', lambda *a, **k: Path('/nonexistent/fw.elf'))
        self._patch(hil_test, 'skip_flash', True)       # no probe, no hardware
        self._patch(hil_test, 'max_retry', 3)
        self._patch(hil_test, 'log_line', lambda *a, **k: None)
        hil_test.test_fake_example = fake_test
        self.addCleanup(delattr, hil_test, 'test_fake_example')
        hil_test.test_example({'name': 'b', 'uid': 'u', 'flasher': {'name': 'openocd'}},
                              'v', 'fake/example')
        return len(calls)

    def test_a_per_case_verdict_is_not_retried(self):
        # re-running the battery only re-observes a number the JSON already reported
        self.assertEqual(self._attempts(hil_test.TestFail('29/30', parsed=True)), 1)

    def test_a_transient_failure_is_retried(self):
        self.assertEqual(self._attempts(hil_test.TestFail('usbtest did not run')), 3)

    def test_only_a_per_case_verdict_reports_final(self):
        # the report's FINAL_CELL comes from this status: hil_report.sequence never infers it from '0/N'
        for exc, want in ((hil_test.TestFail('29/30', metric='❌ 29/30', parsed=True), 'final'),
                          (hil_test.TestFail('usbtest did not run', metric='❌ 0/30'), 'fail')):
            with self.subTest(want):
                self._patch(hil_flash, 'find_firmware', lambda *a, **k: Path('/nonexistent/fw.elf'))
                self._patch(hil_test, 'skip_flash', True)
                self._patch(hil_test, 'max_retry', 2)
                self._patch(hil_test, 'log_line', lambda *a, **k: None)

                def fake_test(board, exc=exc):
                    raise exc
                self._patch(hil_test, 'test_fake_example', fake_test)
                got = hil_test.test_example({'name': 'b', 'uid': 'u', 'flasher': {'name': 'openocd'}},
                                            'v', 'fake/example')
                self.assertEqual(got, (1, want, exc.metric))


class UnwrittenTest(unittest.TestCase):
    def test_a_stub_is_a_skip_not_a_pass(self):
        """device/hid_composite_freertos asserts nothing yet: a good flash alone is no pass."""
        flashed = subprocess.CompletedProcess(args='flash', returncode=0, stdout='')
        with mock.patch.object(hil_flash, 'find_firmware', return_value=Path('/nonexistent/fw.elf')), \
                mock.patch.object(hil_flash, 'flash_primitive', return_value=lambda *a: flashed) as flash, \
                mock.patch.object(hil_test, 'reset_dut_tt', return_value=True), \
                mock.patch.object(hil_test, 'skip_flash', False), \
                mock.patch.object(hil_test, 'max_retry', 1, create=True), \
                mock.patch.object(hil_test, 'log_line'):
            got = hil_test.test_example({'name': 'b', 'uid': 'u', 'flasher': {'name': 'openocd'}}, 'v',
                                        'device/hid_composite_freertos')
        flash.assert_called_once()
        self.assertEqual(got, (0, 'skip', None))


class HungIcdiProbe(unittest.TestCase):
    def _flash(self, flasher, rc, retries=1):
        """((err_count, status), board wedged, flash calls)"""
        ret = subprocess.CompletedProcess(args='flash', returncode=rc, stdout='')
        flash = mock.Mock(return_value=ret)
        with mock.patch.object(hil_flash, 'find_firmware', return_value=Path('/nonexistent/fw.bin')), \
                mock.patch.object(hil_flash, 'flash_primitive', return_value=flash), \
                mock.patch.object(hil_flash, 'rescue_openocd', return_value=False), \
                mock.patch.object(hil_test, 'reset_dut_tt', return_value=True), \
                mock.patch.object(hil_test, 'skip_flash', False), \
                mock.patch.object(hil_test, 'max_retry', retries, create=True), \
                mock.patch.object(hil_test, 'board_wedged', ''), \
                mock.patch.object(hil_test, 'log_line'):
            got = hil_test.test_example({'name': 'b', 'uid': 'u', 'flasher': {'name': flasher}}, 'v', 'device/cdc_msc')
            return got[:2], bool(hil_test.board_wedged), flash.call_count

    def test_only_an_lm4flash_timeout_ends_the_board(self):
        for flasher, rc, wedged in (('lm4flash', 124, True), ('lm4flash', 1, False), ('openocd', 124, False)):
            with self.subTest(flasher=flasher, rc=rc):
                self.assertEqual(self._flash(flasher, rc), ((1, 'fail'), wedged, 1))

    def test_an_lm4flash_timeout_is_not_retried(self):
        self.assertEqual(self._flash('lm4flash', 124, retries=3), ((1, 'fail'), True, 1))
        self.assertEqual(self._flash('lm4flash', 1, retries=3), ((1, 'fail'), False, 3))

    def _board(self, flash_rc):
        """((err_count, failed_tests), {variant: cells}, summary, flashed) of a board, `flash_rc`: {firmware: rc}"""
        flashed = []

        def flash(_board, fw):
            flashed.append(fw)
            return subprocess.CompletedProcess(args='flash', returncode=flash_rc.get(fw, 0), stdout='')

        board = {'name': 'b', 'uid': 'U', 'flasher': {'name': 'lm4flash', 'uid': 'P'},
                 'variant': [{'name': 'v1'}, {'name': 'v2'}],
                 'tests': {'only': ['device/cdc_msc', 'device/dfu']}}
        with TemporaryDirectory() as tmp, \
                mock.patch.object(hil_test.hil_lock, 'BOARD_LOCK_DIR', tmp), \
                mock.patch.object(hil_flash, 'probe_busy', return_value=[]), \
                mock.patch.object(hil_flash, 'find_firmware', lambda variant, example, **_: f'{variant}/{example}'), \
                mock.patch.object(hil_flash, 'flash_primitive', return_value=flash), \
                mock.patch.object(hil_flash, 'rescue_openocd', return_value=False), \
                mock.patch.object(hil_test.usbtest, 'strays_on', return_value=[]), \
                mock.patch.object(hil_test, '_surviving_sessions', return_value=[]), \
                mock.patch.object(hil_test, 'reset_dut_tt', return_value=True), \
                mock.patch.object(hil_test, 'test_device_cdc_msc', return_value=None), \
                mock.patch.object(hil_test, 'test_device_dfu', return_value=None), \
                mock.patch.object(hil_test, 'skip_flash', False), \
                mock.patch.object(hil_test, 'shuffle_seed', None), \
                mock.patch.object(hil_test, 'test_only', []), \
                mock.patch.object(hil_test, 'board_test', {}), \
                mock.patch.object(hil_test, 'max_retry', 1), \
                mock.patch.object(hil_test, 'board_wedged', ''), \
                mock.patch.object(hil_test, 'log_line') as log_line:
            result = hil_test.test_board(board)
            self.logged = [call.args[0] for call in log_line.call_args_list]
            hil_test.hil_report.accumulate_report([result], Path(tmp), True)
            report = json.loads((Path(tmp) / 'hil_report.json').read_text(encoding='utf-8'))
        summary = hil_test.hil_report.summarize({'boards': [board]}, ['b'], report)['results'][0]
        return result[1:3], {name: cells for name, cells, _ in result[3]}, summary, flashed

    PASSED = {'device/cdc_msc': 'pass', 'device/dfu': 'pass'}

    def test_a_timeout_in_the_final_park_alone_fails_the_board(self):
        counted, cells, summary, flashed = self._board({'v1/device/board_test': 124})
        self.assertEqual(flashed[-1], 'v1/device/board_test')
        self.assertEqual(counted, (1, []), 'one error, and the whole board re-runs')
        self.assertEqual(cells, {'v1': {**self.PASSED, hil_test.hil_report.WEDGED_CELL: 'fail'}, 'v2': self.PASSED})
        self.assertEqual((summary['pass'], summary['wedged'], summary['detail']), (False, True, 'wedged'))
        reason = 'b: lm4flash timed out, its probe does not answer'
        for line in (f'final park: {reason}', f'board not restored (not parked: the board is wedged: {reason})'):
            self.assertTrue(any(line in got for got in self.logged), (line, self.logged))

    def test_a_park_timeout_after_a_failed_test_reruns_the_whole_board(self):
        counted, *_ = self._board({'v2/device/dfu': 1, 'v1/device/board_test': 124})
        self.assertEqual(counted, (2, []))

    def test_an_ordinary_park_failure_stays_advisory(self):
        counted, cells, summary, flashed = self._board({'v1/device/board_test': 1})
        self.assertEqual(flashed[-1], 'v1/device/board_test')
        self.assertEqual(counted, (0, []))
        self.assertEqual(cells, {'v1': self.PASSED, 'v2': self.PASSED})
        self.assertEqual((summary['pass'], summary['wedged']), (True, False))

    def test_a_timeout_before_the_park_is_charged_once(self):
        counted, cells, summary, flashed = self._board({'v2/device/dfu': 124})
        self.assertEqual(flashed[-1], 'v2/device/dfu', 'no park through a probe that does not answer')
        self.assertEqual(counted, (1, ['device/dfu']))
        self.assertEqual(cells['v1'], self.PASSED)
        self.assertEqual(cells['v2'], {**self.PASSED, 'device/dfu': 'fail', hil_test.hil_report.WEDGED_CELL: 'fail'})
        self.assertTrue(summary['wedged'])


class UsbtestOuterKillStaysRetryable(unittest.TestCase):
    """rc 124 is run_cmd's timer expiring, NOT proof the DUT is wedged -- a healthy
    battery can hit it under load. Suppressing the retry to save the budget also
    suppresses the reflash test_example does before each attempt, which is the only
    thing left to unpoison the DUT where usbtest's in-band recovery is off."""

    def setUp(self):
        from helper import usb_observe
        self.td = TemporaryDirectory()
        self.addCleanup(self.td.cleanup)
        dev = Path(self.td.name) / '1-1'
        dev.mkdir()
        # a real (readable) fake sysfs node, so the bounded reads run unmodified
        for attr, val in (('serial', 'UID1'), ('idVendor', '0525'), ('idProduct', 'a4a0')):
            (dev / attr).write_text(val + '\n')
        self.dev = dev

        def patch(obj, name, value):
            saved = getattr(obj, name)
            self.addCleanup(setattr, obj, name, saved)
            setattr(obj, name, value)

        patch(usb_observe, 'SYS_USB_DEVICES', str(dev.parent))
        patch(hil_test, 'USBTEST_SETTLE', 0)   # see no_settle
        patch(hil_test, 'skip_flash', True)

    def test_rc_124_stays_retryable(self):
        import subprocess
        from helper import hil_util
        saved = hil_util.run_cmd
        self.addCleanup(setattr, hil_util, 'run_cmd', saved)
        hil_util.run_cmd = lambda *a, **k: subprocess.CompletedProcess(
            'usbtest', 124, stdout=b'', stderr=b'killed on the outer bound')
        with self.assertRaises(hil_test.TestFail) as cm:
            hil_test.test_device_usbtest({'name': 'b', 'uid': 'UID1',
                                          'flasher': {'name': 'openocd'}})
        self.assertFalse(cm.exception.parsed,
                         'the retry is the last reflash a poisoned DUT gets')

    def test_a_crashed_tool_stays_retryable(self):
        import subprocess
        from helper import hil_util
        saved = hil_util.run_cmd
        self.addCleanup(setattr, hil_util, 'run_cmd', saved)
        hil_util.run_cmd = lambda *a, **k: subprocess.CompletedProcess(
            'usbtest', 1, stdout=b'', stderr=b'ImportError: no module named usbtest')
        with self.assertRaises(hil_test.TestFail) as cm:
            hil_test.test_device_usbtest({'name': 'b', 'uid': 'UID1',
                                          'flasher': {'name': 'openocd'}})
        self.assertFalse(cm.exception.parsed)


class WedgedBoardCosts(unittest.TestCase):
    """Two decisions the board_wedged latch makes, tested as decisions rather than through
    test_board's loop -- the loop-level predecessor of these tests reimplemented that loop
    and asserted on its own copy, which is how both defects survived it."""

    def setUp(self):
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)

    def test_a_board_that_wedged_still_counts_as_an_error(self):
        """It rendered a red cell but returned err_count 0, so main()'s sys.exit(err_count)
        reported success and _write_failed_spec (`if err > 0`) left the board out of the
        re-run entirely: a rig holding a D-state process published as a clean pass."""
        hil_test.board_wedged = 'usbtest HUNG'
        # no real flasher: skip_flash isolates the accounting from hil_flash
        self.addCleanup(setattr, hil_test, 'skip_flash', hil_test.skip_flash)
        hil_test.skip_flash = True
        # a firmware path must resolve or test_example returns 'skip (no binary)' before
        # ever reaching the retry loop this is about
        self.addCleanup(setattr, hil_flash, 'find_firmware', hil_flash.find_firmware)
        hil_flash.find_firmware = lambda *a, **k: Path('fw.elf')

        def boom(*a, **k):
            raise hil_test.TestFail('usbtest did not run')          # unparsed: retryable

        self.addCleanup(setattr, hil_test, 'test_device_usbtest', hil_test.test_device_usbtest)
        hil_test.test_device_usbtest = boom
        board = {'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd'}, 'tests': []}
        err, _status, _metric = hil_test.test_example(board, 'b', 'device/usbtest')
        self.assertEqual(err, 1, 'a wedged board contributed nothing to the exit status')

    def test_the_teardown_park_does_not_flash_a_wedged_board(self):
        """The park is a flash like any other: on a D-state-held node it blocks, survives
        SIGKILL and leaves a stray -- added by the path that just declared the board wedged
        and skipped every test for exactly that reason."""
        board = {'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd'}}
        hil_test.board_wedged = ''
        self.assertTrue(hil_test._should_park(board, False), 'a healthy board must still park')
        hil_test.board_wedged = 'usbtest HUNG'
        self.assertFalse(hil_test._should_park(board, False),
                         'the teardown park would flash through the poisoned node')
        self.assertFalse(hil_test._should_park(board, True), '--skip-flash must still suppress it')


class CleanupPendingAtTheVariantBoundary(unittest.TestCase):
    """A one-test, two-variant board repeats its PID across the boundary, whose park
    _should_park refuses beside a pending openocd_esp cleanup: that is no missing binary."""

    def test_the_next_variant_reports_cleanup_pending_not_a_boundary_failure(self):
        from unittest import mock
        flashed, log = [], []

        def test_example(board, variant, example):
            flashed.append((variant, example))
            hil_test.hil_util.openocd_esp().pending(board['flasher']['uid']).add([{'receipt': '/x/receipt.json'}])
            return 0, 'pass', None

        board = {'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd_esp', 'uid': '30:ED:A0:00:00:01'}, 'tests': [],
                 'variant': [{'name': 'v1'}, {'name': 'v2'}]}
        with mock.patch.object(hil_test, 'skip_flash', False), \
             mock.patch.object(hil_test, 'shuffle_seed', None), \
             TemporaryDirectory() as locks, \
             mock.patch.object(hil_test.hil_lock, 'BOARD_LOCK_DIR', locks), \
             mock.patch.object(hil_flash, 'probe_busy', return_value=[]), \
             mock.patch.object(hil_test.usbtest, 'strays_on', return_value=[]), \
             mock.patch.object(hil_test, '_tests_for', return_value=(['device/cdc_msc'], [])), \
             mock.patch.object(hil_test, 'test_example', test_example), \
             mock.patch.object(hil_test, 'log_line', log.append):
            _name, err, failed, rows, _pci = hil_test.test_board(board)
        self.assertEqual(flashed, [('v1', 'device/cdc_msc')], 'flashed beside the outstanding session')
        cells = {vname: c for vname, c, _ in rows}
        self.assertNotIn(hil_test.hil_report.BOUNDARY_CELL, cells['v2'], log)
        self.assertEqual(cells['v2']['device/cdc_msc'], f'{hil_test.hil_report.REPORT_CELL["skip"]} cleanup pending')
        self.assertIn(hil_test.hil_report.CLEANUP_PENDING_CELL, cells['b'])
        self.assertEqual((err, failed), (1, []), 'the pending cleanup is one incident, charged once')


class WedgeVerdictReachesTheLatch(unittest.TestCase):
    """usbtest computes `unrecovered_hang` but never reported it, so hil_test inferred the
    latch from `not recovery and 'HUNG' in out` and missed two cases: recovery ran and
    FAILED (convoy-safe boards -- max32666fthr HUNG in the 08-14 run), and the `ambiguous`
    abort (which sets the flag but leaves no case at status HUNG)."""

    def setUp(self):
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)
        hil_test.board_wedged = ''
        no_settle(self)

    def _run(self, stdout, rc=0, flasher=None):
        from helper import hil_util, usb_observe
        class R:
            returncode = rc
            stderr = b''
        R.stdout = stdout.encode()
        self.addCleanup(setattr, hil_util, 'run_cmd', hil_util.run_cmd)
        hil_util.run_cmd = lambda *a, **k: R()
        # usbtest_enumerated is nested in test_device_usbtest, so stub what it calls
        usbtest_harness.patch(self, usb_observe, 'usb_scan', lambda **k: [
            {'busport': '1-1', 'dir': '/x', 'vid': '0525', 'pid': 'a4a0', 'serial': 'U'}])
        board = {'name': 'b', 'uid': 'U',
                 'flasher': flasher or {'name': 'openocd', 'vid_pid': '0x1 0x2'}}
        self.raised = None
        try:
            hil_test.test_device_usbtest(board)
        except Exception as e:  # noqa: BLE001 - the verdict raises; tests assert the latch
            self.raised = e
        return hil_test.board_wedged

    def test_a_reported_wedge_latches_even_when_recovery_ran(self):
        """`recovery` True means the flags were PASSED, not that they worked."""
        js = '{"serial":"U","speed":"480","tier":1,"passed":1,"failed":1,"notrun":0,'              '"wedged":true,"cases":[{"num":1,"status":"FAIL"}]}'
        self.assertTrue(self._run(js), 'a reported wedge did not latch')

    def test_no_wedge_reported_does_not_latch(self):
        js = '{"serial":"U","speed":"480","tier":1,"passed":2,"failed":0,"notrun":0,'              '"wedged":false,"cases":[]}'
        self.assertFalse(self._run(js))

    def test_a_late_cleared_timeout_on_a_board_without_recovery_does_not_latch(self):
        """usbtest watches a HUNG node before it says wedged (#3944); the old inference
        `not recovery and 'HUNG' in out` latched a healthy board on a slow case."""
        js = ('{"serial":"U","speed":"480","tier":1,"passed":1,"failed":1,"notrun":0,'
              '"wedged":false,"cases":[{"num":10,"status":"FAIL","detail":"timeout after 60s '
              '(the kill landed 7s late; no holder left on the node); was HUNG"}]}')
        self.assertFalse(self._run(js, flasher={'name': 'jlink', 'uid': 'X'}),
                         'a cleared holder latched the board as wedged')

    def test_an_unparseable_battery_does_not_latch(self):
        """Only the battery's JSON verdict latches: a truncated one may describe a hang the
        recovery already cleared, so text alone never latches."""
        self.assertFalse(self._run('{"cases": [{"num": 10, "status": "HUNG"', rc=124))
        self.assertIsInstance(self.raised, hil_test.TestFail)
        self.assertIn('usbtest did not run', str(self.raised))
        self.assertEqual((self.raised.metric, self.raised.parsed), (hil_test.USBTEST_NOT_RUN, False))

    def test_a_battery_that_ran_counts_its_own_tier(self):
        """The denominator is the battery's own case count: 22 at tier 1, 30 at tier 4."""
        for tier, total in ((1, 22), (4, 30)):
            with self.subTest(tier=tier):
                js = (f'{{"serial":"U","speed":"480","tier":{tier},"passed":{total - 1},"failed":1,"notrun":0,'
                      f'"wedged":false,"cases":[{{"num":5,"status":"FAIL"}}]}}')
                self._run(js)
                self.assertEqual((self.raised.metric, self.raised.parsed), (f'❌ {total - 1}/{total}', True))


class WedgedBoardCannotReportAPass(unittest.TestCase):
    """The latch alone is not enough: it is set BEFORE the pass return, so an all-green
    battery that still wedged returned `PASS 30/30`. That board then contributes 0 to
    err_count, is omitted from the .failed re-run spec (which keys on err > 0), and the job
    exits 0 with a D-state holder on the rig -- the exact silence this branch exists to end.
    usbtest's `ambiguous` abort fires AFTER the last case, so nothing
    back-fills a BUDGET entry to make failed/notrun non-zero."""

    def setUp(self):
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)
        hil_test.board_wedged = ''
        no_settle(self)

    def _cell(self, js):
        """Returns ('pass', cell) or ('fail', message)."""
        from helper import hil_util, usb_observe
        class R:
            returncode = 0
            stderr = b''
        R.stdout = js.encode()
        self.addCleanup(setattr, hil_util, 'run_cmd', hil_util.run_cmd)
        hil_util.run_cmd = lambda *a, **k: R()
        usbtest_harness.patch(self, usb_observe, 'usb_scan', lambda **k: [
            {'busport': '1-1', 'dir': '/x', 'vid': '0525', 'pid': 'a4a0', 'serial': 'U'}])
        board = {'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd', 'vid_pid': '0x1 0x2'}}
        try:
            return ('pass', hil_test.test_device_usbtest(board))
        except hil_test.TestFail as e:
            return ('fail', str(e))

    def test_an_all_pass_battery_that_wedged_is_not_a_pass(self):
        kind, detail = self._cell('{"serial":"U","speed":"480","tier":1,"passed":30,'
                                  '"failed":0,"notrun":0,"wedged":true,"cases":[]}')
        self.assertEqual(kind, 'fail', f'a wedged board reported a green cell: {detail}')
        self.assertIn('wedged', detail)

    def test_an_all_pass_battery_that_did_not_wedge_is_still_a_pass(self):
        """The guard must key on the latch, not merely on having parsed a battery."""
        kind, cell = self._cell('{"serial":"U","speed":"480","tier":1,"passed":30,'
                                '"failed":0,"notrun":0,"wedged":false,"cases":[]}')
        self.assertEqual(kind, 'pass', f'a healthy board was failed: {cell}')
        self.assertIn('30/30', cell)


class UsbtestFailureLine(unittest.TestCase):
    """The failure line lists case numbers per status, so a gated-off NOTRUN (a wrong binding
    profile) reads differently from a FAIL (#4226)."""

    def setUp(self):
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)
        hil_test.board_wedged = ''

    def line(self, statuses):
        bad = sum(st not in ('PASS', 'BUDGET') for st in statuses)
        notrun = statuses.count('BUDGET')
        data = {'passed': len(statuses) - bad - notrun, 'failed': bad, 'notrun': notrun, 'wedged': False,
                'cases': [{'num': n, 'status': st} for n, st in enumerate(statuses)]}
        with self.assertRaises(hil_test.TestFail) as e:
            hil_test._usbtest_verdict({'name': 'b'}, data, '', data['passed'], bad, True, {'name': 'openocd'})
        return str(e.exception)

    def test_each_status_names_its_own_cases(self):
        self.assertIn('(FAIL: [2, 4]; HUNG: [3]; NOTRUN: [1]; BUDGET: [5, 6])',
                      self.line(['PASS', 'NOTRUN', 'FAIL', 'HUNG', 'FAIL', 'BUDGET', 'BUDGET']))

    def test_empty_groups_are_omitted(self):
        self.assertIn(' (NOTRUN: [1, 2])', self.line(['PASS', 'NOTRUN', 'NOTRUN']))

    def test_skips_stay_in_the_denominator_and_out_of_the_groups(self):
        data = {'passed': 1, 'failed': 1, 'notrun': 0, 'skipped': 3, 'wedged': False,
                'cases': [{'num': n, 'status': st} for n, st in enumerate(['PASS', 'SKIP', 'SKIP', 'FAIL', 'SKIP'])]}
        with self.assertRaises(hil_test.TestFail) as e:
            hil_test._usbtest_verdict({'name': 'b'}, data, '', 1, 1, True, {'name': 'openocd'})
        self.assertIn('usbtest 1/5 (FAIL: [3])', str(e.exception))

    def test_a_skipping_pass_names_its_skips(self):
        data = {'passed': 25, 'failed': 0, 'notrun': 0, 'skipped': 5, 'wedged': False, 'cases': []}
        self.assertEqual(f'{hil_test.hil_report.REPORT_CELL["pass"]} 25/30 (5 skipped)',
                         hil_test._usbtest_verdict({'name': 'b'}, data, '', 25, 0, True, {'name': 'openocd'}))


class WedgeMessageNamesTheCause(unittest.TestCase):
    """The latch text sends the operator to a probe or a setting, so it must name what
    happened: the ambiguous and unreadable-serial aborts run no recovery, and --skip-flash
    is not the flasher's fault."""

    def setUp(self):
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)
        self.addCleanup(setattr, hil_test, 'skip_flash', hil_test.skip_flash)
        hil_test.skip_flash = False

    def _latch(self, cases, recovery):
        hil_test.board_wedged = ''
        data = {'passed': 1, 'failed': 1, 'notrun': 0, 'wedged': True, 'cases': cases}
        with self.assertRaises(hil_test.TestFail):
            hil_test._usbtest_verdict({'name': 'b'}, data, '', 1, 1, recovery,
                                      {'name': 'openocd'})
        return hil_test.board_wedged

    def test_a_hang_names_the_recovery_or_what_blocked_it(self):
        hung = [{'num': 10, 'status': 'HUNG'}]
        self.assertIn('after a recovery via openocd', self._latch(hung, True))
        self.assertIn('openocd cannot deliver a recovery', self._latch(hung, False))
        hil_test.skip_flash = True
        msg = self._latch(hung, False)
        self.assertIn('--skip-flash', msg)
        self.assertNotIn('openocd', msg)

    def test_an_abort_without_a_hang_names_no_recovery(self):
        msg = self._latch([{'num': 10, 'status': 'FAIL'}], True)
        self.assertIn('could no longer be identified', msg)
        self.assertNotIn('recovery', msg)


def _gil_stall_available() -> bool:
    """Whether the hid stub can simulate a GIL-HOLDING stall on this host.

    It needs a libc with sleep(3) loaded through ctypes.PyDLL. Everywhere the HIL harness
    actually runs that is present; where it is not, the two tests that depend on it skip
    rather than fail, because their subject is the bound, not ctypes.
    """
    import ctypes
    import ctypes.util
    try:
        ctypes.PyDLL(ctypes.util.find_library('c') or 'libc.so.6')
        return True
    except OSError:
        return False


class HidEchoRunsInAChild(unittest.TestCase):
    """hidapi's blocking calls hold the GIL -- cython-hidapi wraps hid_enumerate in
    `with nogil` but calls hid_open and hid_close bare -- so a daemon thread cannot bound
    them: the waiter parks off-GIL but must reacquire the GIL to return, which the stuck
    thread never yields. Only a child process can be killed regardless, which is what
    run_cmd's killpg does."""

    def _run(self, mode, uid='CAFE01', budget='0', timeout=20, pid=None):
        saved = {k: os.environ.get(k) for k in ('FAKE_HID_MODE', 'FAKE_HID_UID',
                                                'FAKE_HID_PID', 'PYTHONPATH',
                                                'PYTHONSAFEPATH')}

        def restore():
            for k, v in saved.items():
                os.environ.pop(k, None) if v is None else os.environ.__setitem__(k, v)
        self.addCleanup(restore)
        os.environ['FAKE_HID_MODE'] = mode
        os.environ['FAKE_HID_UID'] = uid
        stubs = os.path.join(TEST_DIR, 'stubs')
        pp = saved['PYTHONPATH']
        os.environ['PYTHONPATH'] = stubs if not pp else f'{stubs}:{pp}'
        # `python3 -c` puts the cwd at sys.path[0], AHEAD of PYTHONPATH, so any hid.py
        # reachable from the suite's cwd would displace the stub and every mode-driven
        # test below would pass or fail for the wrong reason. Safe-path mode drops it --
        # the same practice _MtpFakeRig documents.
        os.environ['PYTHONSAFEPATH'] = '1'
        from helper import hil_util
        want = pid or f'{hil_test.HID_INOUT_PID:#06x}'
        return hil_util.run_cmd(
            [sys.executable, '-c', hil_test.HID_ECHO, uid, budget, want],
            timeout=timeout, split_stderr=True, quiet=True)

    def _stderr(self, r):
        from helper import hil_util
        return hil_util.cmd_stdout_text(r.stderr)

    def test_a_healthy_device_passes(self):
        r = self._run('ok')
        self.assertEqual(r.returncode, 0, self._stderr(r))

    def test_the_pid_matches_the_example(self):
        """The walk filters on BOTH ids, and hidapi applies them before the locked
        manufacturer/product reads. Six examples in this tree expose a HID interface under
        VID cafe, so a stale PID here silently widens the walk back to all of them -- and
        nothing else would fail. Pinned against the descriptor rather than restated."""
        import re
        src = (Path(TEST_DIR).parents[2]
               / 'examples/device/hid_generic_inout/src/usb_descriptors.c').read_text()
        m = re.search(r'#define\s+USB_PID\s+(0x[0-9a-fA-F]+)', src)
        self.assertIsNotNone(m, 'hid_generic_inout no longer defines USB_PID')
        self.assertEqual(hil_test.HID_INOUT_PID, int(m.group(1), 16),
                         'HID_INOUT_PID drifted from the example descriptor')

    def test_a_peer_running_another_example_is_filtered_out(self):
        """The point of the PID filter: a wedged sibling on a different example never
        reaches the locked reads at all."""
        r = self._run('ok', pid='0x400f')      # hid_composite, not ours
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('HID device not found', self._stderr(r))

    @unittest.skipUnless(_gil_stall_available(), 'no libc for a GIL-holding stall')
    def test_a_gil_holding_stall_is_still_killed(self):
        """THE case an in-process bound cannot cover. hid_open is not `with nogil`, so a
        thread-based guard is inert there; the child is killed anyway."""
        t0 = time.monotonic()
        r = self._run('wedged_open_gil', timeout=2)
        self.assertEqual(r.returncode, 124,
                         'a GIL-holding hidapi stall must still be killed on the bound')
        self.assertLess(time.monotonic() - t0, 20, 'run_cmd did not bound the child')

    def test_a_wedged_enumerate_is_killed_on_the_bound(self):
        r = self._run('wedged_enumerate', timeout=2)
        self.assertEqual(r.returncode, 124)

    @unittest.skipUnless(_gil_stall_available(), 'no libc for a GIL-holding stall')
    def test_a_wedged_close_is_killed_on_the_bound(self):
        """close() runs in the child's finally on EVERY failure path and is also
        GIL-holding; hidraw_release takes the same rwsem hidraw_open needs."""
        r = self._run('wedged_close', timeout=3)
        self.assertEqual(r.returncode, 124)

    def test_an_absent_device_reports_why(self):
        r = self._run('absent')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('HID device not found', self._stderr(r))

    def test_a_bad_echo_reports_both_payloads(self):
        r = self._run('wrong_data')
        self.assertNotEqual(r.returncode, 0)
        msg = self._stderr(r)
        self.assertIn('wrong data', msg)
        self.assertIn('sent', msg)
        self.assertIn('received', msg)

    def test_a_short_echo_is_not_read_as_a_pass(self):
        r = self._run('short_read')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('short read', self._stderr(r))


class MixedWidthRowsSurviveTheReportWriters(unittest.TestCase):
    """_abort_report hands `[(n, 1, [], None, None) for n in stuck] + [r for r in mret ...]`
    to the re-run spec: synthetic rows (rows=None) mixed with worker rows."""

    def _mixed(self):
        return [('stuck', 1, [], None, None),                    # synthetic
                ('ran', 1, ['device/dfu'],
                 [('ran', {'device/dfu': '❌ boom'}, '8s')], None)]      # worker

    def test_the_rerun_spec_accepts_both_kinds(self):
        with TemporaryDirectory() as td:
            rd = Path(td)
            hil_test._write_failed_spec(rd / 'c.json.failed', rd, self._mixed())
            spec = (rd / 'c.json.failed').read_text()
        self.assertIn('stuck', spec)
        self.assertIn('ran', spec)

    def test_the_cell_names_the_cause_of_the_abort(self):
        """A board the pool guard never reached did not "pool-timeout". Marking it so
        sends whoever reads the table after a guard that never fired."""
        from helper import hil_report
        real = hil_report.accumulate_report

        def render(reason, cell):
            hil_report.accumulate_report = lambda *a, **k: (_ for _ in ()).throw(
                OSError('report dir unwritable'))
            try:
                with TemporaryDirectory() as td:
                    rd = Path(td)
                    hil_report.start_attempt(rd, False, Path(TEST_DIR).parents[0] / 'tinyusb.json', ['boardA'])
                    hil_test._abort_report(reason, [], [{'name': 'boardA'}],
                                           rd / 'c.failed', rd, True, cell=cell)
                    return (rd / hil_report.REPORT_MD).read_text()
            finally:
                hil_report.accumulate_report = real

        guard = render('aborted: worker pool timed out after 3600s',
                       hil_report.POOL_TIMEOUT_CELL)
        self.assertIn(hil_report.POOL_TIMEOUT_CELL, guard)
        raised = render('aborted: a worker raised ValueError: x',
                        hil_report.RUN_ABORTED_CELL)
        self.assertIn(hil_report.RUN_ABORTED_CELL, raised)
        self.assertNotIn(hil_report.POOL_TIMEOUT_CELL, raised,
                         'a run that aborted on a raise is not a pool timeout')
        # and the fallback must still fire on BOTH paths -- that is what it is for
        for md in (guard, raised):
            self.assertIn('boardA', md)

    def test_the_report_records_how_the_run_ended(self):
        """`_hil.termination`: timeout for the pool guard, aborted for a worker's raise, the
        fallback writer included."""
        from helper import hil_report
        real = hil_report.accumulate_report
        for cell, termination in ((hil_report.POOL_TIMEOUT_CELL, 'timeout'), (hil_report.RUN_ABORTED_CELL, 'aborted')):
            for fallback in (False, True):
                with self.subTest(termination=termination, fallback=fallback), TemporaryDirectory() as td:
                    rd = Path(td)
                    hil_report.start_attempt(rd, False, Path(TEST_DIR).parents[0] / 'tinyusb.json', ['b'])
                    if fallback:
                        hil_report.accumulate_report = lambda *a, **k: (_ for _ in ()).throw(OSError('x'))
                    try:
                        with redirect_stdout(io.StringIO()):
                            hil_test._abort_report('aborted: x', [], [{'name': 'b'}], rd / 'c.failed', rd, True, cell=cell)
                    finally:
                        hil_report.accumulate_report = real
                    meta = json.loads((rd / hil_report.REPORT_JSON).read_text())['_hil']
                    self.assertEqual(meta['termination'], termination)

    def test_only_the_rerun_spec_sees_the_synthetic_rows(self):
        """accumulate_report gets `mret` alone -- worker rows, always 4th field a real
        list. Widening _abort_report to hand it the synthetic list too would crash the
        abort path: those rows carry rows=None and render_matrix iterates it."""
        import ast
        src = (Path(TEST_DIR).parents[0] / 'hil_test.py').read_text()
        fn = next(n for n in ast.walk(ast.parse(src))
                  if isinstance(n, ast.FunctionDef) and n.name == '_abort_report')
        calls = {ast.unparse(n.func): ast.unparse(n)
                 for n in ast.walk(fn) if isinstance(n, ast.Call)
                 and ast.unparse(n.func).endswith(('_write_failed_spec',
                                                   'accumulate_report'))}
        self.assertEqual(
            ast.unparse(ast.parse(calls['hil_report.accumulate_report']).body[0]
                        ).split('(', 1)[1].split(',')[0], 'mret',
            'accumulate_report must receive worker rows only -- the synthetic rows carry '
            'rows=None and render_matrix iterates that field')
        self.assertIn('stuck', calls['_write_failed_spec'],
                      'the re-run spec must still name the boards that never reported')


class UsbtestLearnsTopology(unittest.TestCase):
    """The battery's enumeration wait is where the DUT is known enumerated, so its match
    gives the board's controller for the dispatch cache; that lookup never stands between
    the board and its battery."""

    PASS = ('{"serial":"U","speed":"480","tier":1,"passed":30,"failed":0,"notrun":0,'
            '"wedged":false,"cases":[]}')

    def setUp(self):
        from helper import hil_util, usb_observe
        for name in ('board_wedged', 'board_pci', 'controller_of'):
            usbtest_harness.patch(self, hil_test, name, getattr(hil_test, name))
        hil_test.board_wedged = ''
        hil_test.board_pci = None
        no_settle(self)
        self.order = []

        class R:
            returncode = 0
            stderr = b''
            stdout = self.PASS.encode()
        usbtest_harness.patch(self, hil_util, 'run_cmd',
                              lambda *a, **k: self.order.append('battery') or R())
        usbtest_harness.patch(self, usb_observe, 'usb_scan', lambda **k: [
            {'busport': '3-1', 'dir': '/sys/bus/usb/devices/3-1', 'vid': '0525', 'pid': 'a4a0',
             'serial': 'U'}])
        self.board = {'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd', 'vid_pid': '0x1 0x2'}}

    def test_the_controller_is_learned_before_the_battery(self):
        hil_test.controller_of = lambda d: self.order.append(('learn', d)) or 'P'
        hil_test.test_device_usbtest(self.board)
        self.assertEqual(self.order, [('learn', '/sys/bus/usb/devices/3-1'), 'battery'])
        self.assertEqual(hil_test.board_pci, 'P')

    def test_the_first_port_seen_is_kept_across_variants(self):
        hil_test.board_pci = 'FIRST'
        hil_test.controller_of = lambda d: self.order.append(('learn', d)) or 'SECOND'
        hil_test.test_device_usbtest(self.board)
        self.assertEqual(self.order, ['battery'])
        self.assertEqual(hil_test.board_pci, 'FIRST')

    def test_the_resolver_takes_the_controller_above_the_device(self):
        from unittest import mock
        real = os.path.realpath

        def realpath(p, *a, **k):
            if p == '/sys/bus/usb/devices/3-1':
                return '/sys/devices/pci0000:00/0000:00:1c.0/0000:02:00.0/usb3/3-1'
            return real(p, *a, **k)
        with mock.patch.object(hil_test.os.path, 'realpath', realpath):
            hil_test.test_device_usbtest(self.board)
        self.assertEqual(hil_test.board_pci, '0000:02:00.0')
        self.assertEqual(self.order, ['battery'])

    def test_an_unresolvable_device_still_runs_the_battery(self):
        from unittest import mock
        with mock.patch.object(hil_test.os.path, 'realpath', lambda p, *a, **k: '/gone/3-1'):
            hil_test.test_device_usbtest(self.board)
        self.assertEqual(self.order, ['battery'])
        self.assertIsNone(hil_test.board_pci)


class ControllerCacheMerge(unittest.TestCase):
    """The cache is re-read at save time so a concurrent HIL job's entries survive, and a
    board whose controller was not learned this run keeps its cached one."""

    def setUp(self):
        td = TemporaryDirectory()
        self.addCleanup(td.cleanup)
        usbtest_harness.patch(self, hil_test, 'CONTROLLER_CACHE',
                              Path(td.name) / 'controller_cache.json')

    def test_merge_keeps_other_boards_and_the_cached_pci_when_unlearned(self):
        hil_test.CONTROLLER_CACHE.write_text(json.dumps({
            'U1': {'name': 'a', 'pci': 'old1', 'duration': 9.0},
            'U2': {'name': 'b', 'pci': 'old2'},
            'U3': {'name': 'esp', 'pci': 'other-job'}}))
        hil_test._save_controller_hints(
            [('a', 0, [], [], 'new1'), ('b', 0, [], [], None)], {'a': 'U1', 'b': 'U2'})
        self.assertEqual(json.loads(hil_test.CONTROLLER_CACHE.read_text()), {
            'U1': {'name': 'a', 'pci': 'new1'},
            'U2': {'name': 'b', 'pci': 'old2'},
            'U3': {'name': 'esp', 'pci': 'other-job'}})
        self.assertEqual(hil_test._load_controller_hints(),
                         {'U1': 'new1', 'U2': 'old2', 'U3': 'other-job'})

    def test_a_torn_cache_costs_only_the_order(self):
        hil_test.CONTROLLER_CACHE.write_text('{"U1": ')
        self.assertEqual(hil_test._load_controller_hints(), {})
        hil_test._save_controller_hints([('a', 0, [], [], 'p')], {'a': 'U1'})
        self.assertEqual(hil_test._load_controller_hints(), {'U1': 'p'})


class UsbtestAbsentDeviceVerdict(unittest.TestCase):
    """An absent device fails before the battery is launched: the cell says the battery did not run, with no
    count, since the device's tier sizes the battery (22 cases at tier 1, 30 at tier 4) and is never learned."""

    def setUp(self):
        self.addCleanup(setattr, hil_test, 'board_wedged', hil_test.board_wedged)
        hil_test.board_wedged = ''
        no_settle(self)
        from helper import hil_util, usb_observe
        usbtest_harness.patch(self, usb_observe, 'usb_scan', lambda **k: [])   # a readable bus, no such device
        self.addCleanup(setattr, hil_test, '_enum_timeout', hil_test._enum_timeout)
        hil_test._enum_timeout = 0
        self.addCleanup(setattr, hil_util, 'run_cmd', hil_util.run_cmd)

        def boom(*a, **k):
            raise AssertionError('launched a battery for an absent device')
        hil_util.run_cmd = boom

    def test_a_readable_bus_without_the_device_says_absent_without_a_count(self):
        with self.assertRaises(hil_test.TestFail) as cm:
            hil_test.test_device_usbtest({'name': 'b', 'uid': 'NOPE',
                                          'flasher': {'name': 'stlink', 'uid': 'X'}})
        self.assertIn('no 0525:a4a0 device', str(cm.exception))
        self.assertEqual(cm.exception.metric, hil_test.USBTEST_NOT_RUN)
        self.assertNotRegex(cm.exception.metric, r'\d')
        self.assertFalse(cm.exception.parsed)   # retryable, and never the report's final-fail

class UsbtestNeverCleansUp(unittest.TestCase):
    """main's finally writes nothing: a driver-wide unbind cut peer batteries and has wedged a
    host xHCI through the uninterruptible device_lock. The bindings stay for every run."""

    def test_the_finally_block_writes_nothing(self):
        import ast
        import usbtest
        tree = ast.parse(Path(usbtest.__file__).read_text())
        main = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == 'main')
        fins = [n for n in ast.walk(main) if isinstance(n, ast.Try) and n.finalbody]
        self.assertTrue(fins, 'main lost its finally; retarget this test')
        for fin in fins:
            body = ast.unparse(ast.Module(body=fin.finalbody, type_ignores=[]))
            # every sysfs write goes through sysfs_write
            self.assertNotIn('sysfs_write', body, "main's finally writes to sysfs")


if __name__ == '__main__':
    unittest.main()
