#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# dual/host_info_to_device_cdc's 'ID vid:pid SN serial' parsing when tuh_mount_cb's notice lands
# mid-line (#4374), the host examples' device-info and MSC capacity records, and which boot printed them.
# The console is a fake: no port opens.
# Run directly:
#   python3 test/hil/test/test_hil_dual_parse.py
import os
import sys
import unittest
from unittest import mock

HIL = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = os.path.dirname(os.path.dirname(HIL))
sys.path.insert(0, HIL)

if sys.platform == 'win32':
    raise unittest.SkipTest("hil_test imports agentrc's rig harness (fcntl locks, process groups): POSIX only")

import usbtest_harness   # noqa: E402 - stubs pyserial before hil_test imports it
import hil_test          # noqa: E402
from helper import hil_util   # noqa: E402

CDC = ('1a86_55d4', '52D2003414')
MSC = ('21c4_0cc7', '90005893730A1A63')


def record(daddr, vid_pid, serial):
    """The lines print_device_info() writes up to the descriptor dump, serial included."""
    vid, pid = vid_pid.split('_')
    return f'Device {daddr}: ID {vid}:{pid} SN {serial}\r\nDevice Descriptor:\r\n'


# mimxrt1064_evk, run 41228404934: device 2 mounted while device 1's serial was being fetched
ISSUE = ('mounted device 1\r\n'
         'Device 1: ID 1a86:55d4 SN mounted device 2\r\n52D2003414\r\nDevice Descriptor:\r\n'
         + record(2, *MSC))
CLEAN = 'mounted device 1\r\n' + record(1, *CDC) + 'mounted device 2\r\n' + record(2, *MSC)


def devs(text):
    return [dev for _, dev in hil_test.parse_dev_info_records(text)]


class ParseDevInfoRecords(unittest.TestCase):
    def test_issue_transcript(self):
        self.assertEqual(devs(ISSUE), ['1a86_55d4_52D2003414', '21c4_0cc7_90005893730A1A63'])
        self.assertEqual(hil_test.parse_dev_info_records(ISSUE)[0][0], 'Device 1: ID 1a86:55d4 SN 52D2003414')

    def test_clean_transcript(self):
        self.assertEqual(devs(CLEAN), ['1a86_55d4_52D2003414', '21c4_0cc7_90005893730A1A63'])

    def test_every_split_of_the_issue_transcript(self):
        """Each prefix is what one read may have accumulated: it yields no serial but a full one."""
        full = {'1a86_55d4_52D2003414', '21c4_0cc7_90005893730A1A63'}
        for n in range(len(ISSUE) + 1):
            self.assertLessEqual(set(devs(ISSUE[:n])), full, repr(ISSUE[:n]))

    def test_notice_split_across_reads(self):
        head = 'Device 1: ID 1a86:55d4 SN mounted device 1'
        self.assertEqual(devs(head), [])
        self.assertEqual(devs(head + '2\r'), [])
        self.assertEqual(devs(head + '2\r\n52D2003414\r\n'), ['1a86_55d4_52D2003414'])

    def test_partial_serial_waits_for_its_line_end(self):
        self.assertEqual(devs('Device 1: ID 1a86:55d4 SN 52D20'), [])
        self.assertEqual(devs('Device 1: ID 1a86:55d4 SN mounted device 2\r\n52D20'), [])
        self.assertEqual(devs('Device 1: ID 1a86:55d4 SN 52D2003414\r'), [])

    def test_repeated_notices(self):
        text = ('Device 1: ID 1a86:55d4 SN mounted device 2\r\nunmounted device 2\r\nmounted device 3\r\n'
                '52D2003414\r\n' + record(3, *MSC) + 'unmounted device 3\r\nmounted device 3\r\n' + record(3, *MSC))
        self.assertEqual(devs(text), ['1a86_55d4_52D2003414', '21c4_0cc7_90005893730A1A63',
                                      '21c4_0cc7_90005893730A1A63'])

    def test_multi_digit_address(self):
        self.assertEqual(devs('Device 1: ID 1a86:55d4 SN mounted device 12\r\n52D2003414\r\n'),
                         ['1a86_55d4_52D2003414'])

    def test_wrong_and_missing_serials_pass_through(self):
        """A failed serial fetch prints '0' and an empty serial matches nothing; the cell's
        comparison against the roster then fails them."""
        text = record(1, '1a86_55d4', '52D2999999') + record(2, '21c4_0cc7', '0') + 'Device 3: ID 0951:1603 SN \r\n'
        self.assertEqual(devs(text), ['1a86_55d4_52D2999999', '21c4_0cc7_0'])

    def test_punctuated_serial_is_kept_whole(self):
        text = record(1, '1a86_55d4', 'ABC-DEF.1:2_3') + 'mounted device 2\r\n' + record(2, '1a86_55d4', 'AB')
        self.assertEqual(devs(text), ['1a86_55d4_ABC-DEF.1:2_3', '1a86_55d4_AB'])
        self.assertEqual(devs('Device 1: ID 1a86:55d4 SN ABC-DEF\r'), [])


