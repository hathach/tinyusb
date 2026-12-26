#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# hil_test.run_boards, the dispatch main() runs: one process per board, the pool guard keeping what
# finished, and a signalled or killed run never leaving a board flashing and testing under its
# lock -- the run's SIGTERM, a terminal's group SIGINT and the run's SIGKILL each end the board
# through its interrupt path, once. test_board is stood in for (fork carries the patch into each
# board process); the signal cases run in a run of their own session.
# Run directly:
#   python3 test/hil/test/test_hil_pool_signal.py
import io
import json
import os
import signal
import subprocess
import sys
import time
import unittest
from contextlib import contextmanager
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import mock

TEST_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(TEST_DIR))

if sys.platform == 'win32':
    raise unittest.SkipTest("hil_test forks each board process and imports agentrc's fcntl board lock: POSIX only")

from usbtest_harness import patch, wait_for   # noqa: E402 - stubs pyserial before hil_test imports it
import hil_test  # noqa: E402
from helper import hil_report  # noqa: E402

RUN = r'''
import fcntl, os, signal, sys, time
sys.path[:0] = [sys.argv[2], os.path.dirname(sys.argv[2])]
import usbtest_harness  # noqa: F401
import hil_test
out, sigint, window = sys.argv[1], sys.argv[3], sys.argv[4]
cleanup = float(sys.argv[5])
hil_test.STOP_GRACE_S = float(sys.argv[6])

def mark(name, text=''):
    with open(os.path.join(out, name), 'a') as f:
        f.write(text)

def read(name):
    path = os.path.join(out, name)
    return open(path).read() if os.path.exists(path) else ''

def task(board):
    lock = open(os.path.join(out, 'board.lock'), 'w')
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        mark('worker', str(os.getpid()))
        time.sleep(30)
    finally:
        time.sleep(cleanup)   # the run's SIGTERM lands here; raised, it would lose the lines below
        mark('cleaned', 'x')
        lock.close()

def held_until_sigterm_pending():
    # the window closes once the SIGTERM it is for is pending here, blocked; one never sent is a loud failure
    mark('forked', '1')
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if signal.SIGTERM in signal.sigpending():
            return
        time.sleep(0.01)
    mark('missed', 'no SIGTERM pending in 15 s')

if window == 'child':     # the board process held between its fork and its handlers' unblock
    hil_test._die_with_parent = held_until_sigterm_pending
if window == 'parent':    # the run held between a board's fork and its enrolment in `live`
    start = hil_test._BoardProcess.__init__
    def enrolling(self, *args):
        start(self, *args)
        held_until_sigterm_pending()
    hil_test._BoardProcess.__init__ = enrolling

# a terminal run's SIGINT handler, or a background run's inherited SIG_IGN
signal.signal(signal.SIGINT, signal.SIG_IGN if sigint == 'ignore' else signal.default_int_handler)
hil_test.test_board = task
rows = []
with hil_test._interrupts_deferred() as interrupts:
    try:
        hil_test.run_boards([{'name': 'b'}], time.monotonic() + 60, rows, 'seed', interrupts)
    except KeyboardInterrupt as e:   # main's partial report, after the stop
        code = 128 + getattr(e, 'signum', signal.SIGINT)
        mark('reported', repr(rows) + ' ' + read('cleaned'))
        hil_test._exit_past_left_boards(code)
        sys.exit(code)
'''

