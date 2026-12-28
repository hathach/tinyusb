#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""usbtest's per-case options and throughput, and the battery's exit status. The case run and
its verdict are agentrc's hil_usbtest, tested there; run_case here runs a fake testusb that
prints kernel tools/usb/testusb.c's own strings, main() runs with stubbed discovery. The
strings are checked against the rig's testusb by a real battery run."""
import io
import itertools
import json
import os
import signal
import stat
import subprocess
import sys
import types
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from tempfile import TemporaryDirectory

TEST_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(TEST_DIR))
if sys.platform == 'win32':
    raise unittest.SkipTest("usbtest imports agentrc's hil_usbtest (fcntl, Linux usbfs): POSIX only")

import usbtest_harness  # noqa: E402 - stubs serial before hil_test is imported
import session_child  # noqa: E402
import usbtest  # noqa: E402

NODE = '/dev/bus/usb/001/005'
# testusb -A <node> -D <node> -t <n>: stderr first, then stdout. FAKE_OUT is a format string over the
# node and case; '%s' is the device name as testusb prints it.
FAKE_TESTUSB = f'''#!{sys.executable}
import os, sys
node = sys.argv[sys.argv.index('-D') + 1]
case = int(sys.argv[sys.argv.index('-t') + 1])
sys.stdout.write(os.environ['FAKE_OUT'].replace('%s', node).replace('%d', str(case)))
sys.exit(int(os.environ.get('FAKE_RC', '0')))
'''
SPEED = '%s: %s may see only control tests\nhigh speed\t%s\t0\n'   # testusb.c main, handle_testdev


class RunCase(unittest.TestCase):
    def setUp(self):
        td = TemporaryDirectory()
        self.addCleanup(td.cleanup)
        self.testusb = os.path.join(td.name, 'testusb')
        with open(self.testusb, 'w') as f:
            f.write(FAKE_TESTUSB)
        os.chmod(self.testusb, stat.S_IRWXU)
        usbtest_harness.patch(self, usbtest.hil_usbtest, 'dmesg_tail', lambda: '')
        usbtest_harness.patch(self, usbtest.hil_usbtest, 'node_writable', lambda node: True)
        self.addCleanup(os.environ.pop, 'FAKE_OUT', None)
        self.addCleanup(os.environ.pop, 'FAKE_RC', None)

    def case(self, out, num=1, rc=0):
        os.environ['FAKE_OUT'], os.environ['FAKE_RC'] = out, str(rc)
        return usbtest.run_case(num, {'node': NODE, 'speed': '480'}, self.testusb, False, 30)

    def test_pass_line_keeps_the_case_identity(self):
        r = self.case(SPEED + '%s test %d,    3.004567 secs\n')   # "%s test %d, %4d.%.06d secs"
        self.assertEqual(r, {'num': 1, 'name': usbtest.CASE_NAMES[1], 'params': usbtest.PARAMS[1][1],
                             'status': 'PASS', 'secs': 3.004567})

    def test_perf_case_reports_throughput(self):
        r = self.case(SPEED + '%s test %d,    2.000000 secs\n', num=27)
        self.assertEqual(r['status'], 'PASS')
        self.assertEqual(r['mbps'], round(128 * 1024 * 32 / 2 / 1e6, 2))   # HS -c 128 -s 1024 -g 32

    def test_a_failed_perf_case_has_no_throughput(self):
        r = self.case(SPEED + '%s test %d --> 110 (Connection timed out)\n', num=27)
        self.assertEqual(r['status'], 'FAIL')
        self.assertNotIn('mbps', r)


class Options(unittest.TestCase):
    """The provider gets each case's options for the device's speed verbatim, --quick dividing
    every count by 8, and main's WEDGE_CONFIRM_S."""

    def options(self, speed, quick, num=1):
        seen = []
        usbtest_harness.patch(self, usbtest.hil_usbtest, 'run_case', lambda *a, **kw: seen.append((a, kw))
                              or {'status': 'NOTRUN'})
        usbtest.run_case(num, {'node': NODE, 'speed': speed}, '/x/testusb', quick, 30)
        (args, kw), = seen
        self.assertEqual(args[:3] + args[4:], ('/x/testusb', NODE, num, 30))
        self.assertEqual(kw, {'wedge_confirm': usbtest.WEDGE_CONFIRM_S})
        return args[3]

    def test_full_and_high_speed(self):
        self.assertEqual(self.options('12', False), ['-c', '128', '-s', '1024', '-v', '512'])
        self.assertEqual(self.options('480', False), ['-c', '512', '-s', '1024', '-v', '512'])

    def test_quick_divides_the_count(self):
        self.assertEqual(self.options('480', True), ['-c', '64', '-s', '1024', '-v', '512'])
        self.assertEqual(self.options('12', True, num=0), ['-c', '1'])