def fake_clock(test) -> list:
    """time.sleep advances time.monotonic: the waits' deadlines run on simulated time, and a read may spend some."""
    now = [0.0]
    usbtest_harness.patch(test, hil_test.time, 'monotonic', lambda: now[0])
    usbtest_harness.patch(test, hil_test.time, 'sleep', lambda s: now.__setitem__(0, now[0] + s))
    return now


class FakeSerial:
    """Hands out one chunk per read, then nothing."""
    def __init__(self, chunks):
        self.chunks = list(chunks)
        self.timeout = None
        self.closed = False

    @property
    def in_waiting(self):
        return len(self.chunks[0]) if self.chunks else 0

    def read(self, n):
        return self.chunks.pop(0) if self.chunks else b''

    def close(self):
        self.closed = True


class SlowSerial(FakeSerial):
    """Every read blocks a full second (SERIAL_READ_TIMEOUT on a silent port) and returns nothing."""
    def __init__(self, test, fail=None):
        super().__init__([])
        self.now, self.fail, self.reads = fake_clock(test), fail, 0

    def read(self, n):
        self.reads += 1
        if self.fail:
            raise self.fail
        self.now[0] += 1
        return b''


class SerialWaits(unittest.TestCase):
    """The enumeration waits are deadlines on the monotonic clock: a slow read spends the budget, it does not
    stretch it, and an exceptional read still closes the port."""
    BOARD = {'uid': 'U', 'flasher': {'name': 'jlink'}, 'dev_attached': [{'vid_pid': '1a86:55d4', 'serial': 'S'}]}

    def setUp(self):
        usbtest_harness.patch(self, hil_test, 'enum_timeout', lambda: 3)
        usbtest_harness.patch(self, hil_util, 'get_serial_dev', lambda *a: '/dev/null')
        usbtest_harness.patch(self, sys, 'stdout', usbtest_harness.Out())

    def run_dual(self, ser):
        usbtest_harness.patch(self, hil_test, 'open_serial_dev', lambda port: ser)
        return hil_test.test_dual_host_info_to_device_cdc(self.BOARD)

    def test_a_slow_read_spends_the_budget(self):
        for name, run in (('dual', self.run_dual), ('host', lambda ser: (
                usbtest_harness.patch(self, hil_test, 'open_console_reset', lambda b: ser),
                hil_test.test_host_device_info(self.BOARD)))):
            with self.subTest(name):
                ser = SlowSerial(self)
                with self.assertRaisesRegex(AssertionError, 'No data from device'):
                    run(ser)
                # 3 s at 1 s a read plus 0.1 s a sleep: a countdown of 0.1 s a pass made 30 reads, 33 s
                self.assertEqual(ser.reads, 3)
                self.assertTrue(ser.closed)

    def test_an_exceptional_read_closes_the_port(self):
        ser = SlowSerial(self, fail=OSError('device disconnected'))
        with self.assertRaisesRegex(OSError, 'device disconnected'):
            self.run_dual(ser)
        self.assertTrue(ser.closed)

    def test_opening_a_port_that_never_opens_is_bounded_by_the_deadline(self):
        now = fake_clock(self)
        tries = []

        def busy(*a, **k):
            tries.append(now[0])
            now[0] += 1
            raise hil_test.serial.SerialException('busy')
        usbtest_harness.patch(self, hil_test.serial, 'Serial', busy)
        with self.assertRaisesRegex(AssertionError, 'Cannot open port /dev/null'):
            hil_test.open_serial_dev('/dev/null')
        self.assertEqual(len(tries), 3)