# main() itself over two fake boards, run at once: 'done' finishes while 'cut' is mid-battery, and cut's
# cleanup outlasts the stop grace. The run's SIGTERM lands as done's row is taken ('taken'), or the test
# sends it while done's process is stopped after writing only its result's header ('partial'). 'again' is
# 'taken' with a SIGINT on each side of the report: before it and before the bounded exit. In 'spec'
# and 'report' both boards finish, cut failed, and the SIGTERM lands as that file is written.
MAIN = r'''
import json, os, signal, struct, sys, time
from pathlib import Path
sys.path[:0] = [sys.argv[2], os.path.dirname(sys.argv[2])]
import usbtest_harness  # noqa: F401
import hil_test
from helper import hil_lock
out, mode = Path(sys.argv[1]), sys.argv[3]
hil_lock.BOARD_LOCK_DIR = out / 'locks'
hil_test.STOP_GRACE_S = 0.3
hil_test.hil_flash.probe_busy = lambda board: []
hil_test._load_controller_hints = lambda: {}
hil_test._save_controller_hints = lambda *a: None
signal.signal(signal.SIGINT, signal.default_int_handler)

def battery(board, parked):
    publishing = mode in ('spec', 'report')
    if board['name'] == 'cut':
        (out / 'ready').touch()
        if not publishing:
            time.sleep(30)
    while not (out / 'ready').exists():
        time.sleep(0.01)
    parked.append(board['name'])
    if mode == 'partial':
        write = os.write
        def header_then_stop(fd, data):
            if bytes(data[:8]) == struct.pack('!Q', len(data) - 8):   # the result frame
                os.write = write
                n = write(fd, data[:8])
                (out / 'paused').write_text(str(os.getpid()))
                os.kill(os.getpid(), signal.SIGSTOP)
                return n
            return write(fd, data)
        os.write = header_then_stop
    if publishing and board['name'] == 'cut':
        return 1, ['device/cdc_msc'], False, [('cut', {'device/cdc_msc': 'fail'}, '1s')], ''
    return 0, [], False, [(board['name'], {'device/cdc_msc': 'pass', 'log': 'x' * 200000}, '1s')], ''
hil_test._board_battery = battery
verdict = hil_test._give_verdict
def slow_verdict(task, board, *args):
    if board['name'] == 'cut':
        time.sleep(2)
    verdict(task, board, *args)
    if board['name'] == 'cut':
        (out / 'cleaned').touch()
hil_test._give_verdict = slow_verdict

def sigterm_as_the_row_is_taken(frame, event, arg):
    taking = frame.f_code is hil_test._BoardProcess.ended.__code__ and frame.f_locals['self']
    # the row read and its pipe closed: the step an interrupt must not tear
    if event == 'line' and taking and taking.result is not None:
        sys.settrace(None)
        (out / 'signalled').write_text(str(time.monotonic()))
        os.kill(os.getpid(), signal.SIGTERM)
    return sigterm_as_the_row_is_taken
if mode in ('taken', 'again'):
    sys.settrace(sigterm_as_the_row_is_taken)

def sigint_first(call):
    def signalled(*args, **kw):
        os.kill(os.getpid(), signal.SIGINT)
        return call(*args, **kw)
    return signalled
if mode == 'again':
    hil_test._abort_report = sigint_first(hil_test._abort_report)
    hil_test._exit_past_left_boards = sigint_first(hil_test._exit_past_left_boards)

def sigterm_first(write):
    def signalled(*args, **kw):
        (out / 'signalled').write_text(str(time.monotonic()))
        os.kill(os.getpid(), signal.SIGTERM)
        return write(*args, **kw)
    return signalled
if mode == 'spec':
    hil_test._write_failed_spec = sigterm_first(hil_test._write_failed_spec)
if mode == 'report':
    hil_test.hil_report.accumulate_report = sigterm_first(hil_test.hil_report.accumulate_report)

cfg = {'boards': [{'name': n, 'uid': f'U{i}', 'flasher': {'name': 'jlink', 'uid': 'fake-' + n}}
                  for i, n in enumerate(('done', 'cut'))]}
(out / 'rig.json').write_text(json.dumps(cfg))
os.environ['HIL_REPORT_DIR'] = str(out)
sys.argv = ['hil_test.py', str(out / 'rig.json')]
os.cpu_count = lambda: 2     # 'done' waits for 'cut' to start
hil_test.main()
'''


def alive(pid: int) -> bool:
    try:
        return Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[0] != 'Z'
    except (FileNotFoundError, ProcessLookupError):
        return False


def group_left(pgid: int) -> list:
    """The live processes of process group `pgid`."""
    left = []
    for stat in Path('/proc').glob('[0-9]*/stat'):
        try:
            fields = stat.read_text().rsplit(')', 1)[1].split()
        except (FileNotFoundError, ProcessLookupError):
            continue
        if fields[0] != 'Z' and int(fields[2]) == pgid:
            left.append(int(stat.parent.name))
    return left


