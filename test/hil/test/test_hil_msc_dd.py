#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# host/msc_file_explorer's console checks: only the current boot's mount counts, and the `dd` report's sector count
# catches a lost typed digit of "dd 1024" (mimxrt1064_evk FreeRTOS read "dd 102"). The console is a fake: no port opens.
# Run directly:
#   python3 test/hil/test/test_hil_msc_dd.py
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

if sys.platform == 'win32':
    raise unittest.SkipTest("hil_test imports agentrc's rig harness (fcntl locks, process groups): POSIX only")

import usbtest_harness   # noqa: E402,F401 - stubs pyserial before hil_test imports it
import hil_test          # noqa: E402


def transcript(sectors):
    n = sectors * 512
    return (f'dd {sectors}\r\ndd: reading {sectors} sectors ({n} bytes), 32 sectors/xfer ...\r\n'
            f'dd: {n} bytes in 41 ms = 12787 KB/s (bus 12920 KB/s)\r\n> ')


class ParseDdReport(unittest.TestCase):
    def test_full_read(self):
        self.assertEqual(hil_test.parse_dd_report(transcript(1024)),
                         ('dd: 524288 bytes in 41 ms = 12787 KB/s (bus 12920 KB/s)', '12787 KB/s', 1024))

    def test_lost_digit_shows_in_the_sector_count(self):
        self.assertEqual(hil_test.parse_dd_report(transcript(102))[2], 102)

    def test_failed_read_has_no_speed(self):
        text = ('dd: reading 1024 sectors (524288 bytes), 32 sectors/xfer ...\r\n'
                'dd: read failed at sector 0 (32 sectors)\r\n')
        self.assertEqual(hil_test.parse_dd_report(text), (None, None, 1024))

    def test_no_report(self):
        self.assertEqual(hil_test.parse_dd_report('d 1024\r\nunknown command\r\n'), (None, None, None))


class MscExplorerBoot(unittest.TestCase):
    MOUNT = b'A MassStorage device (addr = 2) is mounted\r\nDisk Size: 60620800 512-byte blocks: 29600 MB\r\n'
    BANNER = b'TinyUSB Host MassStorage Explorer Example\r\n'

    def test_previous_boot_mount_is_not_this_boot(self):
        # mimxrt1064_evk on ci.lan: the flash boot's mount lines arrive after the console opened, then the reset banner
        self.assertNotIn(b'Disk Size', hil_test.msc_explorer_boot(self.MOUNT + self.BANNER, True))

    def test_mount_after_the_banner(self):
        self.assertIn(b'Disk Size', hil_test.msc_explorer_boot(self.MOUNT + self.BANNER + self.MOUNT, True))

    def test_no_banner_yet(self):
        self.assertEqual(hil_test.msc_explorer_boot(self.MOUNT, True), b'')

    def test_without_a_reset_the_flash_boot_is_the_current_one(self):
        # esptool has no reset-only mode: its flash boot's banner can come before the console opens
        self.assertEqual(hil_test.msc_explorer_boot(self.MOUNT, False), self.MOUNT)


class CheckDdReport(unittest.TestCase):
    def test_full_read_passes(self):
        _, speed, sectors = hil_test.parse_dd_report(transcript(1024))
        hil_test.check_dd_report(speed, sectors)

    def test_lost_digit_fails(self):
        _, speed, sectors = hil_test.parse_dd_report(transcript(102))
        with self.assertRaisesRegex(AssertionError, 'read 102 sectors, expected 1024'):
            hil_test.check_dd_report(speed, sectors)

    def test_no_speed_report_fails(self):
        with self.assertRaisesRegex(AssertionError, 'no speed report'):
            hil_test.check_dd_report(None, 1024)


class ConsoleReadUntil(unittest.TestCase):
    """The clock advances by the console's 0.1 s read timeout and the loop's sleep."""
    in_waiting = 0

    def setUp(self):
        self.now, self.chunks = 0.0, []
        for name, fn in (('monotonic', lambda: self.now), ('sleep', self.advance)):
            patcher = mock.patch.object(hil_test.time, name, fn)
            patcher.start()
            self.addCleanup(patcher.stop)

    def advance(self, seconds):
        self.now += seconds

    def read(self, _size):
        self.advance(0.1)
        return self.chunks.pop(0) if self.chunks else b''

    def test_a_silent_console_ends_at_the_timeout(self):
        self.assertEqual(hil_test.console_read_until(self, lambda r: False, 10), b'')
        self.assertAlmostEqual(self.now, 10, delta=0.2)

    def test_a_split_answer_ends_the_wait(self):
        self.chunks = [b'12 K', b'B/s\r\n', b'> ', b'late']
        self.assertEqual(hil_test.console_read_until(self, lambda r: b'KB/s' in r and b'>' in r, 30), b'12 KB/s\r\n> ')
        self.assertLess(self.now, 1)


if __name__ == '__main__':
    unittest.main()