class CellVerdict(unittest.TestCase):
    BOARD = {'uid': 'U', 'flasher': {'name': 'jlink'},
             'dev_attached': [{'vid_pid': CDC[0].replace('_', ':'), 'serial': CDC[1]},
                              {'vid_pid': MSC[0].replace('_', ':'), 'serial': MSC[1]}]}

    def run_cell(self, text, size):
        data = text.encode()
        chunks = [data[i:i + size] for i in range(0, len(data), size)]
        usbtest_harness.patch(self, hil_util, 'get_serial_dev', lambda *a: '/dev/null')
        usbtest_harness.patch(self, hil_test, 'open_serial_dev', lambda port: FakeSerial(chunks))
        usbtest_harness.patch(self, hil_test, 'enum_timeout', lambda: len(chunks) + 1)   # 10 reads a unit
        fake_clock(self)
        out = usbtest_harness.Out()
        usbtest_harness.patch(self, sys, 'stdout', out)
        return hil_test.test_dual_host_info_to_device_cdc(self.BOARD)

    def test_declared_devs_print_as_the_host_examples_do(self):
        board = {'dev_attached': [{'vid_pid': 'abcd:1234', 'serial': '\u0409'}, {'vid_pid': '1a86:7523'}]}
        self.assertEqual(hil_test.declared_devs(board), ['abcd_1234_\u0409', '1a86_7523_0'])
        with self.assertRaisesRegex(AssertionError, "agentrc's board registry"):
            hil_test.declared_devs({'tests': {}})

    def test_issue_transcript_passes_in_any_chunking(self):
        for size in (1, 7, 43, len(ISSUE)):
            self.assertEqual(self.run_cell(ISSUE, size), 0, size)

    def test_wrong_serial_fails(self):
        with self.assertRaisesRegex(AssertionError, r"Enumerated \['1a86_55d4_52D2999999'"):
            self.run_cell(record(1, '1a86_55d4', '52D2999999') + record(2, *MSC), 16)


def host_console(test, chunks, timeout=1, reset=True):
    """A host test's console handing out `chunks`, on simulated time. What a test types ends it with StopIteration:
    its console was accepted."""
    ser = FakeSerial(chunks)
    ser.reset_input_buffer = mock.Mock(side_effect=StopIteration)
    usbtest_harness.patch(test, hil_test, 'open_console_reset', lambda b: ser)
    usbtest_harness.patch(test, hil_test, 'enum_timeout', lambda: timeout)
    usbtest_harness.patch(test, hil_test.hil_flash, 'reset_primitive', lambda name: object() if reset else None)
    usbtest_harness.patch(test, sys, 'stdout', usbtest_harness.Out())
    fake_clock(test)


class ConsoleBanner(unittest.TestCase):
    def test_every_banner_is_the_examples_own(self):
        """The banner each host test waits for is printed by the examples it runs on."""
        board = {'flasher': {'name': 'jlink'}, 'dev_attached': [{'vid_pid': '1:2', 'is_cdc': True, 'is_msc': True}]}
        host_console(self, [])
        reader = mock.Mock(side_effect=StopIteration)
        usbtest_harness.patch(self, hil_test, 'read_console_boot', reader)
        for name in ('device_info', 'cdc_msc_hid', 'cdc_msc_hid_freertos', 'msc_file_explorer',
                     'msc_file_explorer_freertos'):
            with self.subTest(name):
                with self.assertRaises(StopIteration):
                    getattr(hil_test, f'test_host_{name}')(board)
                banner = reader.call_args[0][2].decode()
                with open(os.path.join(REPO, 'examples', 'host', name, 'src', 'main.c'), encoding='utf-8') as f:
                    self.assertRegex(f.read(), rf'printf\("[^"]*{banner}[^"]*\\r\\n"\);')