def lock_free(path: Path) -> bool:
    import fcntl
    with open(path, 'w') as f:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return False
    return True


class FakeBoards(unittest.TestCase):
    """run_boards over `task` standing in for test_board, `width` boards at once."""

    def run_boards(self, boards, deadline, task, width=4):
        patch(self, hil_test, 'test_board', task)
        patch(self, hil_test, 'log_line', lambda msg: None)
        patch(self, os, 'cpu_count', lambda: width)
        self.rows = []
        with hil_test._interrupts_deferred() as interrupts:
            hil_test.run_boards(boards, deadline, self.rows, 'seed', interrupts)
        return self.rows


class PoolGuardKeepsWhatFinished(FakeBoards):
    """The guard's 30-minute predecessor fired on 5 of the last 8 HIL jobs, so this is the
    common failure, not an edge case: map_async discarded every board that had finished and
    left the re-run spec unwritten, so CI re-tested all ~26 to find the one that wedged."""

    def setUp(self):
        td = TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.started = Path(td.name)

    def task(self, board):
        (self.started / board['name']).touch()
        if board['name'] == 'wedged':
            time.sleep(60)
        if board['name'] == 'raises':
            raise ValueError('no per-test handler took this')
        return (board['name'], 0, [], [], None)

    def boards(self, *names):
        return [{'name': n} for n in names]

    def started_boards(self) -> list:
        return sorted(f.name for f in self.started.iterdir())

    def test_finished_rows_survive_a_guard_expiry(self):
        with self.assertRaises(hil_test.PoolGuardExpired):
            self.run_boards(self.boards('fast1', 'fast2', 'wedged'), time.monotonic() + 1, self.task)
        self.assertEqual(sorted(r[0] for r in self.rows), ['fast1', 'fast2'])

    def test_an_expired_deadline_starts_nothing(self):
        with self.assertRaises(hil_test.PoolGuardExpired):
            self.run_boards(self.boards('a', 'b'), time.monotonic() - 1, self.task)     # already past
        self.assertEqual((self.rows, self.started_boards()), ([], []))

    def test_a_board_that_raises_aborts_the_run_with_the_finished_rows_kept(self):
        with self.assertRaisesRegex(ValueError, 'no per-test handler'):
            self.run_boards(self.boards('a', 'raises', 'wedged'), time.monotonic() + 30, self.task, width=1)
        self.assertEqual([r[0] for r in self.rows], ['a'])
        self.assertEqual(self.started_boards(), ['a', 'raises'], 'boards start in config order, one at a time')

    def test_every_board_finishing_returns_them_all_in_order(self):
        rows = self.run_boards(self.boards('a', 'b', 'c'), time.monotonic() + 30, self.task, width=1)
        self.assertEqual([r[0] for r in rows], ['a', 'b', 'c'])


class ABoardResult(FakeBoards):
    def test_larger_than_the_pipe_buffer_arrives_whole(self):
        row = ('big', 0, [], [('big', {'log': 'x' * 300000}, None)], None)
        self.assertEqual(self.run_boards([{'name': 'big'}], time.monotonic() + 30, lambda board: row), [row])


class NeedsTwoArguments(Exception):
    """Pickles, but its one stored argument does not rebuild it."""
    def __init__(self, board, why):
        super().__init__(f'{board}: {why}')


