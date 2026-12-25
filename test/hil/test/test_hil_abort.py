#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# host/abort_test's console checks: only the current boot counts, and a driver aborts all or, if listed, nothing.
# Run directly:
#   python3 test/hil/test/test_hil_abort.py
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

if sys.platform == 'win32':
    raise unittest.SkipTest("hil_test imports agentrc's rig harness (fcntl locks, process groups): POSIX only")

import usbtest_harness   # noqa: E402,F401 - stubs pyserial before hil_test imports it
import hil_test          # noqa: E402


def report(idle=200, active=137, split=None, verdict='PASS'):
    split_line = ('split: not run, no full-speed device behind a high-speed hub\r\n' if split is None
                  else f'split: {split} of 200 aborted\r\n')
    return (f'drive addr 1\r\nidle: {idle} of 200 aborted\r\n'
            f'active: {active} of 200 aborted, then 26 whole reads, 111 partial, up to 0 bytes dropped\r\n{split_line}'
            f'ABORT_TEST {verdict}\r\n')


class CheckAbortReport(unittest.TestCase):
    def test_all_aborted(self):
        self.assertEqual(hil_test.check_abort_report(report(split=200), True),
                         'idle 200/200, active 137/200, split 200/200')

    def test_failure_names_the_reason(self):
        with self.assertRaisesRegex(AssertionError, 'I 3: buffer written after the abort'):
            hil_test.check_abort_report('ABORT_TEST FAIL I 3: buffer written after the abort\r\n', True)

    def test_restart_after_the_echo(self):
        for again in ('ABORT_TEST starts in 10 s\r\nrun -\r\n', 'ABORT_TEST starts in 10 s\r\n', 'run -\r\n'):
            for before in ('\r\n', '\r\nidle: 200 of 200 aborted\r\n'):
                with self.subTest(again=again, before=before), self.assertRaisesRegex(AssertionError, 'restarted'):
                    hil_test.check_abort_report(before + again + report(), True)

    def test_no_verdict(self):
        with self.assertRaisesRegex(AssertionError, 'no verdict'):
            hil_test.check_abort_report('idle: 200 of 200 aborted\r\n', True)

    def test_driver_that_stopped_aborting(self):
        for counts in ({'idle': 0}, {'idle': 199}, {'split': 199}):
            with self.subTest(counts), self.assertRaises(AssertionError):
                hil_test.check_abort_report(report(**counts), True)

    def test_reads_that_all_completed_before_the_abort(self):
        self.assertEqual(hil_test.check_abort_report(report(active=0, split=200), True),
                         'idle 200/200, active 0/200, split 200/200')

    def test_driver_that_cannot_abort(self):
        hil_test.check_abort_report(report(idle=0, active=0), False)
        with self.assertRaisesRegex(AssertionError, 'NO_ABORT_BOARDS'):
            hil_test.check_abort_report(report(idle=200, active=0), False)

    def test_missing_phase(self):
        with self.assertRaisesRegex(AssertionError, 'phase missing'):
            hil_test.check_abort_report('ABORT_TEST PASS\r\n', True)

    def test_split_not_run_is_shown(self):
        self.assertEqual(hil_test.check_abort_report(report(), True), 'idle 200/200, active 137/200, split: not run')

    def test_split_neither_run_nor_reported(self):
        text = ''.join(line for line in report().splitlines(True) if not line.startswith('split'))
        with self.assertRaisesRegex(AssertionError, 'phase missing'):
            hil_test.check_abort_report(text, True)


class Board:
    """A console holding `earlier` output, on a clock that each read advances. The firmware listens from `listens_at` on
    and answers a complete token with `answer`, `size` bytes per read."""
    def __init__(self, earlier=b'', answer=b'', listens_at=1.0, size=1000):
        self.out, self.answer, self.listens_at, self.size = earlier, answer, listens_at, size
        self.now = 0.0
        self.in_waiting = 0

    def read(self, _size):
        self.now += 0.1
        chunk, self.out = self.out[:self.size], self.out[self.size:]
        return chunk

    def write(self, line):
        if self.now >= self.listens_at and self.answer:
            self.out += b'run ' + line.rstrip() + b'\r\n' + self.answer
            self.answer = b''


class RunAbortTest(unittest.TestCase):
    PASS = report().encode()
    FAIL = b'ABORT_TEST FAIL I 0: next read failed\r\n'

    def run_test(self, board):
        with mock.patch.object(hil_test.time, 'monotonic', lambda: board.now):
            return hil_test.run_abort_test(board)[0].strip()

    def test_only_what_follows_the_echo_counts(self):
        for size in (1, 7, 1000):
            for earlier in (b'', self.PASS, self.PASS[:-1], b'run 00000000\r\n' + self.PASS):
                with self.subTest(size=size, earlier=earlier):
                    self.assertEqual(self.run_test(Board(earlier, self.FAIL, size=size)), self.FAIL.strip())

    def test_board_that_listens_late(self):
        self.assertEqual(self.run_test(Board(self.PASS, self.FAIL, listens_at=20)), self.FAIL.strip())

    def test_board_that_never_answers(self):
        for earlier in (b'', self.PASS, b'run -\r\n' + self.PASS):
            with self.subTest(earlier):
                self.assertEqual(self.run_test(Board(earlier)), b'')


if __name__ == '__main__':
    unittest.main()