class HostDeviceInfo(unittest.TestCase):
    """host/device_info completes on, and compares, terminated records of the current boot only."""
    BANNER = 'TinyUSB Device Info Example\r\n'

    def run_cell(self, board, text, size, earlier=''):
        data = (earlier + self.BANNER + text).encode()
        chunks = [data[i:i + size] for i in range(0, len(data), size)]
        host_console(self, chunks, timeout=len(chunks) + 1)
        return hil_test.test_host_device_info(board)

    def test_issue_transcript_passes_in_any_chunking(self):
        for size in (1, 7, 43, len(ISSUE)):
            self.assertEqual(self.run_cell(CellVerdict.BOARD, ISSUE, size), 0, size)

    def test_the_previous_boots_records_do_not_pass(self):
        only_cdc = record(1, *CDC)
        for size in (7, len(ISSUE)):
            with self.subTest(size), self.assertRaisesRegex(AssertionError, r"Enumerated \['1a86_55d4_52D2003414'\]"):
                self.run_cell(CellVerdict.BOARD, only_cdc, size, earlier=CLEAN)

    def test_a_boot_that_ran_on_while_the_flasher_attached_does_not_pass(self):
        old = (self.BANNER + CLEAN).encode()
        host_console(self, [b'', old, self.BANNER.encode()], timeout=2)
        with self.assertRaisesRegex(AssertionError, r'Enumerated \[\]'):
            hil_test.test_host_device_info(CellVerdict.BOARD)
        host_console(self, [b'', old, old], timeout=2)
        self.assertEqual(hil_test.test_host_device_info(CellVerdict.BOARD), 0)

    def test_each_boot_settles_for_itself(self):
        old, new = (self.BANNER + CLEAN).encode(), self.BANNER.encode()
        # one read every 0.1 s: a second whole boot at 0.4 s, the reset's banner at 0.7 s
        host_console(self, [old, b'', b'', b'', old, b'', b'', new], timeout=2)
        with self.assertRaisesRegex(AssertionError, r'Enumerated \[\]'):
            hil_test.test_host_device_info(CellVerdict.BOARD)

    def test_a_match_settles_past_the_enumeration_time(self):
        old, new = (self.BANNER + CLEAN).encode(), self.BANNER.encode()
        late = [b''] * 9 + [old]                    # whole at 0.9 s of 1
        host_console(self, late)
        self.assertEqual(hil_test.test_host_device_info(CellVerdict.BOARD), 0)
        host_console(self, late + [b'', b'', new])
        with self.assertRaisesRegex(AssertionError, r'Enumerated \[\]'):
            hil_test.test_host_device_info(CellVerdict.BOARD)
        host_console(self, late + [b'', b'', old])  # settles once more, but gets no more time
        with self.assertRaisesRegex(AssertionError, 'another boot began as the enumeration time ended'):
            hil_test.test_host_device_info(CellVerdict.BOARD)

    def test_a_declared_prefix_of_the_serial_fails(self):
        # the read that ends at '52D20' must not complete a board that declares 52D20
        board = {'flasher': {'name': 'jlink'}, 'dev_attached': [{'vid_pid': '1a86:55d4', 'serial': '52D20'}]}
        text = 'Device 1: ID 1a86:55d4 SN 52D20' + '03414\r\nDevice Descriptor:\r\n'
        with self.assertRaisesRegex(AssertionError, r"Enumerated \['1a86_55d4_52D2003414'\]"):
            self.run_cell(board, text, len(self.BANNER + 'Device 1: ID 1a86:55d4 SN 52D20'))

    def test_a_declared_serial_that_prefixes_the_punctuated_one_fails(self):
        board = {'flasher': {'name': 'jlink'}, 'dev_attached': [{'vid_pid': '1a86:55d4', 'serial': 'AB'}]}
        with self.assertRaisesRegex(AssertionError, r"Enumerated \['1a86_55d4_AB-1'\]"):
            self.run_cell(board, record(1, '1a86_55d4', 'AB-1'), 7)

    def test_a_declared_punctuated_serial_passes(self):
        board = {'flasher': {'name': 'jlink'}, 'dev_attached': [{'vid_pid': '1a86:55d4', 'serial': 'AB-1'}]}
        self.assertEqual(self.run_cell(board, record(1, '1a86_55d4', 'AB-1'), 7), 0)