class ABoardProcessThatDies(FakeBoards):
    def test_is_a_failed_row_at_once_and_the_run_goes_on(self):
        def task(board):
            if board['name'] == 'dies':
                os.kill(os.getpid(), signal.SIGKILL)
            return (board['name'], 0, [], [], None)
        board = {'name': 'dies', 'variant': [{'name': 'dies-a'}, {'name': 'dies-b'}]}
        started = time.monotonic()
        rows = self.run_boards([board, {'name': 'next'}], time.monotonic() + 60, task)
        self.assertLess(time.monotonic() - started, 10, 'waited for a row that never comes')
        died = {r[0]: r for r in rows}['dies']
        self.assertEqual(died[1], 1)
        cell = f'{hil_report.REPORT_CELL["fail"]} board process died (killed by SIGKILL)'
        self.assertEqual(died[3], [('dies-a', {hil_report.RUN_ABORTED_CELL: cell}, None),
                                   ('dies-b', {hil_report.RUN_ABORTED_CELL: cell}, None)])
        self.assertEqual(sorted(r[0] for r in rows), ['dies', 'next'])

    @unittest.skipUnless(hasattr(signal, 'SIGRTMIN'), 'requires real-time signals')
    def test_by_a_signal_without_a_name_is_a_failed_row_too(self):
        def task(board):
            if board['name'] == 'dies':
                os.kill(os.getpid(), signal.SIGRTMIN + 1)
            return (board['name'], 0, [], [], None)
        rows = self.run_boards([{'name': 'dies'}, {'name': 'next'}], time.monotonic() + 60, task, width=1)
        self.assertEqual([(r[0], r[1]) for r in rows], [('dies', 1), ('next', 0)])
        self.assertIn(f'killed by signal {signal.SIGRTMIN + 1}', rows[0][3][0][1][hil_report.RUN_ABORTED_CELL])

    def test_an_exception_that_cannot_be_rebuilt_is_named(self):
        def task(board):
            raise NeedsTwoArguments(board['name'], 'no answer')
        with self.assertRaisesRegex(RuntimeError, 'NeedsTwoArguments: b: no answer'):
            self.run_boards([{'name': 'b'}], time.monotonic() + 60, task)

    def test_killed_holding_the_print_lock_never_stalls_the_other_boards_logging(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        held = Path(tmp.name) / 'held'
        log_line = hil_test.log_line
        patch(self, sys, '__stdout__', io.StringIO())
        patch(self, hil_test, 'PRINT_LOCK_WAIT_S', 0.5)

        def task(board):
            if board['name'] == 'dies':
                hil_test.print_lock.acquire()
                held.touch()
                os.kill(os.getpid(), signal.SIGKILL)
            assert wait_for(held.exists), 'the dying board never took the lock'
            log_line('one')
            log_line('two')     # the lock already given up: no second wait
            return (board['name'], 0, [], [], None)
        started = time.monotonic()
        rows = self.run_boards([{'name': 'dies'}, {'name': 'next'}], time.monotonic() + 20, task, width=2)
        self.assertLess(time.monotonic() - started, 10, 'logging waited on the dead board')
        self.assertEqual(sorted((r[0], r[1]) for r in rows), [('dies', 1), ('next', 0)])


@unittest.skipUnless(sys.platform.startswith('linux'), 'Linux PR_SET_PDEATHSIG and /proc')
class BoardProcessSignals(unittest.TestCase):
    def start(self, sigint='default', window='', cleanup=0.15, grace=60, marker='worker'):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = Path(tmp.name)
        script = self.out / 'run.py'
        script.write_text(RUN)
        run = subprocess.Popen([sys.executable, str(script), str(self.out), TEST_DIR, sigint, window,
                                str(cleanup), str(grace)],
                               start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(self._kill_group, run)
        self.assertTrue(wait_for(lambda: self.read(marker)), f'no {marker} marker')
        return run

    @staticmethod
    def _kill_group(run):
        try:
            os.killpg(run.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        run.wait()

    def read(self, name) -> str:
        path = self.out / name
        return path.read_text() if path.exists() else ''

    def assert_ended_once(self, run, rc=None, reported='[] x'):
        self.assertTrue(wait_for(lambda: run.poll() is not None), 'the run hung')
        if rc is not None:
            self.assertEqual(run.returncode, rc)
        self.assertTrue(wait_for(lambda: not group_left(run.pid)), f'processes outlived the run: {group_left(run.pid)}')
        self.assertEqual(self.read('cleaned'), 'x' if self.read('worker') else '')
        self.assertEqual(self.read('reported'), reported, 'reported before its board stopped')
        self.assertTrue(lock_free(self.out / 'board.lock'))

    def test_the_runs_sigterm_runs_the_boards_interrupt_path(self):
        run = self.start()
        os.kill(run.pid, signal.SIGTERM)
        self.assert_ended_once(run, rc=143)

    def test_a_terminals_group_sigint_runs_the_boards_cleanup_once(self):
        run = self.start()
        os.killpg(run.pid, signal.SIGINT)
        self.assert_ended_once(run, rc=130)

    def test_a_sigkilled_runs_board_process_exits_through_its_interrupt_path(self):
        run = self.start()
        os.kill(run.pid, signal.SIGKILL)
        self.assert_ended_once(run, rc=-signal.SIGKILL, reported='')

    def test_a_run_started_with_sigint_ignored_keeps_its_board_ignoring_it(self):
        run = self.start(sigint='ignore')
        os.killpg(run.pid, signal.SIGINT)
        time.sleep(0.3)
        self.assertEqual((run.poll(), self.read('cleaned')), (None, ''))
        os.kill(run.pid, signal.SIGTERM)
        self.assert_ended_once(run, rc=143)

    def test_a_sigterm_as_a_board_is_enrolled_still_stops_it_once_before_the_report(self):
        run = self.start(window='parent', marker='forked')
        self.assertTrue(wait_for(lambda: self.read('worker')), 'the board never started')
        os.kill(run.pid, signal.SIGTERM)     # the run still blocks it: the board is not in `live` yet
        self.assert_ended_once(run, rc=143)
        self.assertEqual(self.read('missed'), '')

    def test_a_sigterm_before_a_board_process_unblocks_ends_it_before_its_board(self):
        run = self.start(window='child', marker='forked')
        os.kill(run.pid, signal.SIGTERM)     # the run's stop SIGTERMs the board process, which still blocks it
        self.assert_ended_once(run, rc=143, reported='[] ')
        self.assertEqual(self.read('missed'), '')
        self.assertEqual(self.read('worker'), '', 'the board started after its stop')

    def test_a_board_past_its_stop_grace_never_holds_up_the_runs_exit(self):
        run = self.start(cleanup=3, grace=0.5)
        os.kill(run.pid, signal.SIGTERM)
        signalled = time.monotonic()
        self.assertTrue(wait_for(lambda: run.poll() is not None, 2.5), 'the run waited on its board')
        self.assertLess(time.monotonic() - signalled, 2.5)
        self.assertEqual((run.returncode, self.read('reported'), self.read('cleaned')), (143, '[] ', ''))
        self.assertFalse(lock_free(self.out / 'board.lock'), 'the board was killed in its cleanup')
        self.assertTrue(wait_for(lambda: self.read('cleaned') == 'x', 5), 'the board never finished its cleanup')
        self.assertTrue(wait_for(lambda: lock_free(self.out / 'board.lock'), 5))
        self.assertTrue(wait_for(lambda: not group_left(run.pid)), f'processes outlived the board: {group_left(run.pid)}')


@unittest.skipUnless(sys.platform.startswith('linux'), 'Linux /proc')
class AnInterruptedMain(unittest.TestCase):
    def main(self, mode):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = out = Path(tmp.name)
        script = out / 'main.py'
        script.write_text(MAIN)
        run = subprocess.Popen([sys.executable, str(script), str(out), TEST_DIR, mode],
                               start_new_session=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(BoardProcessSignals._kill_group, run)
        return run

    def assert_reported(self, run, rows, rerun):
        out = self.out
        self.assertTrue(wait_for(lambda: run.poll() is not None), 'the run hung')
        exited = time.monotonic()
        self.assertEqual(run.returncode, 143)
        self.assertLess(exited - float((out / 'signalled').read_text()), 1.5, 'the run waited on a board')
        doc = json.loads((out / hil_report.REPORT_JSON).read_text())
        self.assertEqual([r['board'] for r in doc['rows']], rows)
        self.assertIn('interrupted by SIGTERM', doc['caveat'])
        self.assertEqual((out / 'rig.json.failed').read_text(), rerun)
        self.assertFalse((out / 'cleaned').exists())

    def assert_boards_end_on_their_own(self, run):
        self.assertTrue(wait_for(lambda: (self.out / 'cleaned').exists(), 5), 'the board never finished its cleanup')
        self.assertTrue(wait_for(lambda: not group_left(run.pid)), f'processes outlived the run: {group_left(run.pid)}')

    def test_a_sigterm_as_a_row_is_taken_keeps_it_and_exits_past_the_cleaning_board(self):
        for mode in ('taken', 'again'):
            with self.subTest(mode):
                run = self.main(mode)
                self.assert_reported(run, ['done'], '--accumulate -b cut')
                self.assert_boards_end_on_their_own(run)

    def test_a_board_stopped_mid_result_never_holds_up_the_runs_report(self):
        run = self.main('partial')
        self.assertTrue(wait_for(lambda: (self.out / 'paused').exists()), 'the board never wrote its header')
        (self.out / 'signalled').write_text(str(time.monotonic()))
        os.kill(run.pid, signal.SIGTERM)
        self.assert_reported(run, [], '--accumulate -b done -b cut')
        os.kill(int((self.out / 'paused').read_text()), signal.SIGCONT)
        self.assert_boards_end_on_their_own(run)

    def test_a_sigterm_as_the_run_publishes_ends_it_once_the_spec_and_report_are_written(self):
        # a fresh run unlinked the previous pair: the signal waits for their replacements, then ends the run
        for mode in ('spec', 'report'):
            with self.subTest(mode=mode):
                run = self.main(mode)
                self.assertTrue(wait_for(lambda: run.poll() is not None), 'the run hung')
                self.assertTrue((self.out / 'signalled').exists(), 'never signalled')
                self.assertEqual(run.returncode, -signal.SIGTERM)
                doc = json.loads((self.out / hil_report.REPORT_JSON).read_text())
                self.assertEqual(sorted(r['board'] for r in doc['rows']), ['cut', 'done'])
                self.assertEqual((self.out / 'rig.json.failed').read_text(), '--accumulate -b cut -bt cut:device/cdc_msc')


class AnInterruptInTheParentsCleanup(FakeBoards):
    """run_boards stopping its boards: a signal at any point of it lets the stop finish, then ends the run."""

    def setUp(self):
        tmp = TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = Path(tmp.name)
        self.survives = False
        patch(self, hil_test, '_left_running', [])
        # a suite started in the background inherits it ignored
        self.addCleanup(signal.signal, signal.SIGINT, signal.signal(signal.SIGINT, signal.default_int_handler))

    def task(self, board):
        if board['name'] == 'raises':
            assert wait_for((self.out / 'started').exists), 'the other board never started'
            raise ValueError('ends the run')
        try:
            (self.out / 'started').touch()
            time.sleep(30)
        finally:
            if self.point == 'during':
                os.kill(os.getppid(), signal.SIGTERM)
                time.sleep(0.2)
            if self.survives:
                wait_for((self.out / 'release').exists)
            (self.out / 'cleaned').touch()

    @contextmanager
    def surviving_board(self):
        """The stopped board stays in its cleanup until the block ends, however late the run gets to it."""
        self.survives = True
        try:
            yield
        finally:
            (self.out / 'release').touch()
            for left in hil_test._left_running:
                left.proc.join(10)

    def stop_with_a_signal(self, point, grace=60, left=60):
        """The RunInterrupted of run_boards, its SIGTERM delivered at `point` of the stop that a board's exception
        began, or the pool guard with no time `left`."""
        self.point = point
        stop = hil_test._stop_boards

        def signalled(live, out):
            if point == 'before':
                signal.raise_signal(signal.SIGTERM)
            stop(live, out)
            if point == 'after':
                signal.raise_signal(signal.SIGTERM)
        with mock.patch.object(hil_test, '_stop_boards', signalled), \
             mock.patch.object(hil_test, 'STOP_GRACE_S', grace), \
             self.assertRaises(hil_test.RunInterrupted) as cm:
            self.run_boards([{'name': 'raises'}, {'name': 'slow'}], time.monotonic() + left, self.task)
        self.assertEqual(cm.exception.signum, signal.SIGTERM)
        return cm.exception

    def test_the_boards_are_stopped_and_the_signal_ends_the_run(self):
        for point in ('before', 'during', 'after'):
            with self.subTest(point):
                self.stop_with_a_signal(point)
                self.assertTrue((self.out / 'cleaned').exists(), 'the board outlived the run')
                self.assertEqual(hil_test._left_running, [])
                for mark in ('started', 'cleaned'):
                    (self.out / mark).unlink()

    def test_the_interrupt_keeps_the_failure_that_began_the_stop(self):
        for point in ('before', 'after'):
            for left, failure in ((60, ValueError), (-1, hil_test.PoolGuardExpired)):
                with self.subTest(point=point, failure=failure.__name__):
                    self.assertIs(type(self.stop_with_a_signal(point, left=left).__cause__), failure)

    def test_a_survivor_is_accounted_for(self):
        with self.surviving_board():
            self.stop_with_a_signal('before', grace=0.1)
            (left,) = hil_test._left_running
            self.assertEqual(left.board['name'], 'slow')

    def test_a_survivor_is_accounted_for_without_its_warning(self):
        self.point = ''
        with self.surviving_board():
            with mock.patch.object(hil_test, 'STOP_GRACE_S', 0.1), \
                 mock.patch.object(hil_test, 'print', side_effect=BrokenPipeError, create=True), \
                 self.assertRaises(BrokenPipeError):
                self.run_boards([{'name': 'raises'}, {'name': 'slow'}], time.monotonic() + 60, self.task)
            (left,) = hil_test._left_running
            self.assertEqual(left.board['name'], 'slow')

    def test_a_second_interrupt_as_the_boards_are_stopped_cuts_nothing_short(self):
        def interrupts(board):
            try:
                os.kill(os.getppid(), signal.SIGINT)
                time.sleep(30)
            finally:
                (self.out / 'cleaned').touch()
        stop = hil_test._stop_boards

        def interrupted(live, out):
            signal.raise_signal(signal.SIGINT)
            stop(live, out)
        with mock.patch.object(hil_test, '_stop_boards', interrupted), \
             self.assertRaises(hil_test.RunInterrupted) as cm:
            self.run_boards([{'name': 'b'}, {'name': 'never'}], time.monotonic() + 60, interrupts, width=1)
        self.assertEqual(cm.exception.signum, signal.SIGINT)
        self.assertEqual(self.rows, [])
        self.assertTrue((self.out / 'cleaned').exists(), 'the board outlived the run')

    def test_an_interrupt_as_boards_are_enrolled_starts_no_other(self):
        started, enroll, blocked = [], hil_test._BoardProcess.__init__, hil_test._interrupts_blocked

        def enrolled(process, board, *args):
            started.append(board['name'])
            enroll(process, board, *args)
            if point == 'during':
                signal.raise_signal(signal.SIGINT)

        def blocking():
            if point == 'between' and started:
                signal.raise_signal(signal.SIGINT)
            return blocked()
        for point in ('during', 'between'):
            started.clear()
            with self.subTest(point), \
                 mock.patch.object(hil_test._BoardProcess, '__init__', enrolled), \
                 mock.patch.object(hil_test, '_interrupts_blocked', blocking), \
                 self.assertRaises(hil_test.RunInterrupted) as cm:
                self.run_boards([{'name': n} for n in 'abcd'], time.monotonic() + 60, lambda board: time.sleep(30))
            self.assertEqual(started, ['a'], point)
            self.assertIsNone(cm.exception.__cause__, 'no failure came first')

    def test_an_ignored_sigint_stays_ignored(self):
        self.addCleanup(signal.signal, signal.SIGINT, signal.signal(signal.SIGINT, signal.SIG_IGN))

        def task(board):
            os.kill(os.getppid(), signal.SIGINT)
            return (board['name'], 0, [], [], None)
        self.assertEqual(len(self.run_boards([{'name': 'b'}], time.monotonic() + 60, task)), 1)
        self.assertIs(signal.getsignal(signal.SIGINT), signal.SIG_IGN)


class InterruptsDeferred(unittest.TestCase):
    def test_one_recorded_ends_the_run_once_it_is_over(self):
        self.addCleanup(signal.signal, signal.SIGINT, signal.signal(signal.SIGINT, signal.default_int_handler))
        over = []
        with self.assertRaises(KeyboardInterrupt), hil_test._interrupts_deferred() as interrupts:
            signal.raise_signal(signal.SIGINT)
            over.append(list(interrupts))
        self.assertEqual(over, [[signal.SIGINT]])
        self.assertIs(signal.getsignal(signal.SIGINT), signal.default_int_handler)


if __name__ == '__main__':
    unittest.main()