class ExitStatus(unittest.TestCase):
    """What main() returns and says when a battery ends without a clean verdict."""

    def main(self, *extra, find=None, status='PASS', stranded=False):
        usbtest_harness.stub_device(self, usbtest, lambda num, d, tu, quick, timeout:
                                    {'num': num, 'name': 'x', 'params': '', 'status': status, 'secs': 0.1})
        usbtest_harness.patch(self, usbtest, 'bind_usbtest', lambda d: None)
        if find:
            usbtest_harness.patch(self, usbtest, 'find_device', find)
        if stranded:
            uo = types.SimpleNamespace(path_stranded=lambda p: True, SYS_USB_DEVICES='/sys/bus/usb/devices')
            usbtest_harness.patch(self, usbtest, '_uo', lambda: uo)
        usbtest_harness.argv(self, *extra)
        out, err = usbtest_harness.Out(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            rc = usbtest.main()
        text = out.getvalue()
        return rc, json.loads(text[text.find('{'):]), err.getvalue()

    def lookups(self, *answers):
        seq = iter(answers)
        return lambda serial: next(seq)

    def test_ambiguous_device_after_the_last_case_is_not_a_success(self):
        rc, data, _ = self.main('--tests', '0', find=self.lookups(
            dict(usbtest_harness.DEV), {'ambiguous': ['1-1', '1-2']}))
        self.assertEqual((rc, data['passed'], data['wedged']), (1, 1, True))

    def test_unreadable_device_after_the_last_case_is_not_a_success(self):
        rc, data, _ = self.main('--tests', '0', stranded=True,
                                find=self.lookups(dict(usbtest_harness.DEV), None))
        self.assertEqual((rc, data['wedged']), (1, True))

    def test_drop_after_the_last_case_fails_its_pass_only(self):
        for status, want in (('PASS', 'FAIL'), ('FAIL', 'FAIL'), ('NOTRUN', 'NOTRUN')):
            rc, data, _ = self.main('--tests', '0', status=status,
                                    find=self.lookups(dict(usbtest_harness.DEV), None))
            case = data['cases'][0]
            self.assertEqual((rc, data['wedged'], case['status']), (1, False, want), status)
            self.assertEqual('dropped off the bus' in case.get('detail', ''), status == 'PASS')

    def test_drop_mid_battery_keeps_the_pass_and_budgets_the_rest(self):
        rc, data, _ = self.main('--tests', '0,1', find=self.lookups(dict(usbtest_harness.DEV), None))
        self.assertEqual([c['status'] for c in data['cases']], ['PASS', 'BUDGET'])
        self.assertEqual((rc, data['passed'], data['notrun']), (1, 1, 1))

    def test_clean_run_still_exits_0(self):
        rc, data, err = self.main('--tests', '0')
        self.assertEqual((rc, data['wedged'], err), (0, False, ''))

    def test_failed_case_points_at_the_skill_once(self):
        for status in ('FAIL', 'NOTRUN'):
            rc, data, err = self.main('--tests', '0,1', status=status)
            self.assertEqual((rc, data['failed']), (2, 2))
            self.assertEqual(err.count('usbtest skill'), 1, status)


class Selection(unittest.TestCase):
    """The battery main() picks (device tier, --tier, --tests) and the order it touches the
    device in: host check, bind, pattern, then each case. Every device access is stubbed."""

    def main(self, *args, tier=1, compat=None, bind=None):
        calls = []

        def step(name, fail=None):
            def call(arg):
                calls.append((name, arg))
                if fail:
                    sys.exit(fail)
            return call
        usbtest_harness.stub_device(self, usbtest, lambda num, d, tu, quick, timeout:
                                    calls.append(('case', num)) or
                                    {'num': num, 'name': 'x', 'params': '', 'status': 'PASS', 'secs': 0.1})
        usbtest_harness.patch(self, usbtest, 'find_device', lambda serial: {**usbtest_harness.DEV, 'tier': tier})
        usbtest_harness.patch(self, usbtest, 'check_host_compat', step('compat', compat))
        usbtest_harness.patch(self, usbtest, 'bind_usbtest', step('bind', bind))
        usbtest_harness.patch(self, usbtest, 'set_pattern', step('pattern'))
        usbtest_harness.patch(self, usbtest, '_tt', lambda: types.SimpleNamespace(reset_tt=lambda *a, **kw: True))
        usbtest_harness.patch(self, sys, 'argv', ['usbtest.py', '--json', '--testusb', sys.executable, *args])
        with redirect_stdout(usbtest_harness.Out()), redirect_stderr(io.StringIO()):
            try:
                usbtest.main()
            except SystemExit as e:
                return calls, e.code
        return calls, None

    def cases(self, calls):
        return [arg for name, arg in calls if name == 'case']

    def battery(self, tier):
        return [n for t in range(1, tier + 1) for n in usbtest.TIER_CASES[t]]

    def test_each_tier_holds_the_documented_cases(self):
        # examples/device/usbtest/README.md's Tiers table; it fixes membership, not run order
        documented = {
            1: {0, 9, 10, *range(1, 9), 11, 12, 24, 13, 29, *range(17, 21), 27, 28},
            2: {14, 21},
            3: {25, 26},
            4: {15, 16, 22, 23},
        }
        self.assertEqual({t: set(c) for t, c in usbtest.TIER_CASES.items()}, documented)
        for tier, cases in usbtest.TIER_CASES.items():
            self.assertEqual(len(cases), len(set(cases)), tier)

    def test_the_device_tier_selects_every_case_up_to_it_in_order(self):
        for tier in usbtest.TIER_CASES:
            calls, error = self.main(tier=tier)
            self.assertIsNone(error, tier)
            self.assertEqual(self.cases(calls), self.battery(tier), tier)

    def test_tier_overrides_the_device_tier(self):
        self.assertEqual(self.cases(self.main('--tier', '3', tier=1)[0]), self.battery(3))
        self.assertEqual(self.cases(self.main('--tier', '1', tier=3)[0]), self.battery(1))

    def test_tests_overrides_the_tier_and_keeps_its_order(self):
        calls, error = self.main('--tier', '3', '--tests', '27, 5,0', tier=4)
        self.assertIsNone(error)
        self.assertEqual(self.cases(calls), [27, 5, 0])

    def test_a_tier_outside_the_battery_is_refused_before_the_device_is_touched(self):
        for tier in (0, max(usbtest.TIER_CASES) + 1):
            calls, error = self.main(tier=tier)
            self.assertIn('refusing to run an unknown/empty battery', error, tier)
            self.assertEqual(calls, [], tier)
        calls, error = self.main('--tier', str(max(usbtest.TIER_CASES) + 1))
        self.assertEqual((calls, error), ([], 2))   # argparse's choices

    def test_an_unknown_case_is_refused_before_the_device_is_touched(self):
        for tests in ('99', 'x', '-1', '0,', '²'):   # superscript 2: isdigit() but no int()
            calls, error = self.main('--tests', tests)
            self.assertIn('is not a known case number', error, tests)
            self.assertEqual(calls, [], tests)

    def test_a_duplicate_case_is_refused_before_the_device_is_touched(self):
        for tests in ('0, 0', '0,1,0'):
            calls, error = self.main('--tests', tests)
            self.assertIn('case 0 is listed twice', error, tests)
            self.assertEqual(calls, [], tests)

    def test_an_incompatible_host_is_refused_before_any_bind(self):
        calls, error = self.main('--tests', '0', compat='incompatible host controller')
        self.assertEqual(error, 'incompatible host controller')
        self.assertEqual(calls, [('compat', usbtest_harness.DEV)])

    def test_a_failed_bind_runs_no_case(self):
        calls, error = self.main('--tests', '0', bind='cannot bind')
        self.assertEqual(error, 'cannot bind')
        self.assertEqual([name for name, _ in calls], ['compat', 'bind'])

    def test_the_pattern_is_set_after_the_bind_and_before_any_case(self):
        calls, error = self.main('--tests', '0,1')
        self.assertIsNone(error)
        self.assertEqual(calls, [('compat', usbtest_harness.DEV), ('bind', usbtest_harness.DEV), ('pattern', 0),
                                 ('case', 0), ('case', 1)])


class Adapters(unittest.TestCase):
    """The thin calls into agentrc's hil_usbtest get the device's node and interface."""

    def test_host_check_and_bind_name_the_devices_node_and_interface_0(self):
        seen = []
        usbtest_harness.patch(self, usbtest.hil_usbtest, 'check_host_compat', lambda *a: seen.append(('compat', a)))
        usbtest_harness.patch(self, usbtest.hil_usbtest, 'ensure_usbtest_bound', lambda *a: seen.append(('bind', a)))
        usbtest.check_host_compat(usbtest_harness.DEV)
        usbtest.bind_usbtest(usbtest_harness.DEV)
        node = usbtest_harness.DEV['node']
        self.assertEqual(seen, [('compat', (node,)), ('bind', ('1-1:1.0', node))])
        seen.clear()
        usbtest.bind_usbtest({**usbtest_harness.DEV, 'sysname': '2-3'})
        self.assertEqual(seen, [('bind', ('2-3:1.0', node))])


# usbtest.py as a script, no device behind it: case 11 passes or hangs, and the Reset_TT or the recovery's
# probe reset that follows is a child of the harness's own runner, which leaves its pid in argv[2]. A second
# signal, argv[4] when not empty, lands as the runner's cleanup is entered, before any try of its own.
SCRIPT = '''
import os, runpy, signal, sys
sys.path[:0] = [sys.argv[1], os.path.dirname(sys.argv[1])]
import usbtest_harness
import hil_flash, usbtest
from helper import hil_tt, hil_util
pidfile, status, second = sys.argv[2:5]
CHILD = 'import os, sys, time; print(os.getpid(), file=open(sys.argv[1], "w"), flush=True); time.sleep(30)'
def step(*args, **kw):
    return hil_util.run_cmd([sys.executable, '-c', CHILD, pidfile], timeout=40)
hil_tt.reset_tt = step
hil_flash.convoy_safe = lambda flasher: True
hil_flash.reset_primitive = lambda name: step
runner = hil_util.provider().hil_process
stop_interrupted = runner._stop_interrupted
def stop_after_second(*args):
    if second:
        signal.raise_signal(signal.Signals[second])
    stop_interrupted(*args)
runner._stop_interrupted = stop_after_second
provider = usbtest.hil_usbtest
provider.find_device = lambda *a: dict(usbtest_harness.DEV)
provider.check_host_compat = provider.ensure_usbtest_bound = provider.set_pattern = lambda *a: None
provider.run_case = lambda *a, **kw: {'status': status, 'secs': 0.1, '_proc': None}
signal.signal(signal.SIGINT, signal.default_int_handler)
sys.argv = ['usbtest.py', '--json', '--tests', '11', '--testusb', sys.executable, '--recover-fw', 'fw',
            '--recover-board', '{"name": "b", "flasher": {"name": "openocd"}}']
runpy.run_path(usbtest.__file__, run_name='__main__')
'''


@unittest.skipUnless(sys.platform.startswith('linux'), 'Linux /proc')
class Interrupted(unittest.TestCase):
    def test_it_leaves_no_child_and_no_verdict(self):
        for (step, status), first, second in itertools.product(
                (('Reset_TT', 'PASS'), ('recovery', 'HUNG')), ('SIGTERM', 'SIGINT'), ('', 'SIGTERM', 'SIGINT')):
            with self.subTest(step, first=first, second=second), TemporaryDirectory() as td:
                self.interrupt(Path(td) / 'pid', step, status, first, second)

    def interrupt(self, pidfile, step, status, first, second):
        def child():
            text = pidfile.read_text() if pidfile.exists() else ''
            return int(text) if text.endswith('\n') else None

        def ended():
            state = session_child.proc_state_start(f'/proc/{child()}/stat')
            return state is None or state[0] == 'Z'
        run = subprocess.Popen([sys.executable, '-c', SCRIPT, TEST_DIR, str(pidfile), status, second],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            started = usbtest_harness.wait_for(child)
            run.send_signal(signal.Signals[first])
            out, err = run.communicate(timeout=20)
            self.assertTrue(started, err)
            self.assertTrue(usbtest_harness.wait_for(ended, 5), f'the {step} child outlived usbtest.py')
        finally:
            run.kill()
            if child() and not ended():
                os.killpg(child(), signal.SIGKILL)
        sigterm = first == 'SIGTERM'
        self.assertEqual((run.returncode, out), (128 + signal.SIGTERM if sigterm else -signal.SIGINT, ''))
        self.assertEqual('Traceback' in err, not sigterm)
        self.assertEqual('unrecovered hang' in err, status == 'HUNG')   # main's finally ran


if __name__ == '__main__':
    unittest.main()
