#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reset_TT for the cases and transitions that can strand a hub TT buffer (helper/hil_tt,
agentrc's hil_tt, whose own tests cover the TT lookup, the request and the helper's outcomes):
when usbtest and hil_test send it, and that its child runs through this harness's runner.
Whether the hub frees the buffer is proven on the rig."""
import io
import itertools
import json
import os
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
    raise unittest.SkipTest("hil_test imports agentrc's rig harness (fcntl locks, process groups): POSIX only")

import usbtest_harness  # noqa: E402 - stubs serial before hil_test is imported
import hil_flash  # noqa: E402
import hil_test  # noqa: E402
import usbtest  # noqa: E402
from helper import agentrc, hil_tt, hil_util  # noqa: E402


class Battery(unittest.TestCase):
    """usbtest resets after each unlink case and each failed case, and an unconfirmed reset
    ends the battery unsuccessfully without calling the device wedged."""

    def main(self, tests, ok=True, tt=None, settle=0):
        fails = {13: 'errno 110 (Connection timed out)', 29: 'errno 32 (Broken pipe)'}
        last, resets = [], []

        def run_case(num, d, tu, quick, timeout):
            last[:] = [num]
            r = {'num': num, 'name': 'x', 'params': ''}
            if num in fails:
                r.update(status='FAIL', detail=fails[num])
            else:
                r.update(status='PASS', secs=0.1)
            return r

        answers = itertools.chain(ok, itertools.repeat(True)) if isinstance(ok, list) else itertools.repeat(ok)
        tt = tt or types.SimpleNamespace(reset_tt=lambda busport, speed, run: resets.append(last[0]) or next(answers))
        usbtest_harness.patch(self, usbtest, 'TT_POLL', 0)
        usbtest_harness.patch(self, usbtest, 'TT_SETTLE', settle)
        usbtest_harness.stub_device(self, usbtest, run_case)
        usbtest_harness.patch(self, usbtest, 'bind_usbtest', lambda d: None)
        usbtest_harness.patch(self, usbtest, '_tt', lambda: tt)
        usbtest_harness.argv(self, '--tests', tests)
        out = usbtest_harness.Out()
        with redirect_stdout(out), redirect_stderr(io.StringIO()):
            rc = usbtest.main()
        return resets, json.loads(out.getvalue()), rc

    def test_which_cases_reset(self):
        resets, data, _ = self.main('1,11,12,24,13,29')
        self.assertEqual(resets, [11, 12, 24, 13, 29])
        self.assertEqual((data['failed'], data['wedged']), (2, False))

    def test_a_reset_confirmed_once_the_hub_settles_continues_the_battery(self):
        resets, data, rc = self.main('1,11,12', ok=[False, False, True], settle=90)
        self.assertEqual(resets, [11, 11, 11, 12])
        self.assertEqual(([c['status'] for c in data['cases']], rc), (['PASS'] * 3, 0))

    def settle(self, answers, budget_end=None, late=0.0):
        """reset_tt_settled on a fake clock whose sleep overruns by `late`: the start times of its calls."""
        now, starts, it = [0.0], [], iter(answers)
        usbtest_harness.patch(self, usbtest.time, 'monotonic', lambda: now[0])
        usbtest_harness.patch(self, usbtest.time, 'sleep', lambda s: now.__setitem__(0, now[0] + s + late))
        usbtest_harness.patch(self, usbtest, '_tt', lambda: types.SimpleNamespace(
            reset_tt=lambda *a, **kw: starts.append(now[0]) or next(it)))
        return usbtest.reset_tt_settled(usbtest_harness.DEV, budget_end), starts

    def test_no_retry_starts_past_the_settle_window(self):
        ok, starts = self.settle(itertools.repeat(False))
        self.assertFalse(ok)
        self.assertLessEqual(max(starts), usbtest.TT_SETTLE)
        self.assertEqual(len(starts), usbtest.TT_SETTLE // usbtest.TT_POLL + 1)

    def test_no_retry_starts_past_the_battery_budget(self):
        self.assertEqual(self.settle([False, True], budget_end=1), (False, [0.0]))
        self.assertEqual(self.settle([False, True], budget_end=2), (True, [0.0, 2.0]))
        self.assertEqual(self.settle([False, True], budget_end=2, late=0.25), (False, [0.0]))

    def test_unconfirmed_reset_ends_the_battery(self):
        resets, data, rc = self.main('1,11,12', ok=False)
        self.assertEqual(resets, [11])
        self.assertEqual([c['status'] for c in data['cases']], ['PASS', 'FAIL', 'BUDGET'])
        self.assertEqual((data['wedged'], rc > 0), (False, True))

    def test_unconfirmed_reset_after_the_last_case_is_not_a_pass(self):
        _, data, rc = self.main('11', ok=False)
        self.assertEqual(([c['status'] for c in data['cases']], rc > 0), (['FAIL'], True))

    def test_the_child_runs_through_the_harness_runner(self):
        # agentrc's hil_tt itself, its hil_root child caught where hil_util.run_cmd is looked up per call
        usbtest_harness.patch(self, usbtest_harness, 'DEV', {**usbtest_harness.DEV, 'speed': '12', 'sysname': '5-1.2'})
        usbtest_harness.patch(self, hil_tt.hil_root, 'tt_hub', lambda b: ('5-1', 2, 5, 58, (0, 0)))
        usbtest_harness.patch(self, hil_tt.hil_root, 'INSTALLED', '/nonexistent/hil_usbtest')   # this checkout's copy
        usbtest_harness.patch(self, hil_tt, '_unconfirmed', {})   # hil_process only scans /proc after the timeout
        spawned = []
        usbtest_harness.patch(self, hil_util, 'run_cmd', lambda cmd, **kw: spawned.append((cmd, kw))
                              or subprocess.CompletedProcess(cmd, 124, '', None))
        _, data, _ = self.main('11', tt=hil_tt)
        (cmd, kw), = spawned
        self.assertEqual(cmd[cmd.index('-I'):], ['-I', hil_tt.hil_root.__file__, 'reset-tt', '5-1.2'])
        self.assertEqual(Path(hil_tt.__file__).resolve(),
                         (Path(agentrc.identity()['root']) / 'skills/hil/scripts/hil_tt.py').resolve())
        self.assertEqual(kw, {'timeout': hil_tt.HELPER_TIMEOUT, 'quiet': True})
        self.assertEqual(data['cases'][0]['status'], 'FAIL')   # a timed-out helper is unconfirmed


class BeforeFlash(unittest.TestCase):
    """hil_test resets the port's TT before each flash, from one unambiguous live port, else
    the last port it saw the board on. The board is any TinyUSB example (VID cafe) or the
    usbtest firmware (Gadget Zero): each scan here is the cafe one, the Gadget Zero one empty
    unless `gz` names it."""

    @staticmethod
    def scanner(scans, gz=None):
        it, gz = iter(scans), iter(gz or [])
        return lambda **kw: next(it) if kw.get('vid') == 'cafe' else next(gz, [])

    def resets(self, *scans, ok=True, gz=None):
        usbtest_harness.patch(self, hil_test.usb_observe, 'usb_scan', self.scanner(scans, gz))
        usbtest_harness.patch(self, hil_test.usb_observe, 'read_sysfs', lambda path, *a: '12')
        seen = []
        usbtest_harness.patch(self, hil_test.hil_tt, 'reset_tt',
                              lambda busport, speed, run: seen.append((busport, speed)) or ok)
        usbtest_harness.patch(self, hil_test, '_dut_port', {})
        self.results = [hil_test.reset_dut_tt({'uid': 'U', 'name': 'b'}) for _ in scans]
        return seen

    def test_uses_the_live_port_then_the_last_seen_one(self):
        seen = self.resets([{'busport': '5-1.2', 'dir': '/x'}], [])
        self.assertEqual(seen, [('5-1.2', '12')] * 2)

    def test_a_gone_device_is_reset_only_if_last_seen_at_full_speed(self):
        td = TemporaryDirectory()
        self.addCleanup(td.cleanup)
        intf = Path(td.name) / '5-1' / '5-1:1.0'
        intf.mkdir(parents=True)
        (intf / 'bInterfaceProtocol').write_text('02\n')
        (intf.parent / 'busnum').write_text('5\n')
        for k, v in (('devnum', '58'), ('maxchild', '4'), ('idVendor', '05e3'), ('idProduct', '0610')):
            (intf.parent / k).write_text(v + '\n')
        usbtest_harness.patch(self, hil_tt.hil_root, 'SYS_USB', Path(td.name))
        usbtest_harness.patch(self, hil_tt, '_unconfirmed', {})
        usbtest_harness.patch(self, hil_tt, '_process', lambda: self.fail("hil_tt's own runner, not the harness's"))
        spawned = []
        usbtest_harness.patch(self, hil_util, 'run_cmd', lambda cmd, **kw: spawned.append(cmd)
                              or subprocess.CompletedProcess(cmd, 0, '', None))
        for speed, helpers in (('480', 0), ('12', 1)):
            spawned.clear()
            it = iter([[{'busport': '5-1.2', 'dir': '/x'}], []])
            sysfs = iter([speed])   # read only while the device is present
            usbtest_harness.patch(self, hil_test.usb_observe, 'usb_scan', self.scanner(it))
            usbtest_harness.patch(self, hil_test.usb_observe, 'read_sysfs', lambda path, *a: next(sysfs))
            usbtest_harness.patch(self, hil_test, '_dut_port', {})
            hil_test.reset_dut_tt({'uid': 'U', 'name': 'b'})
            spawned.clear()
            self.assertTrue(hil_test.reset_dut_tt({'uid': 'U', 'name': 'b'}))
            self.assertEqual(len(spawned), helpers, speed)

    def test_ambiguity_is_left_alone_and_keeps_the_cache(self):
        two = [{'busport': '5-1.3', 'dir': '/x'}, {'busport': '5-1.4', 'dir': '/y'}]
        self.assertEqual(self.resets(two), [])
        seen = self.resets([{'busport': '5-1.2', 'dir': '/x'}], two, [])
        self.assertEqual(seen, [('5-1.2', '12')] * 2)

    def test_the_usbtest_firmware_is_found_by_its_gadget_zero_id(self):
        seen = self.resets([], gz=[[{'busport': '5-1.2', 'dir': '/x'}]])
        self.assertEqual(seen, [('5-1.2', '12')])

    def test_one_serial_under_both_ids_is_ambiguous(self):
        self.assertEqual(self.resets([{'busport': '5-1.2', 'dir': '/x'}],
                                     gz=[[{'busport': '5-1.3', 'dir': '/y'}]]), [])

    def test_unconfirmed_reset_is_returned(self):
        two = [{'busport': '5-1.3', 'dir': '/x'}, {'busport': '5-1.4', 'dir': '/y'}]
        self.resets([{'busport': '5-1.2', 'dir': '/x'}], two, ok=False)
        self.assertEqual(self.results, [False, True])

    def test_unconfirmed_reset_is_named_in_the_attempt(self):
        logs = []
        usbtest_harness.patch(self, hil_flash, 'find_firmware', lambda *a, **k: Path('/fw.elf'))
        usbtest_harness.patch(self, hil_flash, 'flash_primitive',
                              lambda name: lambda *a, **k: subprocess.CompletedProcess('flash', 1, ''))
        usbtest_harness.patch(self, hil_test, 'reset_dut_tt', lambda b: False)
        usbtest_harness.patch(self, hil_test, 'skip_flash', False)
        usbtest_harness.patch(self, hil_test, 'max_retry', 1)
        usbtest_harness.patch(self, hil_test, 'log_line', lambda m, **k: logs.append(m))
        with redirect_stdout(io.StringIO()):
            hil_test.test_example({'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd'}},
                                  'v', 'device/cdc_msc')
        self.assertIn('Reset_TT unconfirmed', logs[-1])

    def test_reset_runs_before_the_flash(self):
        order = []

        usbtest_harness.patch(self, hil_flash, 'find_firmware', lambda *a, **k: Path('/fw.elf'))
        usbtest_harness.patch(self, hil_flash, 'flash_primitive',
                              lambda name: lambda *a, **k: order.append('flash')
                              or subprocess.CompletedProcess('flash', 1, ''))
        usbtest_harness.patch(self, hil_test, 'reset_dut_tt', lambda b: order.append('reset') or True)
        usbtest_harness.patch(self, hil_test, 'skip_flash', False)
        usbtest_harness.patch(self, hil_test, 'max_retry', 1)
        usbtest_harness.patch(self, hil_test, 'log_line', lambda *a, **k: None)
        with redirect_stdout(io.StringIO()):
            hil_test.test_example({'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd'}},
                                  'v', 'device/cdc_msc')
        self.assertEqual(order[:2], ['reset', 'flash'])


class StaleEnumeration(unittest.TestCase):
    """Consecutive examples share a by-id tty name (#4699): the test must not start on the previous image's node."""

    def run_example(self, leaves_after, flash_rc=0, serial_readable=True):
        """(events, output) of a run, on a fake clock, whose old enumeration, inode 7, ends at the `leaves_after`th
        look after the flash."""
        events, looks, now = [], itertools.count(1), [0.0]
        dev = {'busport': '1-1', 'dir': os.path.join(hil_test.usb_observe.SYS_USB_DEVICES, '1-1'), 'ino': 7}

        def enumeration_id(d):
            self.assertEqual(d, dev['dir'])
            if 'flash' not in events:
                return 7
            gone = next(looks) >= leaves_after
            events.append('gone' if gone else 'present')
            return 8 if gone else 7
        for obj, name, value in (
                (hil_flash, 'find_firmware', lambda *a, **k: Path('/fw.elf')),
                (hil_flash, 'flash_primitive', lambda name: lambda *a, **k: events.append('flash')
                 or subprocess.CompletedProcess('flash', flash_rc, '')),
                (hil_flash, 'rescue_openocd', lambda *a: False),
                (hil_test, 'reset_dut_tt', lambda b: True),
                (hil_test.usb_observe, 'usb_scan', lambda vid=None, **k: [dev] if vid and serial_readable else []),
                (hil_test, '_dut_port', {'U': ('1-1', '12')}),
                (hil_test.usb_observe, 'enumeration_id', enumeration_id),
                (hil_test.time, 'monotonic', lambda: now[0]),
                (hil_test.time, 'sleep', lambda s: now.__setitem__(0, now[0] + s)),
                (hil_test, 'test_device_cdc_msc', lambda b: events.append('test')),
                (hil_test, 'skip_flash', False), (hil_test, 'max_retry', 1),
                (hil_test, 'log_line', lambda m, **k: events.append(m))):
            usbtest_harness.patch(self, obj, name, value)
        hil_test.test_example({'name': 'b', 'uid': 'U', 'flasher': {'name': 'openocd'}}, 'v', 'device/cdc_msc')
        return events[:-1], events[-1]

    def test_the_test_waits_for_the_previous_enumeration_to_end(self):
        self.assertEqual(self.run_example(3)[0], ['flash', 'present', 'present', 'gone', 'test'])

    def test_an_unreadable_serial_is_found_on_the_boards_last_port(self):
        self.assertEqual(self.run_example(2, serial_readable=False)[0], ['flash', 'present', 'gone', 'test'])

    def test_an_enumeration_that_never_ends_only_delays_the_test(self):
        events, log = self.run_example(float('inf'))
        self.assertEqual((events[0], events[-1]), ('flash', 'test'))
        self.assertIn('previous enumeration still present', log)

    def test_a_failed_flash_waits_for_nothing(self):
        self.assertEqual(self.run_example(float('inf'), flash_rc=1)[0], ['flash'])


if __name__ == '__main__':
    unittest.main()