class MscCapacity(unittest.TestCase):
    """check_msc_info: a complete 'Disk Size' record, matching a declared count/size pair."""
    LEXAR = {'vid_pid': '21c4:0cc7', 'is_msc': True, 'block_size': 512, 'block_count': 60620800}

    @staticmethod
    def disk(count, size=512):
        return f'Disk Size: {count} {size}-byte blocks: {count * size // (1024 * 1024)} MB\r\n'

    def check(self, text, devs):
        usbtest_harness.patch(self, sys, 'stdout', usbtest_harness.Out())
        hil_test.check_msc_info(text, devs)

    def test_the_declared_capacity_passes(self):
        self.check('Lexar    USB Flash Drive  PMAP\r\n' + self.disk(60620800), [self.LEXAR])

    def test_an_esp_idf_line_ending_passes(self):
        self.check(self.disk(60620800).replace('\r\n', '\r\r\n'), [self.LEXAR])

    def test_a_wrong_count_fails(self):
        with self.assertRaisesRegex(AssertionError, 'reported 30310400 512-byte blocks'):
            self.check(self.disk(30310400), [self.LEXAR])

    def test_a_wrong_size_fails(self):
        with self.assertRaisesRegex(AssertionError, 'reported 60620800 4096-byte blocks'):
            self.check(self.disk(60620800, 4096), [self.LEXAR])

    def test_a_truncated_or_malformed_record_fails(self):
        for text in ('Disk Size: 606', 'Disk Size: 60620800 512-byte blocks', 'Disk Size: garbage\r\n'):
            with self.subTest(text), self.assertRaisesRegex(AssertionError, 'not reported as a complete'):
                self.check(text, [self.LEXAR])

    def test_any_declared_device_may_match_and_every_record_must(self):
        other = {'vid_pid': '048d:04d2', 'is_msc': True, 'block_size': 512, 'block_count': 30720000}
        self.check(self.disk(30720000), [self.LEXAR, other])
        with self.assertRaisesRegex(AssertionError, 'reported 1 512-byte blocks'):
            self.check(self.disk(30720000) + self.disk(1), [self.LEXAR, other])

    def test_an_undeclared_field_matches_any_value(self):
        self.check(self.disk(123), [{'vid_pid': '21c4:0cc7', 'is_msc': True, 'block_size': 512}])
        self.check(self.disk(123, 4096), [{'vid_pid': '21c4:0cc7', 'is_msc': True}])

    def explore(self, chunks, reset):
        """The text test_host_msc_file_explorer hands check_msc_info, its console reading `chunks`."""
        seen = []

        host_console(self, chunks, reset=reset)
        usbtest_harness.patch(self, hil_test, 'check_msc_info', lambda text, devs: seen.append(text))
        with self.assertRaises(StopIteration):
            hil_test.test_host_msc_file_explorer({'flasher': {'name': 'jlink'}, 'dev_attached': [self.LEXAR]})
        return seen

    def test_the_explorer_waits_for_the_record_to_end(self):
        # a read that stops inside the count must not end the wait with a truncated record
        head = 'MassStorage device is mounted\r\nDisk Size: 606'
        text = head + '20800 512-byte blocks: 29600 MB\r\n'
        chunks = [head.encode(), text[len(head):].encode()]
        self.assertEqual(self.explore(chunks, False), [text])   # no reset: this boot is all of it

    def test_after_a_reset_the_explorer_waits_for_this_boots_record(self):
        # the flash boot's complete record must neither end the wait nor reach the check
        earlier = 'MassStorage device is mounted\r\n' + self.disk(1)
        head = ' Example\r\nMassStorage device is mounted\r\nDisk Size: 606'
        text = head + '20800 512-byte blocks: 29600 MB\r\n'
        chunks = [earlier.encode(), b'TinyUSB Host MassStorage Explorer' + head.encode(), text[len(head):].encode()]
        self.assertEqual(self.explore(chunks, True), [text])   # from the banner on


class HostCdcMscHid(unittest.TestCase):
    """host/cdc_msc_hid: the mounts that end the wait are the current boot's."""
    BANNER = b'TinyUSB Host CDC MSC HID with FreeRTOS Example\r\n'
    MOUNTS = b'CDC Interface is mounted: address = 1\r\nA MassStorage device is mounted\r\n' \
             b'Disk Size: 60620800 512-byte blocks: 29600 MB\r\n'

    def run_cell(self, chunks):
        host_console(self, chunks)
        hil_test.test_host_cdc_msc_hid({'flasher': {'name': 'jlink'}, 'dev_attached': [
            {'vid_pid': '1a86:55d4', 'is_cdc': True}, dict(MscCapacity.LEXAR)]})

    def test_the_previous_boots_mounts_do_not_pass(self):
        with self.assertRaisesRegex(AssertionError, 'CDC device not mounted'):
            self.run_cell([self.MOUNTS, self.BANNER])

    def test_this_boots_mounts_pass(self):
        with self.assertRaises(StopIteration):
            self.run_cell([self.MOUNTS, self.BANNER, self.MOUNTS])


if __name__ == '__main__':
    unittest.main()
