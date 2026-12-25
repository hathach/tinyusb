#!/usr/bin/env python3
#
# The MIT License (MIT)
#
# Copyright (c) 2023 HiFiPhile
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
# THE SOFTWARE.

# Host setup (required: a missing tool fails its test rather than skipping it):
#   - System packages: sudo apt install libmtp9 libmtp-runtime alsa-utils iproute2 iperf udev util-linux
#       libmtp9     pymtp ctypes load (device/mtp); Debian 13 uses libmtp9t64
#       libmtp-runtime  mtp-probe and the completed-device /dev/libmtp-* marker
#       alsa-utils  arecord (device/audio_test_freertos)
#       iproute2    isolated USB network test, run inside its own namespace
#       iperf       its host-to-device TCP rate, on builds with the lwiperf server
#       util-linux  unshare/nsenter for per-process user and network namespaces; the one root
#                   step, moving the interface in, is agentrc's hil_root netns (sudo)
#       udev        udevadm wait (systemd >= 251) for USB network initialization
#       openocd     unified openocd from https://github.com/hathach/openocd (branch tinyusb) for wch, rp2040/rp2350, analog max32
#   - device/usbtest: usbtest kernel module + testusb binary (kernel tools/usb/testusb.c) on PATH,
#     plus sudo for modprobe / sysfs writes
#   - Python packages: pip install -r requirements.txt
#
# udev rules :
# ACTION=="add", SUBSYSTEM=="tty", SUBSYSTEMS=="usb", MODE="0666", PROGRAM="/bin/sh -c 'echo $$ID_SERIAL_SHORT | rev | cut -c -8 | rev'", SYMLINK+="ttyUSB_%c.%s{bInterfaceNumber}"
# ACTION=="add", SUBSYSTEM=="block", SUBSYSTEMS=="usb", ENV{ID_FS_USAGE}=="filesystem", MODE="0666", PROGRAM="/bin/sh -c 'echo $$ID_SERIAL_SHORT | rev | cut -c -8 | rev'", RUN{program}+="/usr/bin/systemd-mount --no-block --automount=yes --collect $devnode /media/blkUSB_%c.%s{bInterfaceNumber}"

import collections
import ctypes
import io
import itertools
import math
import os
import pickle
import random
import re
import signal
import shlex
import struct
import sys
import tempfile
import time
from contextlib import contextmanager, redirect_stdout
from pathlib import Path
from typing import TypedDict, NotRequired, cast

import serial
import subprocess
import json
import glob
import multiprocessing
import multiprocessing.connection

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # PYTHONSAFEPATH drops it
import hil_flash
import session_child
import sysview_ci
import usbtest    # the recovery bounds and the device id; batteries run it as a subprocess
from helper import agentrc, hil_args, hil_lock, hil_report, hil_tt, hil_util, usb_observe
from helper.hil_util import device_tests, dual_tests, host_test
# Loaded before the board processes fork, under one name, so a board's RttError pickles back.
rtt = agentrc.load_file('skills/rtt/scripts/rtt.py')
# The flash provider and its runner, likewise once before the fork so every board shares them;
# refused here, before any board, when agentrc lacks a file the provider loads or launches.
hil_util.provider()
hil_util.openocd_esp()

# A board process inherits this module's state (the provider, the loaded scripts) only under
# fork, so pin it against an interpreter default change.

_mp = multiprocessing.get_context('fork')
import string

# Enumeration wait budget: first attempt ENUM_TIMEOUT, retries the shorter
# ENUM_TIMEOUT_RETRY -- a device that will enumerate shows up within seconds, so a failing
# test costs ~3-5x a passing one instead of 10-30x. Set per attempt by test_example(); a
# module global is safe because each board runs in its own process.
ENUM_TIMEOUT = 8
ENUM_TIMEOUT_RETRY = 4
# Board-as-host tests must outlast one usbh watchdog recovery: CFG_TUH_CONTROL_TIMEOUT_MS (5 s)
# + port re-reset + re-enumeration, on the first attempt and on a retry alike.
HOST_ENUM_TIMEOUT = 12
HOST_ENUM_TIMEOUT_RETRY = 8
_enum_timeout = ENUM_TIMEOUT


def enum_timeout() -> int:
    """Enumeration wait budget for the current test attempt."""
    return _enum_timeout


def wait_until(predicate, step: float = 1.0, timeout: float | None = None):
    """Poll predicate under the per-attempt enum budget. Deadline-based so a slow predicate
    body (subprocess, libmtp scan) counts against the budget. An explicit timeout overrides
    that budget. Returns the first truthy predicate value, or None on timeout."""
    deadline = time.monotonic() + (enum_timeout() if timeout is None else timeout)
    while True:
        r = predicate()
        if r:
            return r
        if time.monotonic() >= deadline:
            return None
        time.sleep(step)

STATUS_OK = "\033[32mOK\033[0m"
STATUS_FAILED = "\033[31mFailed\033[0m"
STATUS_SKIPPED = "\033[33mSkipped\033[0m"


class TestFail(AssertionError):
    """Fail a test but still surface a metric string in its report cell (e.g. usbtest's '❌ 29/30'
    instead of a bare ❌). The cell metric is icon-prefixed so render/tally treat it as a failure."""
    def __init__(self, msg: str, metric: str | None = None, parsed: bool = False):
        super().__init__(msg)
        self.metric = metric
        # parsed=True: a real per-case verdict, so a retry would only re-observe it
        # (test_example skips the rest). A failure to RUN the tool stays retryable.
        self.parsed = parsed


verbose = False
# Set when a HUNG usbtest case could not be recovered: the DUT's usbfs node still has a
# D-state holder, so every later flash on that board enumerates into it, blocks, survives
# SIGKILL and becomes another stray. run_boards gives each board its own process,
# so this global is board-scoped; test_board resets it anyway.
board_wedged = ''
board_pci = None  # this board's host controller, learned at its first battery; board-scoped too
board_pending = ''  # the last unproven cleanup cleanup_pending found under the board's task; board-scoped too
max_retry = 1   # mirrors argparse's -r default (see main); defined HERE too so
                # test_example is callable (and testable) without going through main()
PROFILE = os.environ.get('HIL_PROFILE') == '1'  # timestamped logs + flash timing + controller dump
test_only = []
board_test = {}
skip_flash = False
print_lock = None
PRINT_LOCK_WAIT_S = 5   # a board process SIGKILLed mid-line holds print_lock for good
shuffle_seed = None  # per-run seed for the per-board test-order shuffle (HIL_SHUFFLE_SEED to replay)
sysview_out = None  # --sysview-out; sysview_head/_commit: the checkout's full and short HEAD it records
sysview_head = sysview_commit = None
sysview_identity = None  # sysview_ci.checkout_identity, recorded for the PR comment's baseline
pool_deadline = None  # time.monotonic() the pool guard fires at: run_boards' and, inherited by fork, each board's
_current_fw = None  # firmware test_example resolved for the RUNNING test (set before each test fn)
_current_variant = None  # and its build variant


_INTERRUPTS = {signal.SIGINT, signal.SIGTERM}
_interrupted = False   # a board process's: its first interrupt was raised
PR_SET_PDEATHSIG = 1   # <linux/prctl.h>


class RunInterrupted(KeyboardInterrupt):
    """The run's SIGTERM, unwinding as a Ctrl-C does; `signum` is the signal."""

    def __init__(self, signum: int):
        super().__init__(signal.Signals(signum).name)
        self.signum = signum


def _interrupt_once(sig, frame):
    """A board process's SIGINT and SIGTERM: the first raises KeyboardInterrupt into its board
    task, so the task's interrupt path runs (the provider's listing, the verdict, the lock's
    release); a later one is the same interrupt arriving again (a terminal's group SIGINT, then
    the run's SIGTERM as it stops its boards, or the parent's death) and is not raised into that
    cleanup."""
    global _interrupted
    if _interrupted:
        return
    _interrupted = True
    raise KeyboardInterrupt(signal.Signals(sig).name)


def _die_with_parent() -> None:
    """Linux: SIGTERM this board process when the run that forked it dies (SIGKILLed), so it never
    goes on flashing and testing a board under its lock with no one to report it; a no-op where
    prctl is unavailable. A parent already gone by then is the same death."""
    try:
        prctl = ctypes.CDLL(None, use_errno=True).prctl
    except (OSError, AttributeError):
        return
    if prctl(PR_SET_PDEATHSIG, signal.SIGTERM, 0, 0, 0) != 0:
        return
    parent = multiprocessing.parent_process()
    if parent is not None and os.getppid() != parent.pid:
        os._exit(1)   # before its board: nothing touched yet


@contextmanager
def _sigterm_as_interrupt():
    """The run's own SIGTERM unwinds like a Ctrl-C: run_boards then stops its board processes,
    whose SIGTERM runs each board task's interrupt path, and main reports what finished. The
    default action would end this process alone and leave its boards running; a second SIGTERM
    is ignored so it cannot cut that unwinding short."""
    def terminated(sig, frame):
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        raise RunInterrupted(sig)
    previous = signal.signal(signal.SIGTERM, terminated)
    try:
        yield
    finally:
        signal.signal(signal.SIGTERM, previous)


@contextmanager
def _interrupts_blocked():
    """A board process forking: the run's signal waits until the process is in run_boards' `live`,
    so its stop reaches it, and the child gets it once its handlers are in (_board_process)."""
    previous = signal.pthread_sigmask(signal.SIG_BLOCK, _INTERRUPTS)
    try:
        yield
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, previous)


@contextmanager
def _interrupts_ignored():
    """Stopping the boards and writing what they left: a repeated Ctrl-C or SIGTERM must not cut it short."""
    previous = {sig: signal.signal(sig, signal.SIG_IGN) for sig in _INTERRUPTS}
    try:
        yield
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def log_line(msg: str) -> None:
    global print_lock
    if PROFILE:
        msg = f'{time.time():.3f} {msg}'
    out = sys.__stdout__ if sys.__stdout__ is not None else sys.stdout
    if print_lock is None:
        print(msg, file=out, flush=True)
    elif print_lock.acquire(timeout=PRINT_LOCK_WAIT_S):
        try:
            print(msg, file=out, flush=True)
        finally:
            print_lock.release()
    else:   # held past any line's write: its holder died with it, so this process logs unlocked from now on
        print_lock = None
        print(msg, file=out, flush=True)


def compact_output(raw: str) -> str:
    if not raw:
        return ''
    # Defense in depth (the emitter already suppresses them, see _ci_log_groups): markers
    # piped into this capture land mid-row, where GitHub renders them literally.
    lines = []
    for ln in raw.replace('\r', '\n').split('\n'):
        ln = hil_util.strip_workflow_markers(ln.strip()).strip()
        if ln:
            lines.append(ln)
    return ' | '.join(lines)

class FlasherCfg(TypedDict):
    name: str
    uid: str
    args: NotRequired[str]     # stlink entries carry no args
    vid_pid: NotRequired[str]  # openocd/pyocd probe filter, verbatim (e.g. "0x2e8a 0x000c")
    verify: NotRequired[bool]  # openocd read-back verify opt-out (WCH)


class AttachedDevCfg(TypedDict, total=False):
    vid_pid: str   # "vvvv:pppp"
    serial: str    # absent: no serial recorded, which the host examples print as "0"
    is_cdc: bool
    is_msc: bool
    block_count: int
    block_size: int


class TestsCfg(TypedDict, total=False):
    device: bool
    dual: bool
    host: bool
    only: list[str]
    skip: list[str]


class VariantCfg(TypedDict, total=False):
    name: str           # build dir (cmake-build-<name>) and HIL report row
    flags: str          # raw CFLAGS, e.g. "-DCFG_TUD_DWC2_DMA_ENABLE=1"
    defines: list[str]  # cmake -D defines, e.g. ["RHPORT_DEVICE=1"] (vs flags which are compiler-only)


class Board(TypedDict):
    name: str
    uid: str
    tests: TestsCfg
    probe: NotRequired[str]  # the board's debug probe serial, its key in agentrc's board registry
    flasher: NotRequired[FlasherCfg]  # an unregistered board's own; a probe's is agentrc's (hil_util.hil_boards)
    dev_attached: NotRequired[list[AttachedDevCfg]]  # wired to its USB host port: agentrc's, by probe, like flasher
    # every build knob lives here, including a board's always-on defines: a board that
    # needs one carries a single variant named after itself (metro_m4_express /
    # MAX3421_HOST=1), which is exactly what hil_report.board_variants() synthesises
    variant: NotRequired[list[VariantCfg]]
    logger: NotRequired[str]  # "rtt": console = the debug probe's RTT channel 0, not a VCOM (rtt skill)
    toolchain: NotRequired[str]  # CI build bucket override, e.g. "riscv-gcc" (consumed by .github/scripts/hil_ci_set_matrix.py)
    uart_uid: NotRequired[str]   # console bridge serial when the flasher probe has no CDC (e.g. J-Trace)
    uart_if: NotRequired[int]    # console interface of a multi-port bridge (ESP-Prog's UART is 1)


class HilConfig(TypedDict):
    boards: list[Board]

# Below the CI job ceilings so THIS guard fires first and still writes a report, well
# above a healthy fleet run (~14 min measured), and deliberately generous: firing early
# abandons boards that were still in flight (30 min fired on 5 of the last 8 HIL jobs),
# while firing late costs minutes on an already-wedged run. The drain keeps whatever had
# already finished either way.
POOL_TIMEOUT = hil_util.pos_int_env('HIL_POOL_TIMEOUT', 3600)


# The post-hang recovery reserve is PER BOARD: usbtest.recovery_reserve(). It only ELAPSES
# when cases actually time out; a healthy battery returns in ~200s and never touches it.

# How long usbtest.py may keep starting new cases (--budget). The outer run_cmd timeout is
# always this PLUS the overshoot PLUS the recovery reserve when one can run, never a
# separate literal, or lowering one eats the room the other needs. 0 is refused (usbtest.py
# reads it as "no limit"); the margin over a healthy battery (~200s) keeps contention from
# becoming BUDGET entries.
USBTEST_BATTERY_BUDGET = hil_util.pos_int_env('HIL_USBTEST_BATTERY_BUDGET', 260)

# The battery checks its budget BEFORE dispatching a case, so it can overshoot by one
# already-started case. Our outer kill must sit ABOVE that or we SIGKILL the battery just
# as it goes to print its JSON, turning ~29 real per-case verdicts into "usbtest did not
# run" and re-paying the whole battery on retry.
# Worst case, from usbtest.py: --timeout 60 (the case) + 5s post-SIGKILL reap +
# dmesg_tail(), bounded by HELPER_TIMEOUT=30 and run on BOTH the FAIL and HUNG timeout
# paths = 95s. 120 leaves a margin. Re-derive it if any of those three moves -- dmesg_tail
# is the one easily missed, and without it the estimate lands 20s short.
USBTEST_OVERSHOOT = 120
# Named, not a literal, so the unit tests can zero it: every test that drives
# test_device_usbtest against a fake rig otherwise pays a real 3s (ten of them, 30s a run).
USBTEST_SETTLE = 3
# a battery that never ran: no count, which would claim a battery size it never learned (tier 1 runs 22 cases)
USBTEST_NOT_RUN = f'{hil_report.REPORT_CELL["fail"]} not run'
SERIAL_READ_TIMEOUT = hil_util.pos_float_env('HIL_SERIAL_READ_TIMEOUT', 5)
SERIAL_WRITE_TIMEOUT = hil_util.pos_float_env('HIL_SERIAL_WRITE_TIMEOUT', 10)


MSC_README_TXT = \
b"This is tinyusb's MassStorage Class demo.\r\n\r\n\
If you find any bugs or get any questions, feel free to file an\r\n\
issue at github.com/hathach/tinyusb"

def get_disk_dev(id, vendor_str, lun):
    return f'/dev/disk/by-id/usb-{vendor_str}_Mass_Storage_{id}-0:{lun}'


def get_hid_dev(id, vendor_str, product_str, event):
    return f'/dev/input/by-id/usb-{vendor_str}_{product_str}_{id}-{event}'


def get_alsa_capture_dev(id):
    pattern = f'/dev/snd/by-id/usb-*_{id}-*'
    for dev in glob.glob(pattern):
        try:
            link = os.path.basename(os.path.realpath(dev))
        except OSError:
            continue
        m = re.match(r'controlC(\d+)', link)
        if m:
            return f'hw:{m.group(1)},0'
    return None


def get_midi_dev(id):
    """The card's midiC<N>D0 from its by-id link to controlC<N>; a link a re-enumeration dropped is skipped."""
    for dev in glob.glob(f'/dev/snd/by-id/usb-*_{id}-*'):
        try:
            m = re.fullmatch(r'controlC(\d+)', os.path.basename(os.readlink(dev)))
        except OSError:
            continue
        if m and os.path.exists(path := f'/dev/snd/midiC{m.group(1)}D0'):
            return path
    return None


def open_serial_dev(port: str):
    deadline = time.monotonic() + enum_timeout()
    ser = None
    while time.monotonic() < deadline:
        if os.path.exists(port):
            try:
                # write_timeout: see serial_write_all
                ser = serial.Serial(port, baudrate=115200, timeout=SERIAL_READ_TIMEOUT,
                                    write_timeout=SERIAL_WRITE_TIMEOUT)
                break
            except serial.SerialException:
                print(f'serial {port} not ready {deadline - time.monotonic():.1f} sec')
        time.sleep(0.1)

    assert ser is not None, f'Cannot open port {port}' if os.path.exists(port) else f'Port {port} not existed'
    return ser


def open_board_console(board: Board):
    """The board's log console: its probe's VCOM, or RTT when the probe has none.

    Both ends expose the same read/in_waiting/write/close surface, so the tests read one
    the same way they read the other."""
    if board.get('logger') == 'rtt':
        # JlinkRtt speaks JLinkExe only; an openocd/stlink flasher would yield
        # `-device ''` and fail 15 s later with a misleading port error. The OpenOCD
        # RTT route is validated manually on native probes but has no harness backend
        # yet (rtt skill) — and never point it at ea4088's LPC-Link2
        # (measured: knocks that probe off USB; other J-Link-OB probes untested)
        assert board['flasher']['name'].lower() == 'jlink', \
            f'{board["name"]}: "logger": "rtt" needs a jlink flasher, not {board["flasher"]["name"]}'
        return rtt.JlinkRtt(board)
    ser = open_serial_dev(hil_util.get_serial_dev(board.get('uart_uid') or board['flasher']["uid"], None, None,
                                                  board.get('uart_if')))
    ser.timeout = 0.1
    return ser


def open_console_reset(board: Board):
    """Open the board's console and reset it, ordered so the boot output survives.

    The RTT console owns the probe, so the reset has to happen BEFORE it opens and the
    ring keeps the boot burst for it; a VCOM survives the reset, so resetting after open
    is what catches the banner. Both orders are needed because the lines the host tests
    match on (mount messages, enumeration) print exactly once per boot.
    """
    flasher = board['flasher']

    def _reset():
        reset_fn = hil_flash.reset_primitive(flasher['name'])
        if reset_fn:
            assert reset_fn(board).returncode == 0, 'Failed to reset device'

    if board.get('logger') == 'rtt':
        _reset()
        return open_board_console(board)
    ser = open_board_console(board)
    _reset()
    return ser


def serial_write_all(ser: serial.Serial, data: bytes):
    # write_timeout is a deadline for the whole call. A timeout means the device stopped
    # draining, and it is fatal: pyserial loses the partial-write count on raise, so
    # retrying would duplicate bytes on the wire.
    try:
        ser.write(data)
    except serial.SerialTimeoutException:
        raise AssertionError(f'Serial write timeout after {SERIAL_WRITE_TIMEOUT:.1f}s')
    except rtt.RttError as e:
        # the RTT console's failure contract (stall/closed/peer death): same
        # drain-stopped meaning as the serial timeout -- a test failure, not a harness
        # crash. Deliberately NOT bare RuntimeError: NotImplementedError and CPython's
        # own 'dictionary changed size during iteration' are RuntimeErrors too, and a
        # harness bug must not be reported as this board misbehaving.
        raise AssertionError(f'Console write failed: {e}')


# J-Link Commander's telnet greeting: never target output (defined with the console
# in agentrc's rtt.py)
RTT_BANNER_RE = rtt.RTT_BANNER_RE

LP_OPEN_TIMEOUT = 5   # bound on opening the printer lp node; see test_device_printer_to_cdc
# Runs under hil_util.run_alongside as `python3 -c`. Inline rather than a file so hil_remote.py's
# staging list does not need another entry to keep the rig working.
LP_READER = (
    'import os, sys\n'
    'fd = os.open(sys.argv[1], os.O_RDONLY)\n'
    # readiness marker: the parent must not send a byte before the node is open, or the
    # bytes are lost. A blind sleep raced CPython start-up on a loaded rig.
    'open(sys.argv[3], "w").close()\n'
    'want = int(sys.argv[2])\n'
    'buf = b""\n'
    'while len(buf) < want:\n'
    '    chunk = os.read(fd, min(64, want - len(buf)))\n'
    '    if not chunk:\n'
    '        break\n'
    '    buf += chunk\n'
    'sys.stdout.buffer.write(buf)\n'
)
# Runs under hil_util.run_cmd as `python3 -c`, argv so the body needs no shell quoting.
# A PROCESS, not a thread, and not optional: cython-hidapi wraps hid_enumerate in
# `with nogil` but calls hid_open and hid_close BARE (hidapi 0.15.0 hid.pyx), so those hold
# the GIL for their whole blocking call. A daemon thread cannot bound that -- the waiter
# parks off-GIL but must reacquire the GIL to return, which the stuck thread never yields
# -- so an in-process bound is inert exactly where it is needed, and the whole worker
# freezes rather than just the call. killpg reaches a child regardless.
#
# What blocks: hidapi's hidraw backend reads `manufacturer` and `product` via udev for each
# device that reaches create_device_info_for_device, via copy_udev_string(usb_dev,
# "manufacturer"/"product") -- both usb_string_attr, served under the device lock a wedged
# usbfs ioctl holds (v6.12.96 sysfs.c:141-143).
#
# Passing BOTH ids is what keeps a wedged peer out of that path, and it does more than skip
# non-matches: hidapi only runs the cheap pre-check `if (vendor_id != 0 || product_id != 0)`
# (0.15.0 linux/hid.c:962), so an unfiltered walk sends EVERY device straight to the locked
# reads. The pre-check itself is free -- parse_hid_vid_pid_from_sysfs parses
# <sysfs_path>/device/uevent (:532) -- and both `continue`s precede
# create_device_info_for_device (:966-970 before :976). Six examples in this tree expose a
# HID interface under VID cafe, so a VID-only walk would stall on any of them wedged on a
# peer. hid_open passes the same ids through to hid_enumerate internally (:1030), so the
# filter narrows that walk too -- but a peer running THIS example still matches both ids,
# which is why the child process, not the filter, is what bounds this.
HID_ECHO = r"""
import hid, random, sys, time

uid, budget, want_pid = sys.argv[1], float(sys.argv[2]), int(sys.argv[3], 16)
deadline = time.monotonic() + budget

dev = None
while dev is None:
    for d in hid.enumerate(0xCafe, want_pid):
        if d["serial_number"] == uid:
            dev = d
            break
    if dev is not None or time.monotonic() >= deadline:
        break
    time.sleep(1)
if dev is None:
    sys.exit(f"HID device not found for {uid}")

h = hid.device()
h.open(dev["vendor_id"], dev["product_id"], uid)
try:
    for size in (8, 32, 63):
        # Report ID (0) + payload, padded to 64 bytes
        payload = bytes(random.randint(1, 255) for _ in range(size))
        h.write(bytes([0]) + payload + bytes(64 - size))
        echo = h.read(64, 2000)
        if not echo or len(echo) < size:
            sys.exit(f"HID echo timeout or short read ({size} bytes)")
        if bytes(echo[:size]) != payload:
            sys.exit(f"HID echo wrong data ({size} bytes): "
                     f"sent {payload.hex()} received {bytes(echo[:size]).hex()}")
finally:
    h.close()
"""
# The write half, same shape and same reason: usblp_open() ignores O_NONBLOCK and stalls in
# usb_autopm_get_interface() on a wedged device, holding the driver-global usblp_mutex. A
# blocked THREAD cannot be abandoned without keeping the fd, and usblp allows a single opener
# (v6.12.96 usblp.c), so the next open of this node returns -EBUSY for the life of the worker.
# A killed process takes its fd with it. O_NONBLOCK is kept because usblp DOES honour it on
# write, which is what the select()/partial-write loop below relies on.
LP_WRITER = (
    'import os, random, select, sys\n'
    'lp, payload_path, ready = sys.argv[1], sys.argv[2], sys.argv[3]\n'
    'data = open(payload_path, "rb").read()\n'
    'fd = os.open(lp, os.O_WRONLY | os.O_NONBLOCK)\n'
    # readiness marker, as in LP_READER: the parent must not read CDC before the node is open
    'open(ready, "w").close()\n'
    'off = 0\n'
    'while off < len(data):\n'
    '    n = min(random.randint(1, 64), len(data) - off)\n'
    '    buf, w = data[off:off + n], 0\n'
    '    while w < len(buf):\n'
    '        _, wr, _ = select.select([], [fd], [], 5.0)\n'
    '        if not wr:\n'
    '            sys.exit("printer write timeout (firmware not draining OUT endpoint)")\n'
    '        w += os.write(fd, buf[w:])\n'
    '    off += n\n'
)
DISK_READ_TIMEOUT = 30  # an 8 KB read is <1 s; bounds a D-state hang on a wedged device
DISK_SECTOR, DISK_SECTORS = 512, 16   # the disks of device/cdc_msc and device/msc_dual_lun


def fat12_file(image: bytes, fname: str) -> bytes:
    """A root-directory file of at most one cluster, the examples' README. ValueError on any other image: the firmware
    serves every byte, so nothing here follows a chain or reads past the image."""
    if len(image) != DISK_SECTOR * DISK_SECTORS or image[510:512] != b'\x55\xaa':
        raise ValueError(f'{len(image)} bytes that are no disk of the MSC examples')
    sector, per_cluster, reserved, fats, root_entries = struct.unpack_from('<HBHBH', image, 11)
    fat_sectors, = struct.unpack_from('<H', image, 22)
    root = (reserved + fats * fat_sectors) * DISK_SECTOR
    data = root + root_entries * 32
    if (sector, per_cluster) != (DISK_SECTOR, 1) or data > len(image):
        raise ValueError('its layout is not that of the MSC examples')
    stem, ext = fname.split('.')
    name = f'{stem:8}{ext:3}'.encode()
    for at in range(root, data, 32):
        if image[at] == 0:   # ends the directory, where a deleted entry (0xE5) does not
            break
        entry_name, attr, cluster, size = struct.unpack_from('<11sB14xHI', image, at)
        if entry_name == name and not attr & 0x18:   # not a volume label, long-name entry or directory
            start = data + (cluster - 2) * DISK_SECTOR
            if size > DISK_SECTOR or not data <= start <= len(image) - DISK_SECTOR:
                raise ValueError(f'{fname} is outside the disk or over one cluster')
            return image[start:start + size]
    raise ValueError(f'no {fname}')


def read_disk_file(uid: str, lun: int, fname: str) -> bytes:
    # Reads a file from an unmounted FAT volume. Parsed here, not by mtools: a fork's firmware
    # serves the disk, and mtools 4.0.48 writes outside its buffer on a crafted one
    # (CVE-2026-118384). run_cmd everywhere in this
    # file rather than subprocess.run/check_output: its post-timeout reap is an unbounded
    # communicate() with no killpg (CPython 3.13.5 subprocess.py:558-565 -- kill(), then
    # communicate() with NO timeout), which never returns on a device wedged in D state,
    # where the kill is queued and never delivered. binary
    # keeps the bytes exact, split_stderr keeps dd's errors out of them.
    dev = get_disk_dev(uid, 'TinyUSB', lun)
    last_err = None

    def try_read():
        nonlocal last_err
        if not os.path.exists(dev):
            return None
        r = hil_util.run_cmd(['dd', f'if={dev}', f'bs={DISK_SECTOR}', f'count={DISK_SECTORS}', 'iflag=fullblock',
                              'status=none'], timeout=DISK_READ_TIMEOUT, binary=True, split_stderr=True,
                             quiet=True)
        if r.returncode == 124:
            raise AssertionError(f'Cannot read file {fname} from {dev}: no answer in {DISK_READ_TIMEOUT}s')
        if r.returncode:
            last_err = (r.stderr or b'').decode(errors='replace').strip() or f'dd rc {r.returncode}'
            return None
        try:
            data = fat12_file(r.stdout, fname)
        except ValueError as e:
            # retried: right after a flash the node can still be the previous example's disk
            last_err = str(e)
            return None
        if not data:
            raise AssertionError(f'Cannot read file {fname} from {dev}: it is empty')
        return data

    data = wait_until(try_read)
    if data is None:
        raise AssertionError(f'Cannot read file {fname} from {dev}: {last_err}' if last_err
                             else f'Storage {dev} not existed')
    return data


# ~5 KB of transfers plus libmtp setup takes seconds, not minutes; a larger value makes a
# wedged MTP board cost that much on every retry, all charged to the pool guard.
MTP_SESSION_MARGIN = 30  # transfer budget after enumeration; past it the session is killed
# the usbtmc cases take ~7 s at full speed (stm32l412nucleo); past this after enumeration the session is killed
USBTMC_SESSION_MARGIN = 30
SESSION_SCRIPTS = ('mtp_test.py', 'usbtmc_test.py')   # _run_session's children, run with the board's --uid
# room past the child's OWN enumeration budget for the echo exchange (3 x write + a 2000ms
# hidapi read) and interpreter start-up, so the outer kill only fires on a real stall
HID_ECHO_MARGIN = 30
# hid_generic_inout's own idProduct. Pinned against the example's descriptor by
# HidEchoRunsInAChild.test_the_pid_matches_the_example, because a silent drift here would
# widen the walk back to every cafe: HID device without failing anything.
HID_INOUT_PID = 0x4012


def get_printer_dev(id: str, vendor_str, product_str, ifnum: int):
    """Find /dev/usb/lpX by matching USB serial, vendor, product, and interface number via sysfs"""
    vendor_str = vendor_str.replace(' ', '_') if vendor_str else ''
    product_str = product_str.replace(' ', '_') if product_str else ''
    for lp in glob.glob('/sys/class/usbmisc/lp*'):
        try:
            sn = usb_observe.read_sysfs(f'{lp}/device/../serial')
            if sn is None:
                continue
            if sn == id:
                return f'/dev/usb/{os.path.basename(lp)}'
        except OSError:   # read_sysfs swallows its own OSError/ValueError; glob can race
            pass
    return None


def open_printer_dev(id: str, vendor_str, product_str, ifnum: int) -> str:
    """Wait for printer device to enumerate and return its path"""
    def try_find():
        lp_dev = get_printer_dev(id, vendor_str, product_str, ifnum)
        return lp_dev if lp_dev and os.path.exists(lp_dev) else None

    lp_dev = wait_until(try_find)
    assert lp_dev, f'Printer device not found for {id} if{ifnum:02d}'
    return lp_dev


# -------------------------------------------------------------
# Tests: dual
# -------------------------------------------------------------
MOUNT_NOTICE_RE = re.compile(r'(?:un)?mounted device \d+\r?\n')
# the serial is the rest of the line: \w+ would cut 'AB-1' to 'AB' and pass a board declaring 'AB'
DEV_INFO_RE = re.compile(r'ID ([0-9a-fA-F]+):([0-9a-fA-F]+) SN (.+)$')


def parse_dev_info_records(text: str) -> list[tuple[str, str]]:
    """(line, 'vid_pid_serial') for each terminated 'ID vid:pid SN serial' line of host_info_to_device_cdc.
    tuh_mount_cb can print between 'SN ' and the serial (#4374), so complete mount notices are dropped
    first; an unterminated tail may hold a notice or serial still in flight and is left for the next read."""
    text = MOUNT_NOTICE_RE.sub('', text)
    records = []
    for line in text[:text.rfind('\n') + 1].splitlines():
        m = DEV_INFO_RE.search(line)
        if m:
            records.append((line, f'{m.group(1)}_{m.group(2)}_{m.group(3)}'))
    return records


def declared_devs(board) -> list:
    """The board's attached devices as the host examples print them: VID_PID_SERIAL, "0" for no serial."""
    assert board.get('dev_attached'), "no dev_attached for this board (agentrc's board registry, by its probe)"
    return [f'{d["vid_pid"].replace(":", "_")}_{d.get("serial", "0")}' for d in board['dev_attached']]


def test_dual_host_info_to_device_cdc(board):
    uid = board['uid']
    declared = declared_devs(board)
    port = hil_util.get_serial_dev(uid, 'TinyUSB', "TinyUSB_Device", 0)
    ser = open_serial_dev(port)
    try:
        ser.timeout = 0.1
        data = b''
        records = []
        deadline = time.monotonic() + enum_timeout()
        while time.monotonic() < deadline:
            new_data = ser.read(ser.in_waiting or 1)
            if new_data:
                data += new_data
            records = parse_dev_info_records(data.decode('utf-8', errors='ignore'))
            if set(declared).issubset({dev for _, dev in records}):
                break
            time.sleep(0.1)
    finally:
        ser.close()

    if len(data) == 0:
        assert False, 'No data from device'

    enum_dev_sn = []
    for l, dev in records:
        print(f'\r\n  {l} ', end='')
        enum_dev_sn.append(dev)

    if set(declared) != set(enum_dev_sn):
        failed_msg = f'Expected {declared}, Enumerated {enum_dev_sn}'
        print('\n'.join(data.decode('utf-8', errors='ignore').splitlines()))
        assert False, failed_msg
    return 0


# -------------------------------------------------------------
# Tests: host
# -------------------------------------------------------------
def test_host_device_info(board):
    declared = declared_devs(board)

    ser = open_console_reset(board)
    try:
        data = b''
        records = []
        deadline = time.monotonic() + enum_timeout()
        while time.monotonic() < deadline:
            # infra death is not a board failure: without this a dead JLinkExe/probe
            # would burn the whole timeout and report as 'No data from device'
            assert not getattr(ser, 'eof', False), \
                'RTT console died (its server exited or the probe dropped off USB)'
            new_data = ser.read(ser.in_waiting or 1)
            if new_data:
                data += new_data
            records = parse_dev_info_records(data.decode('utf-8', errors='ignore'))
            if set(declared).issubset({dev for _, dev in records}):
                break
            time.sleep(0.1)
    finally:
        ser.close()

    lines = data.decode('utf-8', errors='ignore').splitlines()
    if board.get('logger') == 'rtt':
        # JLinkExe's telnet banner is delivered at connect, whether or not it ever
        # finds the control block, so len(data) alone cannot tell "board said nothing"
        # from "console never attached to the ring" -- drop the banner first
        target_lines = rtt.strip_banner(data).splitlines()
        assert target_lines, ('No data from device: the RTT console attached but the target '
                              'produced nothing -- firmware built without LOGGER=rtt, or SWD lost')
    elif len(data) == 0:
        assert False, 'No data from device'

    enum_dev_sn = []
    for l, dev in records:
        print(f'\r\n  {l} ', end='')
        enum_dev_sn.append(dev)

    if set(declared) != set(enum_dev_sn):
        failed_msg = f'Expected {declared}, Enumerated {enum_dev_sn}'
        print('\n'.join(lines))
        assert False, failed_msg
    return 0


# msc_app.c's capacity line, terminated: a line still arriving may hold a truncated count. ESP-IDF's
# console turns the example's "\r\n" into "\r\r\n".
DISK_SIZE_RE = re.compile(r'Disk Size:\s+(\d+)\s+(\d+)-byte blocks: \d+ MB\r*\n')
DISK_SIZE_RE_B = re.compile(DISK_SIZE_RE.pattern.encode())  # the wait loops' raw buffer, undecoded


def check_msc_info(text, msc_devs):
    """Print MSC info and verify every reported block_count/block_size pair against a declared device;
    a field a device does not declare matches any value."""
    disks = [(int(c), int(s)) for c, s in DISK_SIZE_RE.findall(text)]
    assert disks, 'MSC Disk Size not reported as a complete "Disk Size: N S-byte blocks" line'
    inquiry = ''
    for l in text.splitlines():
        if re.match(r'^[A-Za-z].*\s+(rev\s+|[0-9])', l) and 'Disk Size' not in l:
            inquiry = l.strip()
    print(f'\r\n  {inquiry} Disk Size: {disks[0][0]} {disks[0][1]}-byte blocks ', end='')
    declared = [(d.get('block_count'), d.get('block_size')) for d in msc_devs]
    for count, size in disks:
        assert any(c in (None, count) and s in (None, size) for c, s in declared), (
            f'MSC capacity mismatch: reported {count} {size}-byte blocks, declared (count, size) {declared}')


# Boards whose host controller driver cannot abort a transfer: hcd_edpt_abort_xfer() always returns false
NO_ABORT_BOARDS = {
    'ea4088_quickstart': 'ohci.c',
    'frdm_k64f': 'hcd_ci_fs.c',
}
ABORT_TEST_TIME = 60   # s, host/abort_test: up to 25 s for the drive, 7 s for a second device, then the phases
ABORT_VERDICT_RE = re.compile(rb'ABORT_TEST (?:PASS|FAIL[^\r\n]*)\r*\n')
ABORT_COUNT_RE = re.compile(r'(idle|active|split): (\d+) of (\d+) aborted')


def run_abort_test(ser) -> tuple:
    """(report, all output) of host/abort_test. The firmware echoes the token typed here as "run <token>": only what
    follows is this boot's, whatever the console still holds of an earlier one."""
    token = os.urandom(4).hex().encode()
    data = started = report = b''
    type_at = time.monotonic()
    deadline = type_at + enum_timeout() + ABORT_TEST_TIME
    while time.monotonic() < deadline and not ABORT_VERDICT_RE.search(report):
        assert not getattr(ser, 'eof', False), 'RTT console died (its server exited or the probe dropped off USB)'
        if not started and time.monotonic() >= type_at:   # again: the board may not have been listening yet
            serial_write_all(ser, token + b'\n')
            type_at = time.monotonic() + 0.5
        data += ser.read(ser.in_waiting or 1)
        _, started, report = data.partition(b'run ' + token)
    return report, data


def check_abort_report(text, can_abort):
    """Verify the firmware's verdict and the number of aborts the driver carried out; return the counts to print."""
    assert not re.search(r'starts in \d+ s|^run ', text, re.M), 'abort_test: the board restarted during the test'
    verdict = re.search(r'ABORT_TEST (PASS|FAIL.*)', text)
    assert verdict, 'abort_test gave no verdict'
    assert verdict.group(1) == 'PASS', f'abort_test: {verdict.group(1).strip()}'
    counts = {phase: (int(done), int(rounds)) for phase, done, rounds in ABORT_COUNT_RE.findall(text)}
    split_not_run = 'split: not run' in text   # a full-speed hub or host: the roster does not say which
    assert {'idle', 'active'} <= counts.keys() and ('split' in counts) != split_not_run, \
        f'abort_test: phase missing in {counts}'
    for phase, (done, rounds) in counts.items():
        if not can_abort:
            assert done == 0, f'{phase}: {done} aborts by a driver listed in NO_ABORT_BOARDS'
        elif phase != 'active':   # there the read can complete before each abort: nrf54lm20dk in slave mode
            assert done == rounds, f'{phase}: only {done} of {rounds} aborted'
    return ', '.join([f'{phase} {done}/{rounds}' for phase, (done, rounds) in counts.items()]
                     + ['split: not run'] * split_not_run)


def test_host_abort_test(board):
    if not any(d.get('is_msc') for d in board.get('dev_attached', [])):
        return 'skipped'

    ser = open_console_reset(board)
    try:
        report, data = run_abort_test(ser)
    finally:
        ser.close()

    text = report.decode('utf-8', errors='ignore')
    try:
        assert text, 'abort_test did not echo the token typed on its console'
        print(f'\r\n  {check_abort_report(text, board["name"] not in NO_ABORT_BOARDS)} ', end='')
    except AssertionError:
        print(data.decode('utf-8', errors='ignore'))
        raise


def test_host_cdc_msc_hid(board):
    dev_attached = board.get('dev_attached', [])
    cdc_devs = [d for d in dev_attached if d.get('is_cdc')]
    msc_devs = [d for d in dev_attached if d.get('is_msc')]
    if not cdc_devs and not msc_devs:
        return 'skipped'

    # console + reset, in the order this board's console needs
    ser = open_console_reset(board)
    try:

        data = b''
        deadline = time.monotonic() + enum_timeout()
        wait_cdc = len(cdc_devs) > 0
        wait_msc = len(msc_devs) > 0
        while time.monotonic() < deadline:
            # infra death is not a board failure: without this a dead JLinkExe/probe
            # would burn the whole timeout and report as a mount failure
            assert not getattr(ser, 'eof', False), \
                'RTT console died (its server exited or the probe dropped off USB)'
            new_data = ser.read(ser.in_waiting or 1)
            if new_data:
                data += new_data
                cdc_ok = (not wait_cdc) or (b'CDC Interface is mounted' in data)
                msc_ok = (not wait_msc) or DISK_SIZE_RE_B.search(data)
                if cdc_ok and msc_ok:
                    break
            time.sleep(0.1)

        vid_pid_name = {
            '0403:6001': 'FTDI', '0403:6010': 'FTDI', '0403:6011': 'FTDI', '0403:6014': 'FTDI',
            '10c4:ea60': 'CP210x', '10c4:ea70': 'CP210x',
            '067b:2303': 'PL2303', '067b:23a3': 'PL2303',
            '1a86:7523': 'CH340', '1a86:7522': 'CH340',
            '1a86:55d3': 'CH9102', '1a86:55d4': 'CH9102',
        }

        text = data.decode('utf-8', errors='ignore')
        lines = text.splitlines()

        if cdc_devs:
            assert b'CDC Interface is mounted' in data, 'CDC device not mounted on host'
            dev = cdc_devs[0]
            chip_name = vid_pid_name.get(dev['vid_pid'], dev['vid_pid'])
            for l in lines:
                if 'CDC Interface is mounted' in l:
                    print(f'\r\n  {chip_name}: {l} ', end='')

        if msc_devs:
            assert b'MassStorage device is mounted' in data, 'MSC device not mounted on host'
            check_msc_info(text, msc_devs)

        # CDC echo test via flasher serial
        if not cdc_devs:
            return

        time.sleep(2)
        ser.read(ser.in_waiting)
        ser.reset_input_buffer()

        def rand_ascii(length):
            return "".join(random.choices(string.ascii_letters + string.digits, k=length)).encode("ascii")

        packet_size = 64

        echo_len = 1024
        echo_data = rand_ascii(echo_len)
        ser.reset_input_buffer()
        offset = 0
        while offset < echo_len:
            chunk_size = min(random.randint(1, packet_size), echo_len - offset)
            serial_write_all(ser, echo_data[offset:offset + chunk_size])
            echo = b''
            t_end = time.monotonic() + 1.0
            while time.monotonic() < t_end and len(echo) < chunk_size:
                rd = ser.read(chunk_size - len(echo))
                if rd:
                    echo += rd
            expected = echo_data[offset:offset + chunk_size]
            assert echo == expected, (f'CDC echo mismatch at offset {offset} ({chunk_size} bytes):\n'
                                      f'  expected: {expected}\n  received: {echo}')
            offset += chunk_size

    finally:
        ser.close()


def test_host_cdc_msc_hid_freertos(board):
    return test_host_cdc_msc_hid(board)


def parse_dd_report(text):
    """(line, speed, sectors) of the msc_file_explorer `dd` report: its first KB/s line, the read speed for the
    report cell and the sector count the firmware parsed from the typed command, each None when absent."""
    n = re.search(r'dd: reading (\d+) sectors', text)
    sectors = int(n.group(1)) if n else None
    for line in text.splitlines():
        if 'KB/s' in line:
            m = re.search(r'([\d.]+)\s*([KMG]B/s)', line)
            return line.strip(), f'{m.group(1)} {m.group(2)}' if m else None, sectors
    return None, None, sectors


def check_dd_report(speed, sectors):
    assert speed is not None, 'MSC read produced no speed report (dd stalled or failed)'
    # fewer sectors means the console lost a typed digit of "dd 1024"
    assert sectors == 1024, f'MSC dd read {sectors} sectors, expected 1024'


def msc_explorer_boot(data: bytes, rebooted: bool) -> bytes:
    """Console output of the current boot: since the last msc_file_explorer banner (b'' before one) when the test
    reset the board, else all of it, the flash's boot being the only one and its banner maybe missed.

    A boot before the console opened (the flash's) can still deliver its mount lines: typing on them lands in the
    current boot's blocking f_mount(), and a console without an RX buffer (mimxrt1064_evk's polled LPUART) drops it.
    """
    if not rebooted:
        return data
    i = data.rfind(b'MassStorage Explorer')
    return data[i:] if i >= 0 else b''


def test_host_msc_file_explorer(board):
    msc_devs = [d for d in board.get('dev_attached', []) if d.get('is_msc')]
    if not msc_devs:
        return 'skipped'

    # console + reset, in the order this board's console needs
    ser = open_console_reset(board)
    try:

        rebooted = hil_flash.reset_primitive(board['flasher']['name']) is not None
        data = b''
        boot = b''
        deadline = time.monotonic() + enum_timeout()
        while time.monotonic() < deadline:
            # infra death is not a board failure: without this a dead JLinkExe/probe
            # would burn the whole timeout and report as a mount failure
            assert not getattr(ser, 'eof', False), \
                'RTT console died (its server exited or the probe dropped off USB)'
            new_data = ser.read(ser.in_waiting or 1)
            if new_data:
                data += new_data
                boot = msc_explorer_boot(data, rebooted)
                if DISK_SIZE_RE_B.search(boot):
                    break
            time.sleep(0.1)
        check_msc_info(boot.decode('utf-8', errors='ignore'), msc_devs)

        # Send "cat README.TXT" and check response (optional — file may not exist on all drives)
        time.sleep(1)
        ser.reset_input_buffer()
        for ch in 'cat README.TXT\r':
            serial_write_all(ser, ch.encode())
            time.sleep(0.002)

        resp = b''
        t = 10.0
        while t > 0:
            rd = ser.read(max(1, ser.in_waiting))
            if rd:
                resp += rd
            if b'>' in resp and resp.rstrip().endswith(b'>'):
                break
            time.sleep(0.05)
            t -= 0.05

        resp_text = resp.decode('utf-8', errors='ignore')
        if MSC_README_TXT.decode() in resp_text:
            print('README.TXT matched ', end='')

        time.sleep(0.5)
        ser.reset_input_buffer()
        for ch in 'dd 1024\r':
            serial_write_all(ser, ch.encode())
            time.sleep(0.002)

        resp = b''
        t = 30.0
        while t > 0:
            rd = ser.read(max(1, ser.in_waiting))
            if rd:
                resp += rd
            if b'KB/s' in resp and b'>' in resp:
                break
            time.sleep(0.05)
            t -= 0.05

        line, speed, dd_sectors = parse_dd_report(resp.decode('utf-8', errors='ignore'))
        if line:
            print(f'{line} ', end='')

    finally:
        ser.close()

    check_dd_report(speed, dd_sectors)
    return speed


def test_host_msc_file_explorer_freertos(board):
    return test_host_msc_file_explorer(board)


# -------------------------------------------------------------
# Tests: device
# -------------------------------------------------------------
def test_device_board_test(board):
    pass


def test_device_cdc_dual_ports(board):
    uid = board['uid']
    port = [
        hil_util.get_serial_dev(uid, 'TinyUSB', "TinyUSB_Device", 0),
        hil_util.get_serial_dev(uid, 'TinyUSB', "TinyUSB_Device", 2)
    ]
    ser = [open_serial_dev(p) for p in port]

    def rand_ascii(length):
        return "".join(random.choices(string.ascii_letters + string.digits, k=length)).encode("ascii")

    sizes = [32, 64, 128, 256, 512, random.randint(2000, 5000)]

    def write_and_check(writer, payload : bytes):
        payload_len = len(payload)
        for s in ser:
            s.reset_input_buffer()
        rd0 = b''
        rd1 = b''
        offset = 0
        # Write in chunks of random 1-64 bytes (device has 64-byte buffer)
        while offset < payload_len:
            chunk_size = min(random.randint(1, 64), payload_len - offset)
            serial_write_all(ser[writer], payload[offset:offset + chunk_size])
            rd0 += ser[0].read(chunk_size)
            rd1 += ser[1].read(chunk_size)
            offset += chunk_size
        assert rd0 == payload.lower(), f'Port0 wrong data ({payload_len}): expected {payload.lower()}... was {rd0}'
        assert rd1 == payload.upper(), f'Port1 wrong data ({payload_len}): expected {payload.upper()}... was {rd1}'

    for size in sizes:
        payload0 = rand_ascii(size)
        write_and_check(0, payload0)

        payload1 = rand_ascii(size)
        write_and_check(1, payload1)
    ser[0].close()
    ser[1].close()


def test_device_cdc_msc(board):
    uid = board['uid']
    # CDC Echo test
    port = hil_util.get_serial_dev(uid, 'TinyUSB', "TinyUSB_Device", 0)
    ser = open_serial_dev(port)

    def rand_ascii(length):
        return "".join(random.choices(string.ascii_letters + string.digits, k=length)).encode("ascii")

    sizes = [32, 64, 128, 256, 512, random.randint(2000, 5000)]
    for size in sizes:
        test_str = rand_ascii(size)
        rd_str = b''
        offset = 0
        # Write in chunks of random 1-64 bytes (device has 64-byte buffer)
        while offset < size:
            chunk_size = min(random.randint(1, 64), size - offset)
            serial_write_all(ser, test_str[offset:offset + chunk_size])
            rd_str += ser.read(chunk_size)
            offset += chunk_size
        assert rd_str == test_str, f'CDC wrong data ({size} bytes):\n  expected: {test_str}\n  received: {rd_str}'
    ser.close()

    # MSC Block test
    data = read_disk_file(uid, 0, 'README.TXT')
    assert data == MSC_README_TXT, f'MSC wrong data in README.TXT\n expected: {MSC_README_TXT}\n received: {data}'


def test_device_cdc_msc_freertos(board):
    test_device_cdc_msc(board)


def link_is_fs(speed) -> bool:
    """Payload scaling from a `speed` attribute. Anything not positively read as high
    speed counts as FS, None included: the FS payload merely tests an HS board less, while
    the HS payload hard-fails a healthy FS board."""
    return speed not in ('480', '5000', '10000')


# `stty raw -echo` applied with TCSANOW: stty's TCSADRAIN never completes while a device that
# streams on DTR keeps the tty echoing. The flush stops the final close waiting up to closing_wait
# for queued echo; a child, so run_cmd bounds an open or close on a wedged device.
TTY_RAW = (
    'import os, sys, termios, tty\n'
    'fd = os.open(sys.argv[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)\n'
    'tty.setraw(fd, termios.TCSANOW)\n'
    'termios.tcflush(fd, termios.TCIOFLUSH)\n'
    'os.close(fd)\n'
)


def dd_timeout(mib: float) -> int:
    """Bound one dd by what was ASKED for: 2.5 s/MiB is the slowest rate this test has
    measured (FS CDC, ~420 kB/s), over a 30 s floor. A flat bound fails a healthy board as
    soon as the payload grows or the leaf-hub uplink is shared."""
    return int(30 + 2.5 * mib)


def test_device_cdc_msc_throughput(board):
    uid = board['uid']

    def parse_speed(dd_output):
        for line in dd_output.splitlines():
            m = re.search(r'([\d.]+)\s+([kMG]?B)/s', line)
            if m:
                return f'{float(m.group(1)):.1f} {m.group(2)}ps'
        return '?'

    dev = get_disk_dev(uid, 'TinyUSB', 0)
    timeout = enum_timeout()
    while timeout > 0:
        if os.path.exists(dev):
            break
        time.sleep(0.1); timeout -= 0.1
    assert timeout > 0, f'Disk {dev} not found'

    tty = hil_util.get_serial_dev(uid, 'TinyUSB', 'Throughput', 0)
    timeout = enum_timeout()
    while timeout > 0:
        if os.path.exists(tty):
            break
        time.sleep(0.1); timeout -= 0.1
    assert timeout > 0, f'CDC tty {tty} not found'

    # Detect speed (12 Mbps FS / 480 Mbps HS) for payload scaling; a device we never find
    # keeps the FS payload (see link_is_fs)
    # usb_scan, not a private glob: it skips root hubs and filters on the lock-free
    # descriptor pair before touching `serial`.
    is_fs = True
    speed_known = False
    devs = usb_observe.usb_scan(vid='cafe', serial=uid)
    if devs:
        speed = usb_observe.read_sysfs(os.path.join(devs[0]['dir'], 'speed'))
        is_fs = link_is_fs(speed)
        speed_known = speed is not None

    # Put tty in raw mode so dd sees pure binary throughput.
    rs = hil_util.run_cmd([sys.executable, '-c', TTY_RAW, tty], timeout=30)
    assert rs.returncode == 0, f'tty raw failed: {hil_util.cmd_stdout_text(rs.stdout)}'

    # Payload aim: ~5 s per direction at FS (~830 kB/s), much less at HS.
    msc_count = 2 if is_fs else 16    # bs=1M
    cdc_count = 16 if is_fs else 128  # bs=64K

    t_cdc, t_msc = dd_timeout(cdc_count / 16), dd_timeout(msc_count)

    rw = hil_util.run_cmd(f'timeout {t_cdc} dd if=/dev/zero of={tty} bs=64K count={cdc_count} 2>&1')
    assert rw.returncode == 0, f'CDC dd write failed: {hil_util.cmd_stdout_text(rw.stdout)}'
    cdc_w = parse_speed(hil_util.cmd_stdout_text(rw.stdout))

    rr = hil_util.run_cmd(f'timeout {t_cdc} dd if={tty} of=/dev/null bs=64K count={cdc_count} iflag=fullblock 2>&1')
    assert rr.returncode == 0, f'CDC dd read failed: {hil_util.cmd_stdout_text(rr.stdout)}'
    cdc_r = parse_speed(hil_util.cmd_stdout_text(rr.stdout))

    # per attempt: an abandoned dd of an earlier attempt may still be writing its own file
    fd, tmp_file = tempfile.mkstemp(prefix=f'cdc_msc_tp_{uid}-', suffix='.bin')
    os.close(fd)
    try:
        # inner bound, like the CDC pair above: run_cmd's SIGKILL is merely QUEUED against a
        # dd blocked in the block layer on a half-dead device, so without one the call rides
        # CMD_TIMEOUT and is abandoned holding the disk and usbfs nodes.
        rmr = hil_util.run_cmd(f'timeout {t_msc} dd if={dev} of={shlex.quote(tmp_file)} bs=1M count={msc_count} iflag=direct 2>&1')
        assert rmr.returncode == 0, f'MSC dd read failed: {hil_util.cmd_stdout_text(rmr.stdout)}'
        msc_r = parse_speed(hil_util.cmd_stdout_text(rmr.stdout))

        rmw = hil_util.run_cmd(f'timeout {t_msc} dd if={shlex.quote(tmp_file)} of={dev} bs=1M count={msc_count} oflag=direct 2>&1')
        assert rmw.returncode == 0, f'MSC dd write failed: {hil_util.cmd_stdout_text(rmw.stdout)}'
        msc_w = parse_speed(hil_util.cmd_stdout_text(rmw.stdout))
    finally:
        os.unlink(tmp_file)

    print(f'  CDC read {cdc_r} write {cdc_w}, MSC read {msc_r} write {msc_w}  ', end='')

    # report cell, e.g. "✅ C 652/422k M 1.1M/783k" (C=CDC, M=MSC; shared unit shown once)
    def short(s):
        return (s.split()[0].rstrip('0').rstrip('.') + s.split()[-1][0]) if ' ' in s else s

    def pair(r, w):
        r, w = short(r), short(w)
        if r[-1:] == w[-1:] and r[-1:].isalpha():
            r = r[:-1]
        return f'{r}/{w}'

    # 'FS?' when the speed could not be read: the numbers below were produced against the FS
    # payload, so an HS board reads as suspiciously slow. Say so rather than publish a green
    # cell whose scale is a guess.
    scale = '' if speed_known else ' FS?'
    return f'{hil_report.REPORT_CELL["pass"]} C {pair(cdc_r, cdc_w)} M {pair(msc_r, msc_w)}{scale}'


def test_device_dfu(board):
    uid = board['uid']
    vid_pid = 'cafe:400b'

    # Deadline-based: dfu-util takes ~1 s per call, which a countdown would not charge
    # against the budget. -d pins enumeration to THIS example's ids: a bare `-l` opens every
    # DFU-capable node, and one wedged node blocks that open in D state. The pair is doubled
    # because dfu-util matches run-time and DFU-mode devices against SEPARATE id pairs
    # (parse_vendprod: an omitted DFU-mode pair matches ANY DFU-mode device). The deadline
    # is only tested BETWEEN calls, so the per-call bound is what caps a blocked open.
    deadline = time.monotonic() + enum_timeout()
    found = False
    while time.monotonic() < deadline:
        ret = hil_util.run_cmd(f'dfu-util -d {vid_pid},{vid_pid} -l', timeout=15)
        stdout = hil_util.cmd_stdout_text(ret.stdout)
        if f'serial="{uid}"' in stdout and f'Found DFU: [{vid_pid}]' in stdout:
            found = True
            break
        time.sleep(1)

    assert found, 'Device not available'

    f_dfu0 = f'dfu0_{uid}'
    f_dfu1 = f'dfu1_{uid}'

    try:
        os.remove(f_dfu0)
        os.remove(f_dfu1)
    except OSError:
        pass

    # -d as well as -S: dfu-util matches the SERIAL only after libusb_open() (dfu_util.c
    # probes the descriptor for iSerialNumber), so -S alone still opens every DFU-capable
    # node. The id filter runs BEFORE the open; -S then picks our board (see the poll).
    # Each partition is one short string, so a healthy upload is ~1 s; the bound is there
    # for a node that stops answering mid-transfer.
    ret = hil_util.run_cmd(f'dfu-util -d {vid_pid},{vid_pid} -S {uid} -a 0 -U {f_dfu0}',
                           timeout=30)
    assert ret.returncode == 0, 'Upload failed'

    ret = hil_util.run_cmd(f'dfu-util -d {vid_pid},{vid_pid} -S {uid} -a 1 -U {f_dfu1}',
                           timeout=30)
    assert ret.returncode == 0, 'Upload failed'

    with open(f_dfu0) as f:
        assert 'Hello world from TinyUSB DFU! - Partition 0' in f.read(), 'Wrong uploaded data'

    with open(f_dfu1) as f:
        assert 'Hello world from TinyUSB DFU! - Partition 1' in f.read(), 'Wrong uploaded data'

    os.remove(f_dfu0)
    os.remove(f_dfu1)


def test_device_dfu_runtime(board):
    uid = board['uid']
    vid_pid = 'cafe:400c'
    # enumeration pinned to this example's ids, same per-call bound (see test_device_dfu)
    deadline = time.monotonic() + enum_timeout()
    found = False
    while time.monotonic() < deadline:
        ret = hil_util.run_cmd(f'dfu-util -d {vid_pid},{vid_pid} -l', timeout=15)
        stdout = hil_util.cmd_stdout_text(ret.stdout)
        if f'serial="{uid}"' in stdout and f'Found Runtime: [{vid_pid}]' in stdout:
            found = True
            break
        time.sleep(1)

    assert found, 'Device not available'


def test_device_hid_boot_interface(board):
    uid = board['uid']
    kbd = get_hid_dev(uid, 'TinyUSB', 'TinyUSB_Device', 'event-kbd')
    mouse1 = get_hid_dev(uid, 'TinyUSB', 'TinyUSB_Device', 'if01-event-mouse')
    mouse2 = get_hid_dev(uid, 'TinyUSB', 'TinyUSB_Device', 'if01-mouse')
    timeout = enum_timeout()
    while timeout > 0:
        if os.path.exists(kbd) and os.path.exists(mouse1) and os.path.exists(mouse2):
            break
        time.sleep(1)
        timeout = timeout - 1

    assert timeout > 0, 'HID device not available'


def test_device_hid_composite_freertos(id):
    # TODO implement later
    return 'skipped'


def test_device_printer_to_cdc(board):
    uid = board['uid']

    cdc_port = hil_util.get_serial_dev(uid, 'TinyUSB', "TinyUSB_Device", 0)
    ser = open_serial_dev(cdc_port)
    lp_dev = open_printer_dev(uid, 'TinyUSB', 'TinyUSB_Device', 2)

    # Test 0: Verify IEEE 1284 Device ID from sysfs
    expected_id = 'MFG:TinyUSB;MDL:Printer to CDC;CMD:PS;CLS:PRINTER;'
    lp_name = os.path.basename(lp_dev)
    sysfs_id_path = f'/sys/class/usbmisc/{lp_name}/device/ieee1284_id'
    if os.path.exists(sysfs_id_path):
        with open(sysfs_id_path) as f:
            ieee1284_id = f.read().strip()
        if ieee1284_id:
            assert ieee1284_id == expected_id, (f'IEEE 1284 ID mismatch:\n'
                                                f'  expected: {expected_id}\n  got: {ieee1284_id}')

    def rand_ascii(length):
        return "".join(random.choices(string.ascii_letters + string.digits, k=length)).encode("ascii")

    sizes = [32, 64, 128, 256, 512, random.randint(2000, 5000)]

    ser.reset_input_buffer()

    # Test 1: Printer -> CDC with multiple sizes, write in random 1-64 byte chunks
    # The write runs in a PROCESS for the same reason the read below does: see LP_WRITER.
    for size in sizes:
        test_data = rand_ascii(size)
        ser.reset_input_buffer()
        rd = bytearray()

        payload = Path(tempfile.gettempdir()) / f'hil-lp-tx-{os.getpid()}-{size}'
        ready = Path(tempfile.gettempdir()) / f'hil-lp-ready-{os.getpid()}-{size}'
        payload.write_bytes(test_data)
        ready.unlink(missing_ok=True)
        # +5 like write_cdc's sibling wait below: the bound is on the OPEN, and the child
        # must first fork, exec and boot CPython, which on a loaded rig routinely exceeds
        # LP_OPEN_TIMEOUT on its own. A tighter wait here reports a slow interpreter start
        # as a wedged node.
        open_deadline = time.monotonic() + LP_OPEN_TIMEOUT + 5
        saw_ready = False

        def read_cdc():
            # WAIT for the writer to have the node open, as Test 2's write_cdc does: the
            # child has to fork, exec and boot CPython, and reading before it starts just
            # burns the serial timeout.
            # ONE deadline, shared with the child's bound below. Two different ones let
            # the writer open after the parent gave up: it writes the whole payload with
            # nobody reading, exits 0, and the byte-compare reports FIRMWARE DATA
            # CORRUPTION for a board whose only problem was a slow open.
            nonlocal saw_ready
            while not ready.exists():
                if time.monotonic() > open_deadline:
                    return       # never opened; the assert below reports THAT, not data
                time.sleep(0.02)
            saw_ready = True
            # fullspeed devices may need extra time; ser.read is bounded by
            # SERIAL_READ_TIMEOUT, so an empty return means the stream went quiet
            while len(rd) < size:
                chunk = ser.read(size - len(rd))
                if not chunk:
                    break
                rd.extend(chunk)   # in place: `rd +=` would rebind it as a local

        try:
            r = hil_util.run_alongside(
                [sys.executable, '-c', LP_WRITER, lp_dev, str(payload), str(ready)],
                read_cdc, LP_OPEN_TIMEOUT + 12)
        finally:
            ready.unlink(missing_ok=True)
            payload.unlink(missing_ok=True)
        # rc 124 is run_alongside's kill, i.e. the open blocked -- and stderr is EMPTY
        # there, so without the fallback the cell reads 'failed (32 bytes, rc 124):' and
        # nothing, for the one failure this conversion exists to contain. An OSError is a
        # FACT about the node (EBUSY from usblp's single-opener rule, ENOENT from a
        # re-enumeration race) and must not send the operator to usb-kernel-recover.
        # The bound covers the open AND the whole write, so rc 124 alone does not mean a
        # wedged node. `ready` is written on the line after os.open() returns, so its
        # ABSENCE is what says the open never completed -- the case that sends an operator
        # to usb-kernel-recover. Anything else killed on the bound was a slow drain.
        detail = hil_util.cmd_stdout_text(r.stderr).strip()[:200]
        # FIRST: a child that exited on its OWN carries the concrete errno, and only one
        # we KILLED (rc 124) can be diagnosed as an open that never completed. Asserting
        # the marker before this reported EBUSY/ENOENT as a wedged node -- the conflation
        # the comment above exists to prevent. rc is in the message because a child killed
        # by a signal leaves `detail` empty.
        assert r.returncode in (0, 124), (
            f'Printer->CDC writer failed ({size} bytes, rc {r.returncode}): {detail}')
        # saw_ready, not ready.exists(): a marker that appeared AFTER read_cdc gave up
        # means the child wrote with nobody reading, and the byte-compare below would call
        # that firmware data corruption. Report the slow open instead.
        assert saw_ready, (f'printer: {lp_dev} was not opened for write within '
                           f'{LP_OPEN_TIMEOUT + 5}s (device wedged, or the writer never '
                           f'started); rc {r.returncode}')
        assert r.returncode == 0, (
            f'Printer->CDC writer killed on its bound after opening {lp_dev} '
            f'(rc {r.returncode}): the firmware stopped draining the OUT endpoint')
        assert bytes(rd) == test_data, (f'Printer->CDC wrong data ({size} bytes):\n'
                                        f'  expected: {test_data[:64]}\n'
                                        f'  received: {bytes(rd)[:64]}')

    # Test 2: CDC -> Printer with multiple sizes, write in random 1-64 byte chunks.
    # The lp read runs in a PROCESS, not a thread: /dev/usb/lp* blocks on read, usblp
    # allows a SINGLE opener, and a blocked thread cannot be abandoned without keeping
    # that fd -- which poisoned the node for every later test this worker ran. A killed
    # process takes its fd with it.
    ser.reset_input_buffer()
    time.sleep(0.5)
    for size in sizes:
        test_data = rand_ascii(size)

        ready = Path(tempfile.gettempdir()) / f'hil-lp-ready-{os.getpid()}-{size}'
        ready.unlink(missing_ok=True)

        def write_cdc():
            # WAIT for the reader to have the node open. The child has to fork, exec and
            # boot a CPython interpreter; on a loaded rig that routinely exceeds the 0.3s
            # this used to sleep, and every byte sent early is lost -- surfacing as a
            # spurious data mismatch rather than a timeout.
            deadline = time.monotonic() + LP_OPEN_TIMEOUT + 5
            while not ready.exists():
                if time.monotonic() > deadline:
                    return       # reader never opened; the rc/compare below reports it
                time.sleep(0.02)
            offset = 0
            while offset < size:
                chunk_size = min(random.randint(1, 64), size - offset)
                serial_write_all(ser, test_data[offset:offset + chunk_size])
                time.sleep(0.01)
                offset += chunk_size

        try:
            r = hil_util.run_alongside(
                [sys.executable, '-c', LP_READER, lp_dev, str(size), str(ready)],
                write_cdc, LP_OPEN_TIMEOUT + 12)
        finally:
            ready.unlink(missing_ok=True)
        # stderr, not stdout: run_alongside keeps the payload stream clean, so a traceback
        # from the reader now arrives on its own pipe
        # rc 124 is run_alongside's kill -- a blocked usblp_open leaves stderr EMPTY, so
        # without the fallback this renders as 'failed (32 bytes, rc 124):' and nothing
        rdetail = hil_util.cmd_stdout_text(r.stderr).strip()[:200]
        assert r.returncode == 0, (
            f'CDC->Printer reader failed ({size} bytes): {rdetail}' if rdetail else
            f'printer: reading {lp_dev} blocked (device wedged): the reader was killed on '
            f'its bound (rc {r.returncode})')
        assert r.stdout == test_data, (f'CDC->Printer wrong data ({size} bytes):\n'
                                       f'  expected: {test_data[:64]}\n  received: {r.stdout[:64]}')
        time.sleep(0.2)

    ser.close()


def _run_session(board, script: str, label: str, t, margin) -> tuple:
    """Run session child `script` (mtp_test.py, usbtmc_test.py) for `board` with enumeration budget `t` s and
    `margin` s more before its kill: (rc, stdout text). A killed session raises; one that outlived SIGKILL
    first latches board_wedged, so this board gets no retry, no further flash and no park through the held
    node. run_cmd keeps what the killed child flushed, the cases that failed before the wedge."""
    global board_wedged
    path = Path(__file__).resolve().parent / script
    fd, pidfile = tempfile.mkstemp(prefix=f'{label.lower()}-session-')
    os.close(fd)
    try:
        r = hil_util.run_cmd(
            f'{shlex.quote(sys.executable)} {shlex.quote(str(path))} --uid {shlex.quote(board["uid"])} '
            f'--timeout {t} --pidfile {shlex.quote(pidfile)}',
            timeout=t + margin)
        alive = _session_alive(pidfile) if r.returncode == 124 else ''
    finally:
        os.unlink(pidfile)
    out = hil_util.cmd_stdout_text(r.stdout)
    if r.returncode == 124:
        if alive:
            board_wedged = f'{board["name"]}: {label} session {alive} outlived SIGKILL and holds the device'
        raise AssertionError(f'{label} session wedged (abandoned after {t + margin}s; '
                             f'{board_wedged or "the session was reaped"}):\n{out[-600:]}')
    return r.returncode, out


def test_device_mtp(board):
    # The whole session lives in mtp_test.py under run_cmd: libmtp calls are synchronous
    # ctypes that block unkillably (D state) on a wedged device, so a disposable process is
    # the only thing the harness can walk away from.
    # 2x, as master's in-process open_mtp_dev used: libmtp-runtime publishes
    # /dev/libmtp-* only after its SYNCHRONOUS mtp-probe finishes, seconds on a freshly
    # flashed FS board, and the gio unmount eats part of what is left before the first
    # probe. Extracting the session into a subprocess halved this by accident (8s/4s),
    # which fails healthy hardware on the retry.
    rc, out = _run_session(board, 'mtp_test.py', 'MTP', 2 * enum_timeout(), MTP_SESSION_MARGIN)
    assert rc == 0, f'MTP session failed (rc {rc}):\n{out}'


def _session_alive(pidfile: str) -> str:
    """After run_cmd gave up on a session child (usbtmc_test.py, mtp_test.py): which session is still alive
    ('pid N'), a session blocked in a usbfs ioctl outlives SIGKILL and keeps the device; '' when it was reaped.
    Only /proc stat files are read, which a D-state process does not block. A session that never recorded itself
    counts as alive: nothing proves it ended."""
    try:
        with open(pidfile) as f:
            pid, start = f.read().split()
    except (OSError, ValueError):
        return 'with an unrecorded pid'
    root = f'{usbtest._uo().PROC_ROOT}/{int(pid)}'
    leader = session_child.proc_state_start(f'{root}/stat')
    if leader is None or leader[1] != start:
        return ''   # gone, or a recycled pid
    return f'pid {pid}' if _live_task(root) else ''


def _live_task(root: str) -> str:
    """/proc/<pid> dir `root` while its leader is live, else the task dir of a live thread, '' when none is.
    Defensive: an exited leader reads Z, yet a live non-leader thread still counts as the process alive, and
    only that thread's dir still serves its cmdline."""
    leader = session_child.proc_state_start(f'{root}/stat')
    if leader is None:
        return ''
    if leader[0] not in ('Z', 'X'):
        return root
    for task in glob.glob(f'{root}/task/*'):
        state = session_child.proc_state_start(f'{task}/stat')
        if state and state[0] not in ('Z', 'X'):
            return task
    return ''


def _surviving_sessions(uid: str) -> list:
    """Session children (SESSION_SCRIPTS) alive for the board with serial `uid`: ['mtp_test.py pid N'].
    Before a battery's first flash they are an earlier run's, one that outlived SIGKILL or whose run was
    killed first, and can hold the board's usbfs node, which board_wedged does not carry across runs.
    Matched from the --uid on the command line, never by the device's serial: that is the read a held
    device blocks. cmdline is read bounded, as dstate_holders reads it."""
    proc = usb_observe.PROC_ROOT
    try:
        pids = [p for p in os.listdir(proc) if p.isdigit()]
    except OSError:
        return []
    found = []
    for pid in pids:
        task = _live_task(f'{proc}/{pid}')
        argv = (usb_observe.read_sysfs(f'{task}/cmdline') or '').split('\0') if task else []
        script = next((Path(a).name for a in argv if Path(a).name in SESSION_SCRIPTS), None)
        if script and any(a == '--uid' and b == uid for a, b in zip(argv, argv[1:])):
            found.append(f'{script} pid {pid}')
    return found


def test_device_usbtmc(board):
    # Raw USBTMC/USB488 requests from usbtmc_test.py, in a child for the same reason as mtp_test.py:
    # a pyusb call blocked in a usbfs ioctl cannot be bounded in-process.
    rc, out = _run_session(board, 'usbtmc_test.py', 'USBTMC', enum_timeout(), USBTMC_SESSION_MARGIN)
    lines = out.splitlines()
    fails = [line for line in lines if line.startswith(('FAIL', 'device lost'))]
    assert rc == 0, f'USBTMC session failed (rc {rc}):\n' + '\n'.join(fails or [out[-600:]])
    # The multi-packet abort and clear cases skip on a high-speed endpoint: show that coverage in the cell
    passed = sum(line.startswith('PASS') for line in lines)
    skipped = sum(line.startswith('SKIP') for line in lines)
    assert passed + skipped, f'USBTMC session reported no case results (rc 0):\n{out[-600:]}'
    cell = f'{hil_report.REPORT_CELL["pass"]} {passed}/{passed + skipped}'
    return f'{cell} ({skipped} skipped)' if skipped else cell


def test_device_net_lwip_webserver(board):
    script = Path(__file__).resolve().parent / 'net_test.py'
    cmd = [sys.executable, str(script), '--uid', board['uid']]
    ret = hil_util.run_cmd(cmd, timeout=110, split_stderr=True, quiet=True)
    assert ret.returncode == 0, (f'USB network test failed (rc={ret.returncode}): '
                                 f'{ret.stdout} {ret.stderr}')
    print(ret.stdout.strip(), end='')
    rate = re.search(r'iperf: ([\d.]+) Mbit/s', ret.stdout)
    return f'{hil_report.REPORT_CELL["pass"]} {rate.group(1)} Mbit/s' if rate else None


def test_device_msc_dual_lun(board):
    uid = board['uid']

    data0 = read_disk_file(uid, 0, 'README0.TXT')
    readme0 = b"LUN0: " + MSC_README_TXT
    assert data0 == readme0, f'MSC LUN0 wrong data in README0.TXT\n  expected: {readme0}\n  received: {data0}'

    data1 = read_disk_file(uid, 1, 'README1.TXT')
    readme1 = b"LUN1: " + MSC_README_TXT
    assert data1 == readme1, f'MSC LUN1 wrong data in README1.TXT\n  expected: {readme1}\n  received: {data1}'


def test_device_midi_test(board):
    uid = board['uid']

    midi_port = wait_until(lambda: get_midi_dev(uid))
    assert midi_port is not None, f'MIDI device not found for {uid}'

    import select
    midi_fd = os.open(midi_port, os.O_RDONLY | os.O_NONBLOCK)
    try:
        data = bytearray()
        # Read for up to 3 seconds to capture a few notes (286ms interval)
        end_time = time.monotonic() + 3
        while (remaining := end_time - time.monotonic()) > 0:
            ready, _, _ = select.select([midi_fd], [], [], min(0.5, remaining))
            if not ready:
                continue
            try:
                chunk = os.read(midi_fd, 64)
            except BlockingIOError:
                continue
            if not chunk:
                break
            data.extend(chunk)
    finally:
        os.close(midi_fd)

    notes = []
    # Parse MIDI bytes: note_on = 0x90, note_off = 0x80
    i = 0
    while i + 2 < len(data):
        status = data[i]
        if (status & 0xF0) == 0x90:  # Note On
            notes.append(data[i + 1])
            i += 3
        elif (status & 0xF0) == 0x80:  # Note Off
            i += 3
        else:
            i += 1

    assert len(notes) >= 2, f'Expected at least 2 MIDI notes, got {len(notes)}'
    note_sequence = [
        74, 78, 81, 86, 90, 93, 98, 102, 57, 61, 66, 69, 73, 78, 81, 85,
        88, 92, 97, 100, 97, 92, 88, 85, 81, 78, 74, 69, 66, 62, 57, 62,
        66, 69, 74, 78, 81, 86, 90, 93, 97, 102, 97, 93, 90, 85, 81, 78,
        73, 68, 64, 61, 56, 61, 64, 68, 74, 78, 81, 86, 90, 93, 98, 102
    ]
    for n in notes:
        assert n in note_sequence, f'Unexpected MIDI note {n}'


def test_device_audio_test_freertos(board):
    uid = board['uid']

    pcm = None
    timeout = enum_timeout()
    while timeout > 0:
        pcm = get_alsa_capture_dev(uid)
        if pcm:
            break
        time.sleep(1)
        timeout -= 1

    assert pcm is not None, f'ALSA capture device not found for {uid}'

    raw_path = f'/tmp/tinyusb_audio_{uid}.raw'
    cmd = [
        'arecord',
        '-D', pcm,
        '-q',
        '-f', 'S16_LE',
        '-c', '1',
        '-r', '48000',
        '-d', '2',
        '-t', 'raw',
        raw_path,
    ]

    # run_cmd: ALSA capture from a wedged device blocks in D state (see read_disk_file)
    ret = hil_util.run_cmd(' '.join(shlex.quote(c) for c in cmd),
                           timeout=20, split_stderr=True, quiet=True)
    assert ret.returncode == 0, \
        f'arecord failed: {(ret.stderr or "").strip() or (ret.stdout or "").strip()}'

    try:
        with open(raw_path, 'rb') as f:
            raw = f.read()
    finally:
        try:
            os.remove(raw_path)
        except OSError:
            pass

    assert len(raw) >= 48000, f'Captured too little audio: {len(raw)} bytes'
    assert (len(raw) % 2) == 0, f'Invalid 16-bit audio length: {len(raw)}'

    sample_count = len(raw) // 2
    samples = [int.from_bytes(raw[i:i + 2], 'little', signed=False) for i in range(0, len(raw), 2)]
    assert sample_count > 1024, f'Not enough samples captured: {sample_count}'

    # The producer is already running while ALSA activates streaming, so the
    # initial overwritable software FIFO (at most 224 samples) can transition
    # between ramp generations. After that startup window, require an exact ramp.
    startup_samples = 256
    gaps = hil_util.ramp_gaps(samples, startup_samples)
    if gaps:
        first = gaps[0][0]
        hist = ', '.join(f'{d:+d} x{n}' for d, n in collections.Counter(d for _, d in gaps).most_common(4))
        kept = _keep_audio_capture(raw)
        raise AssertionError(
            f'Audio mismatch at sample {first}: expected {(samples[first - 1] + 1) & 0xFFFF}, '
            f'got {samples[first]} ({len(gaps)} gaps: {hist}; at {[i for i, _ in gaps[:6]]}; raw {kept})')

    print(f'  ALSA {pcm}', end='')


def _keep_audio_capture(raw: bytes) -> str:
    """Save a failing capture under $HIL_REPORT_DIR/audio for offline analysis; returns its path."""
    out_dir = Path(os.environ.get('HIL_REPORT_DIR', '.')) / 'audio'
    try:
        out_dir.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=out_dir, prefix=f'{_current_variant}-audio_test_freertos-',
                                         suffix='.raw', delete=False) as f:
            f.write(raw)
    except OSError as e:
        return f'not saved ({e})'
    return f.name


def test_device_hid_generic_inout(board):
    # The whole exchange runs in a child (see HID_ECHO): hidapi's blocking calls hold the
    # GIL, so nothing in-process can bound them. run_cmd's killpg can.
    uid = board['uid']
    r = hil_util.run_cmd(
        [sys.executable, '-c', HID_ECHO, uid, str(enum_timeout()), f'{HID_INOUT_PID:#06x}'],
        timeout=enum_timeout() + HID_ECHO_MARGIN, split_stderr=True)
    # rc 124 is run_cmd's kill: the child was still inside a hidapi call, which is the
    # wedge this runs in a child FOR -- and stderr is empty there, so say so rather than
    # render a bare trailing colon
    detail = hil_util.cmd_stdout_text(r.stderr).strip()[:300]
    assert r.returncode == 0, (f'hid_generic_inout: {detail}' if detail else
                               f'hid_generic_inout: the child was killed on its bound '
                               f'(rc {r.returncode}) -- a hidapi call did not return')


def test_device_usbtest(board):
    global board_wedged, board_pci
    # Runs test/hil/usbtest.py against the 0525:a4a0 (Gadget Zero) device; the pass count goes in the
    # report cell ("✅ 30/30", or "❌ 29/30" on a partial).
    uid = board['uid']

    def usbtest_enumerated():
        # vid_pid FIRST: right after flashing, the previous example's enumeration (same
        # serial, different PID) can linger and would fail usbtest.py's lookup -- and
        # filtering on the two lock-free descriptor fields rules out every other device
        # on the bus before the one read that can block.
        return usb_observe.usb_scan(vid_pid=(usbtest.VID, usbtest.PID), serial=uid)

    end = time.monotonic() + enum_timeout()
    seen = usbtest_enumerated()
    while time.monotonic() < end and not seen:
        time.sleep(0.2)
        seen = usbtest_enumerated()
    if not seen:
        # no count: the battery never ran, and the device's tier, which sizes it, is unknown
        raise TestFail(f'no {usbtest.VID}:{usbtest.PID} device with serial {uid}',
                       metric=USBTEST_NOT_RUN)
    # the DUT is enumerated now, so learn its controller for the next run's dispatch order.
    # Dual-port parts (CH32V307 usbhs/usbfs variants) share one uid: the first port seen wins.
    if board_pci is None:
        board_pci = controller_of(seen[0]['dir'])
    # settle: right after flashing the enumeration can bounce once (and on dual-port parts
    # the other port's stale node — same serial and PID — lingers), and testusb run into
    # that gap sees the device drop mid-case
    time.sleep(USBTEST_SETTLE)

    script = Path(__file__).resolve().parent / 'usbtest.py'
    # --budget makes the battery a real bound: repeated case timeouts (a FAIL, not a HUNG,
    # so the battery keeps going) can otherwise spend the whole outer timeout inside the
    # case loop, leaving the recovery below nothing.
    cmd = (f'{shlex.quote(sys.executable)} {shlex.quote(str(script))} '
           f'--serial {shlex.quote(uid)} --json '
           f'--timeout 60 --budget {USBTEST_BATTERY_BUDGET}')
    # Post-hang recovery resets the DUT through its own probe, or reflashes it where the
    # flasher has no reset (esptool), NEVER a root-port cycle (one board reached instead of
    # every fixture under the port; see usb-kernel-recover). _current_fw is the artifact
    # test_example flashed for THIS test: re-deriving it from board['name'] reflashes the
    # wrong build on variant-only boards. Our run_cmd bound below RESERVES the step
    # (usbtest.recovery_reserve) so no outer kill lands mid-flash and orphans the flasher
    # (own session) on the probe. Never under --skip-flash, and only when this flasher can
    # DELIVER past a poisoned node (hil_flash.convoy_safe): otherwise the delivery adds a
    # SECOND stray and the board reserves budget for a path that cannot fire. The RECOVERY
    # flasher may be the board's optional `flasher_recover` (agentrc's registry entry for a
    # probe board, else the roster's): an openocd entry that reaches the same probe convoy-safely.
    _rec_flasher = hil_flash.recover_flasher(board)
    recovery = bool(_current_fw and not skip_flash and hil_flash.convoy_safe(_rec_flasher))
    # ONE bound: run_cmd's kill below. It carries the recovery reserve only when a
    # recovery can actually run. Without recovery the child still watches a HUNG child for
    # usbtest.WEDGE_CONFIRM_S before calling it a wedge, so that window is reserved on
    # both paths.
    outer = USBTEST_BATTERY_BUDGET + USBTEST_OVERSHOOT + (
        usbtest.recovery_reserve(_rec_flasher) if recovery else usbtest.WEDGE_CONFIRM_S)
    if _current_fw and skip_flash:
        print('note: --skip-flash disables usbtest hang recovery; a hang will leave the '
              'device wedged until it is reset or reflashed', flush=True)
    elif _current_fw and not recovery:
        print(f'note: {_rec_flasher["name"]} cannot reach its probe past a poisoned usbfs '
              f'node, so usbtest hang recovery is disabled for {board["name"]}; a hang will '
              f'leave it wedged for the rest of the run', flush=True)
    if recovery:
        # ship the RECOVERY flasher as `flasher`: usbtest.py and convoy_safe both read
        # board['flasher'], so substituting here keeps the entire child side unaware that
        # a second roster entry exists
        rb = json.dumps({'name': board['name'], 'flasher': _rec_flasher})
        cmd += f' --recover-board {shlex.quote(rb)} --recover-fw {shlex.quote(_current_fw)}'
    # The reserve above USBTEST_BATTERY_BUDGET exists because the battery can overrun by
    # one already-started case, and a hang there needs room for the recovery (whose step
    # is bounded by usbtest.RECOVER_*_TIMEOUT, not HIL_CMD_TIMEOUT). Without it run_cmd
    # SIGKILLs usbtest.py mid-recovery, losing the JSON and the diagnosis.
    # split_stderr: the battery's final JSON is parsed from stdout, and stderr is the
    # only detail left when the outer timeout kills the battery before it prints
    r = hil_util.run_cmd(cmd, timeout=outer, split_stderr=True)
    out = hil_util.cmd_stdout_text(r.stdout)
    brace = out.find('{')
    try:
        # brace < 0 would slice from the END ('...rc 0' -> '0' -> int 0, whose subscript
        # raises TypeError outside the tuple below and loses the diagnosis)
        if brace < 0:
            raise ValueError('no JSON object on stdout')
        data = json.loads(out[brace:])
        passed, failed = int(data['passed']), int(data['failed'])
    except (ValueError, KeyError, TypeError, json.JSONDecodeError):
        # compact BOTH, never `or`: a battery SIGKILLed mid-print leaves a truthy JSON
        # fragment on stdout, so an `or` drops the stderr that explains the failure
        parts = [compact_output(hil_util.cmd_stdout_text(r.stderr)), compact_output(out)]
        detail = ' | '.join(p for p in parts if p)
        # Retryable even on rc 124 (run_cmd's outer kill), though the retry re-pays the
        # whole budget: 124 only says the timer expired, which a healthy battery can hit
        # under load, and test_example REFLASHES before each attempt. Where usbtest's
        # in-band recovery is off (--skip-flash, a flasher failing convoy_safe, a terminal
        # wedge) that reflash is the only thing left to unpoison the DUT for the boards
        # that share its controller.
        raise TestFail(f'usbtest did not run: {detail}', metric=USBTEST_NOT_RUN)

    latch_usbtest_left(board, data.get('left_pending', {}))
    return _usbtest_verdict(board, data, out, passed, failed, recovery,
                            _rec_flasher)


def latch_usbtest_left(board: Board, left) -> None:
    """Keep in this run's hil_flash.left_pending what the battery's hang recovery left not proven
    ended (usbtest.py's `left_pending`, by USJ serial), so cleanup_pending stops the board and
    pending_evidence names it after the provider's record clears it. A field of another shape is
    kept as one unreceipted entry under the board's USJ, as hil_flash keeps an operation's."""
    kinds = ('receipts', 'retained', 'unrecheckable')
    if not (isinstance(left, dict) and all(
            isinstance(e, dict) and set(e) <= set(kinds) and all(isinstance(v, list) for v in e.values())
            for e in left.values())):
        serial = board['flasher'].get('uid', '')
        left = {serial: {'unrecheckable': [
            {'unreceipted': f'usbtest.py left_pending of another shape: {left!r:.200}', 'serial': serial}]}}
    for serial, evidence in left.items():
        kept = hil_flash.left_pending.setdefault(serial, {k: [] for k in kinds})
        for kind, entries in evidence.items():
            kept[kind] += [r for r in entries if r not in kept[kind]]


def _usbtest_verdict(board: Board, data: dict, out: str, passed: int, failed: int,
                     recovery: bool, rec_flasher: dict) -> str:
    """The report cell for a battery that produced JSON, or a TestFail carrying one.

    Also latches board_wedged, which stops the REST of this board's examples: each would
    flash THROUGH the poisoned usbfs node, block, survive SIGKILL and add another stray --
    one wedge becoming one stray per remaining example.
    """
    global board_wedged
    # The battery's OWN verdict, not 'HUNG' in its output: `recovery` only says the flags
    # were passed, and a HUNG case whose kill landed late is a timeout, not a wedge (#3944).
    # rec_flasher, not board['flasher']: the two diverge on a board with `flasher_recover`,
    # and naming the wrong one sends the operator to the wrong probe.
    # No HUNG case: usbtest aborted on an ambiguous or unreadable serial, before any recovery.
    if data.get('wedged'):
        if not any(c.get('status') == 'HUNG' for c in data.get('cases', [])):
            cause = 'as it could no longer be identified'
        elif recovery:
            cause = f'after a recovery via {rec_flasher["name"]}'
        elif skip_flash:
            cause = 'and --skip-flash disabled the recovery'
        else:
            cause = f'and {rec_flasher["name"]} cannot deliver a recovery'
        board_wedged = f'{board["name"]}: usbtest reports the device wedged {cause}'

    # notrun counts toward the denominator but is NOT a failure: listing cases that never
    # ran as failures sends a maintainer bisecting one of them. Quirk-skipped cases likewise:
    # 25/30, never 25/25, so a partial battery cannot read as a full pass.
    notrun = int(data.get('notrun', 0))
    skipped = int(data.get('skipped', 0))
    total = passed + failed + notrun + skipped
    if board_wedged and failed == 0 and notrun == 0:
        # Every case passed and the device STILL wedged -- usbtest's ambiguous
        # abort fires after the last case, so nothing back-fills a BUDGET entry. Reporting
        # the pass would exit 0 with a D-state holder on the rig and the board absent from
        # the re-run spec. parsed=True: a retry re-pays the whole battery to re-observe a
        # wedge, and flashes through the poisoned node to do it.
        raise TestFail(f'usbtest {passed}/{total} but the device wedged ({board_wedged})',
                       metric=f'{hil_report.REPORT_CELL["fail"]} {passed}/{total}', parsed=True)
    if failed == 0 and notrun == 0 and total > 0:
        return (f'{hil_report.REPORT_CELL["pass"]} {passed}/{total}'
                + (f' ({skipped} skipped)' if skipped else ''))
    # per status, so a gated-off NOTRUN (a wrong binding profile) is not read as a FAIL
    groups = [(st, [c.get('num') for c in data.get('cases', []) if c.get('status') == st])
              for st in ('FAIL', 'HUNG', 'NOTRUN', 'BUDGET')]
    why = f'usbtest {passed}/{total}'
    if any(nums for _, nums in groups):
        why += ' (' + '; '.join(f'{st}: {nums}' for st, nums in groups if nums) + ')'
    if notrun:
        # the reason is per BUDGET entry: a hang or a device drop also aborts the battery,
        # and blaming the budget points the maintainer at the wrong thing
        reasons = {c.get('detail', '') for c in data.get('cases', [])
                   if c.get('status') == 'BUDGET'}
        reason = (reasons.pop().replace('not run: ', '') if len(reasons) == 1
                  else 'the battery stopped early')
        why += f'; {notrun} case(s) never ran ({reason}), so this says nothing about them'
    # parsed ONLY when every case ran: an aborted battery (budget expiry, kernel hang, bus
    # drop) leaves BUDGET entries, and those are exactly what a reflash retry can fix.
    raise TestFail(why, metric=f'{hil_report.REPORT_CELL["fail"]} {passed}/{total}',
                   parsed=(notrun == 0))


# -------------------------------------------------------------
# Main
# -------------------------------------------------------------


_dut_port: dict = {}   # board uid -> (busport, speed) last seen: a stuck port stops enumerating


def reset_dut_tt(board: Board) -> bool:
    """Reset the TT of the board's hub port before a flash (helper/hil_tt): a leaked TT
    buffer from the previous test would otherwise fail this one's enumeration. False when
    hil_tt.reset_tt could not confirm the reset."""
    found = usb_observe.usb_scan(vid='cafe', serial=board['uid']) + \
        usb_observe.usb_scan(vid_pid=(usbtest.VID, usbtest.PID), serial=board['uid'])
    if len(found) > 1:
        return True  # one serial on two ports (dual-port parts mid-reflash): no safe target
    if found:
        busport = found[0]['busport']
        speed = usb_observe.read_sysfs(os.path.join('/sys/bus/usb/devices', busport, 'speed'))
        last = _dut_port.get(board['uid'])
        if speed is None and last and last[0] == busport:
            speed = last[1]  # unreadable mid-re-enumeration: keep the speed last seen there
        _dut_port[board['uid']] = (busport, speed)
    if board['uid'] in _dut_port:
        # a gone device keeps the speed it was seen at: a high-speed one has no TT to reset
        # this harness's runner (its REAP_GRACE and verbose), looked up per call
        return hil_tt.reset_tt(*_dut_port[board['uid']],
                               run=lambda cmd, **kw: hil_util.run_cmd(cmd, **kw))
    return True


def test_example(board: Board, variant: str, example: str) -> tuple[int, str, str | None]:
    """
    Test example firmware
    :param board: board dict
    :param variant: build variant name = build dir (cmake-build-<variant>) and report row
    :param example: example name
    :return: (err_count, status, metric) where err_count is 0 on success/skip or
             1 on failure, status is one of 'pass'/'fail'/'skip' (a missing binary
             counts as 'skip'), or 'final' for a fail that is a parsed per-case verdict
             (TestFail.parsed), and metric is an optional string a test returns to
             show in its report cell instead of the pass symbol (e.g. speed)
    """
    err_count = 0
    result_status = 'fail'
    metric = None

    test_name = f'{variant:40} {example:30} ...'

    # --skip-flash runs whatever is already on the board, so any build counts as present;
    # filtering by flasher there would skip the test over an extension it never uses.
    fw_name = hil_flash.find_firmware(variant, example,
                                      flasher=None if skip_flash else board['flasher']['name'])
    if fw_name is None:
        log_line(f'{test_name} Skip (no binary)')
        return 0, 'skip', None
    # usbtest's hang recovery reflashes the exact artifact under test; re-deriving it from
    # board['name'] breaks on variant-only boards
    global _current_fw, _current_variant
    _current_fw = str(fw_name)
    _current_variant = variant

    if verbose:
        log_line(f'Firmware {fw_name}')

    global _enum_timeout
    start_s = time.time()
    flash_ok = True
    last_err = ''
    last_detail = ''
    wedge_break = False
    for i in range(max_retry):
        if board_wedged and i:
            # The latch is set MID-attempt (a HUNG usbtest whose flasher cannot recover),
            # so test_board's check between tests is too late for THIS test's own retries:
            # every further attempt re-flashes into the D-state-held node, blocks, survives
            # SIGKILL and leaves another stray. The wedge is not something a retry can fix.
            log_line(f'{test_name}  not retrying: {board_wedged}')
            # COUNT it. Breaking out here skips the i == max_retry - 1 branch that would
            # have incremented err_count, so the board rendered a red cell, contributed 0
            # to the exit status and was omitted from the re-run spec -- a rig left with a
            # D-state holder published under sys.exit(0). Latent at CI's --retry 1, live
            # for every local run and for the workflows that pass no -r.
            wedge_break = True
            break
        if example.startswith(('host/', 'dual/')):
            _enum_timeout = HOST_ENUM_TIMEOUT if i == 0 else HOST_ENUM_TIMEOUT_RETRY
        else:
            _enum_timeout = ENUM_TIMEOUT if i == 0 else ENUM_TIMEOUT_RETRY
        attempt_out = io.StringIO()
        with redirect_stdout(attempt_out):
            if not skip_flash:
                if not reset_dut_tt(board):
                    # flash anyway: the hub stays unconfirmed for the rest of the run, so
                    # refusing would fail every later test on it; a late Reset_TT from
                    # the timed-out helper can still disturb this attempt, so name it
                    print('Reset_TT unconfirmed before flash', flush=True)
                t_flash = time.monotonic()
                try:
                    ret = hil_flash.flash_primitive(board['flasher']['name'])(board, str(fw_name))
                except Exception as e:
                    # A flasher that RAISES (esptool's port lookup when the adapter
                    # drops off the bus, a missing config.env, an unwritable CWD) would
                    # propagate out of the worker and abort the whole drain, costing
                    # every board still in flight.
                    print(f'flash raised: {type(e).__name__}: {e}', flush=True)
                    ret = subprocess.CompletedProcess(args='flash', returncode=1,
                                                      stdout=f'{type(e).__name__}: {e}')
                if PROFILE:
                    log_line(f'[prof] {variant} {example} flash attempt {i + 1}: '
                             f'{time.monotonic() - t_flash:.1f}s rc={ret.returncode}')
                flash_ok = (ret.returncode == 0)
                # A wedged RP2040/RP2350 DAP answers nothing and the probe has no
                # reset line, so the retry fails identically; POR it via the Rescue DP
                # first (no-op otherwise). NOT gated on a remaining attempt: CI HIL jobs
                # run --retry 1, and this leaves the DAP POR'd for the jobs that follow.
                if not flash_ok and \
                        hil_flash.rescue_openocd(board, hil_util.cmd_stdout_text(ret.stdout)):
                    log_line(f'{variant} {example}: DAP wedged, rescued via Rescue DP')
            if flash_ok:
                try:
                    tret = globals()[f'test_{example.replace("/", "_")}'](board)
                    last_detail = compact_output(attempt_out.getvalue())
                    if tret == 'skipped':
                        status = STATUS_SKIPPED
                        result_status = 'skip'
                    else:
                        status = STATUS_OK
                        result_status = 'pass'
                        metric = tret if isinstance(tret, str) else None
                    msg = f'{test_name}  {status}'
                    if last_detail:
                        msg += f'  {last_detail}'
                    msg += f'  in {time.time() - start_s:.1f}s'
                    log_line(msg)
                    break
                except Exception as e:
                    last_err = str(e)
                    last_detail = compact_output(attempt_out.getvalue())
                    if getattr(e, 'parsed', False):
                        # a PARSED per-case result (usbtest's "29/30"): retrying re-pays
                        # the whole battery to re-observe a number the JSON already
                        # reported. Only that case.
                        err_count += 1
                        result_status = 'final'
                        metric = getattr(e, 'metric', None)
                        msg = f'{test_name}  {STATUS_FAILED}: {e}'
                        if last_detail:
                            msg += f'  {last_detail}'
                        msg += f'  in {time.time() - start_s:.1f}s'
                        log_line(msg)
                        break
                    if i == max_retry - 1:
                        err_count += 1
                        metric = getattr(e, 'metric', None)
                        msg = f'{test_name}  {STATUS_FAILED}: {e}'
                        if last_detail:
                            msg += f'  {last_detail}'
                        msg += f'  in {time.time() - start_s:.1f}s'
                        log_line(msg)
                    elif pending := cleanup_pending(board):
                        log_line(f'{test_name}  not retrying: {pending}')
                        wedge_break = True
                        break
                    else:
                        msg = f'{test_name}  retry {i+2}/{max_retry}: test failed: {e}'
                        if last_detail:
                            msg += f'  {last_detail}'
                        log_line(msg)
                        time.sleep(0.5)
            else:
                last_err = 'Flash failed'
                last_detail = compact_output(attempt_out.getvalue())
                if pending := cleanup_pending(board):
                    log_line(f'{test_name}  not retrying: {pending}')
                    wedge_break = True
                    break
                if i < max_retry - 1:
                    msg = f'{test_name}  retry {i+2}/{max_retry}: flash failed'
                    if last_detail:
                        msg += f'  {last_detail}'
                    log_line(msg)
                time.sleep(0.5)

    if not flash_ok:
        err_count += 1
        msg = f'{test_name}  Flash {STATUS_FAILED}'
        if last_err:
            msg += f': {last_err}'
        if last_detail:
            msg += f'  {last_detail}'
        msg += f'  in {time.time() - start_s:.1f}s'
        log_line(msg)

    if wedge_break and not err_count:
        # ONE error for the test, never two: a board that also failed to flash has already
        # been counted just above. Without this the test returns 0 -- red cell, clean exit
        # status, absent from the re-run spec.
        err_count += 1
    return err_count, result_status, metric


CHECK_BUILD = hil_util.TINYUSB_ROOT / '.claude' / 'skills' / 'build' / 'scripts' / 'check_build.py'


def build_board(board: Board, config_file: Path) -> tuple[int, bool]:
    """Build this board's variants into cmake-build/cmake-build-<variant>/ through the build
    contract (check_build.py --variants), which refuses a dir still configured with options
    no variant sets. Returns (failed variant builds, whether check_build.py accepted the build).

    Unbounded on purpose: --build is a local convenience (no CI workflow passes it), so
    the developer watching the build is the timeout."""
    name = board['name']
    # -v: check_build.py streams the build log to the inherited stderr as it is produced; a
    # silent buffer is indistinguishable from a stall. stdout carries only the verdict JSON.
    cmd = [sys.executable, str(CHECK_BUILD), '--board', name, '--shared', '--variants', str(config_file), '-v']
    if verbose:
        print(f'  + {" ".join(cmd)}')
    proc = subprocess.Popen(cmd, cwd=hil_util.TINYUSB_ROOT, start_new_session=True,
                            stdout=subprocess.PIPE, text=True)
    try:
        out, _ = proc.communicate()
    except KeyboardInterrupt:
        # start_new_session means the build never saw the terminal's SIGINT
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            proc.kill()
        raise
    try:
        verdict = json.loads(out)
    except ValueError:
        print(f'{name}: check_build.py exited {proc.returncode} without a verdict')
        return 1, False
    if verdict.get('error'):
        print(f'{name}: {verdict["error"]}')
        return 1, False
    failed = [b for b in verdict['boards'] if b['status'] != 'ok']
    for b in failed:
        print(f'{name}: {b["buildDir"]} {b["status"]}: {b["firstError"]}')
    return len(failed), True


def _tests_for(board: Board) -> tuple:
    """Which examples this board runs, in roster order, and the roster skips removed.

    Three sources, most specific first: an explicit -bt list for this board, a global -t
    list filtered against what the board can actually do, or the roster's own capability
    flags. The -t filter is not cosmetic -- without it a device-only board runs host/dual
    tests when the board has no attached-device inventory in agentrc's board registry.
    """
    name = board['name']
    if name in board_test:
        return list(board_test[name]), []

    board_tests = board.get('tests', {})
    if test_only:
        if 'only' in board_tests:
            allowed = set(board_tests['only'])
            return [t for t in test_only if t in allowed], []
        return [t for t in test_only
                if board_tests.get(t.split('/', 1)[0]) is True], []

    if 'tests' not in board:
        return [], []
    test_list: list = []
    if board_tests.get('device') is True:
        test_list += list(device_tests)
    if board_tests.get('dual') is True:
        test_list += dual_tests
    if board_tests.get('host') is True:
        test_list += host_test
    if 'only' in board_tests:
        test_list = list(board_tests['only'])
    skipped = [s for s in board_tests.get('skip', []) if s in test_list]
    return [t for t in test_list if t not in skipped], skipped


def cleanup_pending(board: Board) -> str:
    """Why nothing more may run on the board, or '': what an openocd_esp operation left not proven
    ended on its USJ, listed in the provider's pending record (pending_refusal) or left earlier in
    this run (hil_flash.left_pending, kept after the record clears an entry that has since ended),
    logged when the board's task ends and releases its lock. Kept in board_pending, test_board's
    blocker: an entry of an earlier run can end once the lock is released."""
    global board_pending
    if not (serial := hil_flash.openocd_esp_serial(board)):
        return ''
    try:
        p = hil_util.openocd_esp()
    except ImportError as e:     # fail closed: the record may still list a running session
        why = f'openocd_esp pending record of USJ {serial} not checked: {e}'
    else:
        why = p.pending_refusal(serial) or hil_flash.left_refusal(p, serial)
    board_pending = why or board_pending
    return why


def pending_evidence(board: Board, pending: str) -> dict:
    """The failed verdict's evidence for an unproven cleanup: the provider's pending_entries of the
    board's USJ with what this run left there (hil_flash.left_pending): run_tracked child receipts,
    which a recheck can end, the sessions retained apart, and what nothing can recheck as
    unrecheckable evidence, as `pending` itself when neither names anything, so no later park
    closes the failure."""
    serial = hil_flash.openocd_esp_serial(board)
    try:
        p = hil_util.openocd_esp()
        evidence = hil_flash.left_evidence(p, serial)
    except (ImportError, ValueError):
        return {'receipts': [{'unrecheckable': pending}], 'retained': []}
    receipts = evidence['receipts'] + [{'unrecheckable': p.describe(r)} for r in evidence['unrecheckable']]
    if not (receipts or evidence['retained']):
        receipts = [{'unrecheckable': pending}]
    return {'receipts': receipts, 'retained': evidence['retained']}


def previous_cleanup_text(name: str, failures: list) -> str:
    """The open failures the take found, logged before any hardware access, as the
    previous-cleanup-failure cell names them ('' for none)."""
    found = hil_lock.failure_report(failures)
    if not found:
        return ''
    log_line(f'{name:25} {len(failures)} open cleanup failure(s): ' +
             '; '.join(hil_lock.failure_text(f) for f in failures))
    text = hil_lock.failure_text(found['previousCleanupFailure'])
    if found.get('openCleanupFailures', 1) > 1:
        text += f' (+{found["openCleanupFailures"] - 1} more open)'
    return text


def admission_refused(name: str, task, e: Exception) -> tuple:
    """test_board's result for a board refused before any hardware access: one refusal cell, beside
    the cleanup blocker when its lock did not end as asked, failed-tests empty so a re-run repeats the
    whole board (no bogus -bt filter)."""
    log_line(f'{name:25} {STATUS_FAILED}: {e}')
    fail = hil_report.REPORT_CELL['fail']   # icon-prefixed, so the table tallies it as a failure
    if busy := hil_flash.busy_refusal(e):
        cells = {hil_report.PROBE_BUSY_CELL: f'{fail} {busy}'}
    elif isinstance(e, hil_lock.RecoveryBlocked):   # a live cleanup holder from an older helper
        cells = {hil_report.RECOVERY_BLOCKER_CELL: f'{fail} {e}'}
    elif isinstance(e, hil_lock.LockUnavailable):
        cells = {hil_report.LOCK_UNAVAILABLE_CELL: f'{fail} {e}'}
    elif isinstance(e, hil_lock.BoardLocked):
        cells = {hil_report.LOCKED_CELL: 'fail'}
    else:   # no refusal: an error of the take or the check, which aborts the run
        raise e
    if not task.ended_cleanly:   # the admitted path's blocker: the refusal's lock did not end as asked
        blocker = f'board task ended with errors; {task.describe()}'
        log_line(f'{name:25} BLOCKER: {blocker}')
        cells[hil_report.CLEANUP_PENDING_CELL] = f'{fail} {blocker}'
    if previous := previous_cleanup_text(name, task.cleanup_failures):
        cells[hil_report.PREVIOUS_CLEANUP_CELL] = previous
    return name, 1, [], [(name, cells, None)], None


def test_board(board: Board) -> tuple:
    # (name, err_count, failed_tests, rows, pci)
    name = board['name']
    lock = hil_util.lock_name(board)

    global board_wedged, board_pci, board_pending
    board_wedged = board_pending = ''
    board_pci = None
    # protected for every flasher: a worker killed mid-task leaves its record for the next take to log
    parked, unrestored = [], ''   # the verdict's ledger: the final park's success, why the board is not restored
    task = hil_lock.board_task(lock, hil_lock.CI_REASON, busy=lambda: hil_flash.probe_busy(board), allow_bypass=True,
                               verdict=lambda task, exc: _give_verdict(task, board, parked, unrestored, exc))
    entered = False
    try:
        with task:
            entered = True
            previous_cleanup = previous_cleanup_text(name, task.cleanup_failures)
            err_count, failed_tests, board_wide_fail, rows, unrestored = _board_battery(board, parked)
    except BaseException as e:
        if not entered and isinstance(e, Exception):
            return admission_refused(name, task, e)
        if entered:
            log_line(f'{name:25} ended by {type(e).__name__}: {task.describe()}')
        raise

    if task.restore_notes:
        log_line(f'{name:25} ' + '; '.join(task.restore_notes))
        previous_cleanup += ('; ' + '; '.join(task.restore_notes) if task.bypassed else
                             f'; {len(task.restore_notes)} still open')
    ending = task.describe()
    if task.errors and task.ended_cleanly:   # advisory, e.g. a restoration not logged
        log_line(f'{name:25} board task notes: {ending}')
        if previous_cleanup:
            previous_cleanup += '; board task notes: ' + '; '.join(task.errors)
    # a lock that did not end as its verdict asked is never a passing board either
    if blocker := board_pending or ('' if task.ended_cleanly else 'board task ended with errors'):
        log_line(f'{name:25} BLOCKER: {blocker}; {ending}')
        rows.append((name, {hil_report.CLEANUP_PENDING_CELL: f'{hil_report.REPORT_CELL["fail"]} {blocker}; {ending}'},
                     None))
        err_count += 1
        board_wide_fail = True
    elif unrestored:
        log_line(f'{name:25} board not restored ({unrestored}): failed cleanup logged; {ending}')
    if previous_cleanup and rows:
        rows[0][1][hil_report.PREVIOUS_CLEANUP_CELL] = previous_cleanup
    return (name, err_count, [] if board_wide_fail else sorted(set(failed_tests)),
            rows, board_pci)


def _give_verdict(task, board: Board, parked: list, unrestored: str, exc: BaseException | None) -> None:
    """The battery's cleanup verdict, the board task's collector (the HIL contract's Reservation).
    A battery that raised `exc` is restored when its final park still succeeded (the run itself
    stays aborted by `exc`), and otherwise failed, the task naming `exc` after its detail. An
    openocd_esp operation interrupted without its Operation is cleanup_pending's: the provider lists
    each session and esptool child in its pending record before starting it."""
    if pending := cleanup_pending(board):
        task.failed(detail=pending, **pending_evidence(board, pending))
    elif exc is not None:
        if parked:
            task.restored(evidence='device/board_test park succeeded')
        else:
            task.failed(detail='board battery aborted')    # board_task names `exc` after it
    elif unrestored:
        task.failed(detail=f'board not restored: {unrestored}')
    elif skip_flash:
        task.clean()    # flashed nothing, so every operation ended leaves the board as found
    else:
        task.restored(evidence='device/board_test park succeeded')


def _board_battery(board: Board, parked: list) -> tuple:
    """The board's tests and its final park, under its task: (err_count, failed_tests,
    board_wide_fail, rows, why the board is not restored or ''). A successful park appends to
    `parked`, the one record of it, which outlives an exception raised past it."""
    name = board['name']
    global board_wedged
    test_list, skipped = _tests_for(board)
    for skip in skipped:
        log_line(f'{name:25} {skip:30} ... Skip')

    err_count = 0
    failed_tests = []
    board_wide_fail = False  # re-run the whole board, not a subset of its tests
    rows = []  # list of (row_label, {example: status}, duration) — one per build variant
    # a -t/-bt filtered run times only a subset; report no duration so an accumulate
    # re-run keeps the previous full-run value
    partial = bool(test_only) or name in board_test
    variants = hil_report.board_variants(board)

    if not skip_flash:
        # board_wedged does not outlive a cancelled or SIGKILLed run, but its D-state
        # testusb does, and the first flash would block on it (#4126)
        strays = usbtest.strays_on(board['uid'])
        if sessions := _surviving_sessions(board['uid']):
            # as _run_session latches it: no reset is known to free the session's held node
            held = f'{", ".join(sessions)} of an earlier run holds the device'
            board_wedged = f'{name}: {held}'
            log_line(f'{name:25} {held}')
            if not cleanup_pending(board):   # else board_pending's blocker charges it
                err_count += 1
        elif strays and (pending := cleanup_pending(board)):
            # a recovery entry other than openocd_esp resets without consulting the USJ's pending record.
            # Latched: the entry can end mid-battery, and every later flash would block on the unswept
            # stray; board_pending's blocker already charges the error
            board_wedged = f'{name}: stray testusb not swept: {pending}'
            log_line(f'{name:25} stray testusb not swept: {pending}')
        elif strays:
            sweep_out = io.StringIO()
            with redirect_stdout(sweep_out):
                board_wedged = usbtest.recover_strays(board, strays)
            log_line(f'{name:25} stray testusb: {compact_output(sweep_out.getvalue())}')
            if board_wedged:
                # no test runs to charge it, unlike a wedge test_device_usbtest latches
                err_count += 1

    prev_last = None  # last test of the previous variant: the variant boundary is an adjacency too
    for v in variants:
        vname = v['name']
        # Shuffle each (board, variant)'s run order: spreads batteries and flash churn
        # across the timeline instead of convoying, and surfaces order-dependent bugs.
        # Seeded for replay (HIL_SHUFFLE_SEED). Unique per-example PIDs re-enumerate
        # between examples; only the variant boundary can repeat one.
        run_list = list(test_list)
        if shuffle_seed is not None and len(run_list) > 1:
            random.Random(f'{shuffle_seed}:{name}:{vname}').shuffle(run_list)
            if run_list[0] == prev_last:
                run_list[0], run_list[-1] = run_list[-1], run_list[0]
        cells = {}
        final_tests = []
        # beside a pending cleanup no park may flash; the loop below skips every test instead
        if run_list and run_list[0] == prev_last and not skip_flash and not cleanup_pending(board):
            # Same example (same PID) still repeats across the boundary (a one-test
            # -bt run has nothing to swap with). Park on board_test first: it disables
            # the board's USB, so the next flash must re-enumerate to be seen.
            park_ec, park_status, _ = (
                test_example(board, vname, 'device/board_test') if _should_park(board, skip_flash)
                else (0, 'skip', None))
            if park_ec or park_status == 'skip':
                # Boundary not cleared: the previous variant may still be enumerated
                # under the same PID, so this variant's tests could pass against ITS
                # firmware. Skip them and record the boundary as the failure, so the
                # report matches the exit code instead of rendering all-green.
                # A 'skip' here has two very different causes: no board_test build, or
                # _should_park refusing to flash a WEDGED board. Reporting the latter as
                # a missing binary sends the operator hunting a build that exists.
                wedge_skip = park_status == 'skip' and bool(board_wedged)
                why = ('the board is wedged' if wedge_skip else
                       'no board_test binary' if park_status == 'skip' else
                       'park flash failed')
                log_line(f'{vname:40} {"same-PID boundary":30} {STATUS_FAILED}: not cleared ({why}); '
                         f'skipping {len(run_list)} test(s) on this variant')
                # the wedge already charged its own error through test_device_usbtest;
                # charging again would double-count one incident in the exit code
                if not wedge_skip:
                    err_count += 1
                cells[hil_report.BOUNDARY_CELL] = 'fail'
                # blaming run_list[0] would re-run an innocent test that then passes,
                # leaving the boundary unretested; re-run the whole board instead
                board_wide_fail = True
                # leave prev_last alone: the board still holds the previous variant's
                # firmware, so the next variant must attempt the park again
                run_list = []
        if run_list:
            prev_last = run_list[-1]
        t_variant = time.monotonic()
        for test in run_list:
            if cleanup_pending(board):
                cells[test] = f'{hil_report.REPORT_CELL["skip"]} cleanup pending'
                board_wide_fail = True
                continue
            if board_wedged:
                # Do NOT flash through a poisoned node: each attempt enumerates into
                # it, blocks uninterruptibly and leaves another stray behind. Report
                # the skip so the cell is not mistaken for a pass.
                cells[test] = f'{hil_report.REPORT_CELL["skip"]} board wedged'
                # ...and re-run the WHOLE board, like the boundary-failure path above:
                # these tests never executed, so naming them individually in the .failed
                # spec is not enough -- an --accumulate re-run that fixes only the wedged
                # test would merge a green cell over it and leave these skips standing
                # from the earlier attempt, forever, under a green job.
                board_wide_fail = True
                continue
            ec, status, metric = test_example(board, vname, test)
            err_count += ec
            cells[test] = metric if metric else ('fail' if status == 'final' else status)
            if status == 'final':
                final_tests.append(test)
            if ec > 0:
                failed_tests.append(test)
        if final_tests:
            cells[hil_report.FINAL_CELL] = ','.join(final_tests)
        if board_wedged:
            log_line(f'{vname:40} SKIPPING the rest of this board: {board_wedged}; '
                     f'flashing through the poisoned node would add a stray per test')
            cells[hil_report.WEDGED_CELL] = 'fail'
        dur = f'{time.monotonic() - t_variant:.0f}s' if run_list and not partial else None
        rows.append((vname, cells, dur))

    sv_capture = None   # (capture, error, flashed)
    try:
        if sysview_out and 'sysview' in board and \
                any(t.startswith(('device/', 'dual/')) for t in test_list):
            try:
                sv_capture = _sysview_capture(board, variants[0]['name'])
            except Exception as e:
                # optional: the board's tests, its park and its blocker check go on
                log_line(f'{name:25} SystemView capture raised {type(e).__name__}: {e}')
                sv_capture = None, f'{type(e).__name__}: {e}', True
    finally:
        # park: flash board_test last to disable the board's usb, after the capture too and when
        # it is interrupted; teardown, not a test, so it is not recorded in the report.
        park_error = None
        if _should_park(board, skip_flash):
            park_ec, park_status, _ = test_example(board, variants[0]['name'], 'device/board_test')
            if park_ec == 0 and park_status == 'pass':
                parked.append(True)
            park_error = ('park flash failed' if park_ec else
                          'no park (device/board_test) firmware' if park_status == 'skip' else None)
        elif sv_capture and sv_capture[2]:
            # the capture left the board wedged or a provider cleanup pending
            park_error = f'not parked: {_park_refusal(board)}'
    if sv_capture:
        capture, error, flashed = sv_capture
        try:
            # a capture that never flashed left the board as the tests did: its park is the run's own business
            sysview_ci.write_result(sysview_out, sysview_ci.capture_result(
                board, sysview_commit, capture, error, park_error=park_error if flashed else None,
                identity=sysview_identity))
        except Exception as e:
            log_line(f'{name:25} SystemView capture record not written: {type(e).__name__}: {e}')

    if parked:
        unrestored = ''
    elif board_wedged:   # failed whether or not this run flashed
        unrestored = park_error or f'not parked: the board is wedged: {board_wedged}'
    elif skip_flash and not park_error:
        unrestored = ''     # nothing flashed: no park owed
    else:
        unrestored = park_error or f'not parked: {_park_refusal(board)}'
    return err_count, failed_tests, board_wide_fail, rows, unrestored


# controller hints from previous runs: uid -> {'name', 'pci'}; 'pci' sets the dispatch order.
# PCI addresses are boot-stable, so the cache survives reboots and goes stale on re-cabling.
CONTROLLER_CACHE = Path.home() / '.cache' / 'tinyusb-hil' / 'controller_cache.json'


def controller_of(dev_dir: str):
    """PCI address of the host controller above a USB device's sysfs dir, or None."""
    m = re.findall(r'[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-9a-f]', os.path.realpath(dev_dir))
    return m[-1] if m else None


def schedule_boards(boards: list, pci_of_uid: dict) -> list:
    """Dispatch order: round-robin across host controllers so the load is spread over
    every controller from t=0 instead of one card's boards convoying at the head of the
    queue. Boards without a controller hint form their own bucket; config order is kept
    within a bucket.

    Spreads, never caps: 6 batteries on one controller and 5 behind one hub passed. Reconsider
    a limit on repeated case-time margin loss (passing-case secs in the captured usbtest JSON)
    or a concurrency-only failure, scoped to that controller, hub or case; recheck those peaks
    when the pool width or topology grows."""
    buckets = {}
    for b in boards:
        buckets.setdefault(pci_of_uid.get(b['uid'], '?'), []).append(b)
    return [b for grp in itertools.zip_longest(*buckets.values()) for b in grp if b is not None]


def _write_failed_spec(failed_fname: Path, report_dir: Path, mret: list) -> None:
    """Re-run spec: only the failed boards (-b), each restricted to its own failed tests
    (-bt); a board with failures but no test list re-runs entirely.

    Shared with the pool-guard path, which feeds it the boards that never reported. That
    path used to leave this unwritten -- and a fresh run has already unlinked it -- so
    build.yml's "Get re-run spec" step found nothing and the GitHub re-run repeated the
    whole fleet to find the one board that wedged."""
    parts = ['--accumulate']
    for name, err, fts, *_ in mret:
        if err > 0:
            parts.append(f'-b {name}')
            if fts:
                parts.append(f'-bt {name}:{",".join(fts)}')
    if len(parts) > 1:  # build-only failures have no boards to re-run
        report_dir.mkdir(parents=True, exist_ok=True)
        with failed_fname.open('w') as f:
            f.write(' '.join(parts))
    else:
        failed_fname.unlink(missing_ok=True)


class PoolGuardExpired(Exception):
    """The run's deadline passed with boards unfinished; what finished is in run_boards' `out`."""


# seconds a stopped board process gets for its interrupt path before the run reports without it; CI sets
# it inside the runner's SIGINT window so the report is written before the step is killed
STOP_GRACE_S = hil_util.pos_int_env('HIL_STOP_GRACE_S', 60)
_left_running: list = []   # board processes still running past their stop grace (_exit_past_left_boards)


def _board_process(board: Board, rfd: int, wfd: int, lock, seed) -> None:
    """One board, in a process of its own: writes (True, row) or (False, the exception test_board
    raised) to `wfd` as one frame (_RESULT_HEADER, then its pickle). An interrupt writes nothing;
    the process just ends after the task's interrupt path."""
    global print_lock, shuffle_seed
    os.close(rfd)
    print_lock, shuffle_seed = lock, seed
    for sig in _INTERRUPTS:
        if signal.getsignal(sig) is not signal.SIG_IGN:   # a run started with SIGINT ignored keeps it so
            signal.signal(sig, _interrupt_once)
    _die_with_parent()
    # forked with them blocked (_interrupts_blocked): one sent meanwhile lands here, before any board access
    signal.pthread_sigmask(signal.SIG_UNBLOCK, _INTERRUPTS)
    try:
        result = (True, test_board(board))
    except Exception as e:  # noqa: BLE001 - main's abort path names it
        result = (False, e)
    try:
        payload = pickle.dumps(result)
    except Exception as e:  # noqa: BLE001 - an exception that does not pickle
        unpicklable = f'{type(result[1]).__name__}: {result[1]} ({type(e).__name__}: {e})'
        payload = pickle.dumps((False, RuntimeError(unpicklable)))
    frame = memoryview(_RESULT_HEADER.pack(len(payload)) + payload)
    while frame:
        frame = frame[os.write(wfd, frame):]
    os.close(wfd)


_RESULT_HEADER = struct.Struct('!Q')   # a board's result frame: its pickle's length


def _frame_result(frame: bytes):
    """The result a board's whole frame holds; None for a frame cut short (the board died) or torn."""
    if len(frame) < _RESULT_HEADER.size:
        return None
    (size,) = _RESULT_HEADER.unpack_from(frame)
    if len(frame) != _RESULT_HEADER.size + size:
        return None
    try:
        return pickle.loads(frame[_RESULT_HEADER.size:])
    except Exception as e:  # noqa: BLE001 - a torn result loses the board's row, not the run's bookkeeping
        print(f'warning: board result unreadable: {type(e).__name__}: {e}', flush=True)
        return None


def _aborted_row(board: Board, cell: str) -> tuple:
    """A failed row for a board its battery gave none for: `cell` on every variant."""
    return (board['name'], 1, [], [(v['name'], {hil_report.RUN_ABORTED_CELL: cell}, None)
                                   for v in hil_report.board_variants(board)], None)


def _died_row(board: Board, exitcode) -> tuple:
    """The failed row of a board whose process ended without sending one."""
    how = f'killed by {signal.Signals(-exitcode).name}' if exitcode and exitcode < 0 else f'exit code {exitcode}'
    cell = f'{hil_report.REPORT_CELL["fail"]} board process died ({how})'
    log_line(f'{board["name"]:25} {cell}')
    return _aborted_row(board, cell)


class _BoardProcess:
    """A started board process and its result pipe, read without ever blocking: `frame` collects
    what it wrote, `result` is the result that frame holds once the process ended (None for a
    process that ended without a whole one)."""

    def __init__(self, board: Board, lock, seed):
        self.board, self.frame, self.result = board, bytearray(), None
        self.fd, wfd = os.pipe()
        try:
            self.proc = _mp.Process(target=_board_process, args=(board, self.fd, wfd, lock, seed),
                                    name=f'board-{board["name"]}', daemon=True)
            self.proc.start()
        finally:
            os.close(wfd)   # the process holds the only write end: its EOF is the process's end
        os.set_blocking(self.fd, False)

    def waitables(self) -> list:
        return [self.proc.sentinel] + ([self.fd] if self.fd is not None else [])

    def ended(self, ready) -> bool:
        """Reads what the pipe holds now; True once the process ended, its result taken. Safe to
        call again after an interrupt anywhere in it."""
        if self.fd is not None and (self.fd in ready or self.proc.sentinel in ready):
            eof = False
            try:
                while chunk := os.read(self.fd, 1 << 16):
                    self.frame += chunk
                eof = True
            except BlockingIOError:
                pass
            finally:
                if eof or self.proc.sentinel in ready:   # ended: what it left in the pipe is all there is
                    fd, self.fd = self.fd, None
                    os.close(fd)
                    self.result = _frame_result(self.frame)
        if self.fd is not None or self.proc.sentinel not in ready:
            return False
        self.proc.join()
        return True


def run_boards(boards: list, deadline: float, out: list, seed: str) -> None:
    """Each board in a fresh process forked from this (main) thread, at most os.cpu_count() at
    once, started in `boards` order; their rows are appended to `out` as their processes end. A
    board process that ends without a row is a failed row naming its exit at once.

    Raises PoolGuardExpired when `deadline` passes with boards unfinished, and re-raises a board's
    exception; on any way out, the boards still running are stopped first (_stop_boards), so
    `out` also holds a row sent while they stopped.

    A fresh process per board makes cross-board contamination structural rather than dependent
    on every module global being reset by hand (board_wedged, _current_fw, hil_flash's warn-once
    sets); the extra fork is noise against a flash+test cycle."""
    lock, queued, live = _mp.Lock(), list(boards), []
    try:
        while queued or live:
            left = deadline - time.monotonic()
            if left <= 0:
                raise PoolGuardExpired()
            while queued and len(live) < (os.cpu_count() or 1):
                with _interrupts_blocked():
                    live.append(_BoardProcess(queued.pop(0), lock, seed))
            ready = multiprocessing.connection.wait([w for b in live for w in b.waitables()], timeout=left)
            with _interrupts_blocked():   # a signal lands once `live` and `out` agree on what ended
                for b in [b for b in live if b.ended(ready)]:
                    live.remove(b)
                    if b.result is None:
                        out.append(_died_row(b.board, b.proc.exitcode))
                    elif not b.result[0]:
                        raise b.result[1]
                    else:
                        out.append(b.result[1])
    finally:
        _stop_boards(live, out)


def _stop_boards(live: list, out: list) -> None:
    """SIGTERM each board process still running and wait up to STOP_GRACE_S for them; a row one
    sends meanwhile is kept. A process outliving the grace is named and left in _left_running to
    end on its own: never killed in its cleanup."""
    with _interrupts_ignored():
        try:
            for b in live:
                if b.proc.exitcode is None:
                    b.proc.terminate()
            deadline = time.monotonic() + STOP_GRACE_S
            while live and (left := deadline - time.monotonic()) > 0:
                ready = multiprocessing.connection.wait([w for b in live for w in b.waitables()], timeout=left)
                for b in [b for b in live if b.ended(ready)]:
                    live.remove(b)
                    if b.result and b.result[0]:
                        out.append(b.result[1])
        finally:
            for b in live:
                print(f'warning: {b.board["name"]} board process {b.proc.pid} still running '
                      f'{STOP_GRACE_S}s after SIGTERM; left to end on its own', flush=True)
            _left_running.extend(live)


def _exit_past_left_boards(code: int, why: str = '') -> None:
    """With a board process past its stop grace, exit now, the report written: multiprocessing
    joins its children at interpreter exit without bound, which would hang this run on the board's
    cleanup. The board ends on its own (its SIGTERM is latched: _interrupt_once)."""
    if not _left_running:
        return
    if why:
        print(why, file=sys.stderr)
    print(f'exiting {code} past board process(es) still running: '
          + ', '.join(f'{b.board["name"]} (pid {b.proc.pid})' for b in _left_running), flush=True)
    sys.stderr.flush()
    os._exit(code)


def _park_refusal(board: Board) -> str:
    """Why _should_park() refuses, for a caller that reports it."""
    return ('--skip-flash' if skip_flash else f'the board is wedged: {board_wedged}' if board_wedged else
            cleanup_pending(board))


# what a SystemView capture leaves of the pool guard besides its own bound and the park's: the board's
# report rows and the drain's report write
SYSVIEW_MARGIN_S = 60


def park_bound_s() -> float:
    """Worst-case seconds of the final park, test_example(device/board_test): per attempt the Reset_TT helper,
    the flash and its DAP rescue, each at its timeout plus the REAP_GRACE spent when killed, and the retry sleep."""
    return max_retry * (hil_tt.HELPER_TIMEOUT + hil_util.REAP_GRACE
                        + 2 * (hil_util.CMD_TIMEOUT + hil_util.REAP_GRACE) + 1)


def _named_flasher(entry) -> str | None:
    """The flasher name of a roster entry agentrc's registry refused: its registered probe's,
    else its own; None when neither is known (an unregistered probe)."""
    if not isinstance(entry, dict):
        return None
    probe = entry.get('probe')
    reg = hil_util.hil_boards().registry().get(probe) if isinstance(probe, str) else None
    flasher = (reg or entry).get('flasher')
    return flasher.get('name') if isinstance(flasher, dict) else None


def _sysview_entry_problem(sv) -> str | None:
    """Why a roster "sysview" entry cannot be captured, None when it can."""
    if not isinstance(sv, dict):
        return 'not an object'
    if not isinstance(sv.get('example'), str) or not sv['example']:
        return 'no "example"'
    w = sv.get('workload')
    if not isinstance(w, str) or w not in sysview_ci.WORKLOADS:
        return f'"workload" {w!r} is not one of {", ".join(sysview_ci.WORKLOADS)}'
    d = sv.get('duration_s')
    # json.load reads NaN and Infinity
    if isinstance(d, bool) or not isinstance(d, (int, float)) or not 0 < d < math.inf:
        return f'"duration_s" {d!r} is not a finite positive number of seconds'
    return None


def _sysview_capture(board: Board, park_variant: str) -> tuple:
    """(capture, error, flashed): capture_result's capture and error for this board's roster SystemView capture, run under the board lock;
    test_board parks after it. Refused, without flashing, where the park would be (_should_park), with no park image
    to restore the board with, or when the capture and park may not finish before the pool guard, whose abort would
    void the whole run's report."""
    name = board['name']
    why = None
    if not _should_park(board, skip_flash):
        why = _park_refusal(board)
    elif not hil_flash.find_firmware(park_variant, 'device/board_test', board['flasher']['name']):
        why = 'no park (device/board_test) firmware to restore the board with'
    else:
        need = sysview_ci.capture_bound_s(board) + park_bound_s() + SYSVIEW_MARGIN_S
        if pool_deadline is not None and pool_deadline - time.monotonic() < need:
            why = f'less than the {need:.0f} s the capture and park may take is left before the pool guard'
    if why:
        log_line(f'{name:25} SystemView capture skipped: {why}')
        return None, f'skipped: {why}', False
    fw, manifest, err = sysview_ci.find_capture_firmware(board, sysview_head)
    if err:
        log_line(f'{name:25} SystemView capture: {err}')
        return None, err, False
    capture, err = sysview_ci.capture_one(board, fw, manifest, sysview_out)
    log_line(f'{name:25} SystemView capture: {err or "captured"}')
    return capture, err, True


def _should_park(board: Board, skip_flash: bool) -> bool:
    """Flash the teardown park (device/board_test, to switch the DUT's USB off)?

    Not on a wedged board. The latch has just skipped every remaining test precisely
    because flashing through a D-state-held node blocks, survives SIGKILL and leaves a
    stray -- and the park is a flash like any other. test_example's own guard does not stop
    it either: that one only suppresses RETRIES, and the park is always attempt 0. Nor beside
    what an openocd_esp operation left not proven ended (cleanup_pending).
    """
    return not skip_flash and not board_wedged and not cleanup_pending(board)


def _read_controller_cache() -> dict:
    """uid -> entry. Best effort: a missing, hand-edited or torn cache costs dispatch
    ORDER, never the run."""
    try:
        with CONTROLLER_CACHE.open() as f:
            loaded = json.load(f)
    except (OSError, ValueError):
        return {}
    if not isinstance(loaded, dict):
        return {}
    return {k: v for k, v in loaded.items() if isinstance(v, dict)}


def _load_controller_hints() -> dict:
    """uid -> pci, for scheduling."""
    return {uid: h['pci'] for uid, h in _read_controller_cache().items() if h.get('pci')}


def _save_controller_hints(mret: list, uid_of: dict) -> None:
    """Fold this run's PCI resolutions back into the cache, atomically.

    Merge-on-write: another HIL job (the esp split) may have finished since our startup
    read, so re-read the cache and overlay only this run's boards. A board whose
    controller was not learned this run keeps its cached one.
    """
    merged = _read_controller_cache()
    for name, _, _, _, pci in mret:
        uid = uid_of.get(name)
        if uid is not None:
            merged[uid] = {'name': name, 'pci': pci or merged.get(uid, {}).get('pci')}
    CONTROLLER_CACHE.parent.mkdir(parents=True, exist_ok=True)
    tmp = CONTROLLER_CACHE.with_suffix('.json.tmp')
    with tmp.open('w') as f:
        json.dump(merged, f, indent=1, sort_keys=True)
    tmp.replace(CONTROLLER_CACHE)


def _abort_report(reason: str, mret: list, config_boards: list, failed_fname: Path,
                  report_dir: Path, fresh: bool,
                  cell: str = hil_report.RUN_ABORTED_CELL) -> None:
    """Keep what finished, name what did not, and get a report on disk. Never raises.

    Every abort path -- the pool guard expiring, a board raising, the run interrupted -- needs this,
    and in this order. The re-run spec goes FIRST: a fresh run already unlinked it, and
    leaving it unwritten is what made a GitHub re-run repeat the whole fleet. Only the
    boards that never reported go in it.

    The report follows, before anything that can block, and the caller raises afterwards.
    When accumulate_report itself fails -- an unwritable report dir, a torn JSON -- the
    fallback marks the boards that never reported with `cell`, or the artifact upload
    would find nothing and the sticky PR comment keep the previous push's green table
    under a red job.
    """
    stuck = [b['name'] for b in config_boards if b['name'] not in {r[0] for r in mret}]
    # main() seeds mret with the boards check_build.py refused; they never ran
    refused = [r[0] for r in mret if any(c.get(hil_report.RUN_ABORTED_CELL) == hil_report.BUILD_REFUSED
                                         for _, c, _ in r[3])]
    try:
        _write_failed_spec(failed_fname, report_dir,
                           [(n, 1, [], None, None) for n in stuck]
                           + [r for r in mret if r[1] > 0])
    except Exception as werr:  # noqa: BLE001 - it mkdir()s and open()s the very report dir
        # the fallback below is FOR an unwritable/root-owned report dir; letting the spec
        # raise here replaces the caller's RuntimeError, so the operator never sees the
        # 'pool timed out' line and no report is written at all
        print(f'warning: re-run spec failed: {type(werr).__name__}: {werr}', flush=True)
    banner = (f"**HIL run {reason}.** {len(mret) - len(refused)} board(s) below finished "
              f"and are this run's; {len(stuck)} never reported and are NOT in the table: "
              f"{', '.join(stuck)}. The re-run spec covers those"
              + (f", and the {len(refused)} whose build check_build.py refused: "
                 f"{', '.join(refused)}" if refused else '') + ".\n")
    termination = 'timeout' if cell == hil_report.POOL_TIMEOUT_CELL else 'aborted'
    try:
        hil_report.accumulate_report(mret, report_dir, fresh, '', caveat=banner, termination=termination)
        return
    except Exception as rerr:  # noqa: BLE001 - the caller's raise must still happen
        print(f'warning: partial report failed: {type(rerr).__name__}: {rerr}'
              + '; falling back to the board list', flush=True)
    try:
        # the CELL names the cause: a board the pool guard never reached did not
        # "pool-timeout", and marking it so sends the reader after a guard that did not fire
        hil_report.write_timeout_report(
            report_dir, [b for b in config_boards if b['name'] in stuck], banner, cell)
    except Exception as re2:  # noqa: BLE001
        print(f'warning: fallback report failed too: {type(re2).__name__}: {re2}',
              flush=True)


def main() -> None:
    """
    Hardware test on specified boards
    """
    global verbose
    global test_only
    global board_test
    global max_retry
    global skip_flash
    global sysview_out, sysview_head, sysview_commit, sysview_identity, pool_deadline

    duration = time.time()

    parser = hil_args.build_parser()
    args = parser.parse_args()
    if args.retry < 1:
        # 0 would make every test loop body never run: all-red cells, exit 0
        parser.error('--retry must be >= 1')

    config_file = Path(args.config_file)
    boards = args.board
    verbose = args.verbose
    hil_util.verbose = args.verbose
    test_only = args.test_only
    for entry in args.board_test:
        bname, _, tnames = entry.partition(':')
        if not bname or not tnames:
            parser.error(f'invalid --board-test value: {entry!r} (expected BOARD:test1,test2)')
        board_test[bname] = [t for t in tnames.split(',') if t]
    hil_flash.build_dir = args.build_dir
    max_retry = args.retry
    skip_flash = args.skip_flash
    if args.sysview_out:
        os.makedirs(args.sysview_out, exist_ok=True)
        sysview_out = os.path.abspath(args.sysview_out)
        sysview_head = sysview_ci._git_commit(hil_util.TINYUSB_ROOT)
        sysview_commit = sysview_head[:9] if sysview_head != 'unknown' else sysview_head
        sysview_identity = sysview_ci.checkout_identity(hil_util.TINYUSB_ROOT)

    # if config file is not found, try to find it in the same directory as this script
    if not config_file.exists():
        config_file = Path(__file__).resolve().parent / config_file
    with config_file.open() as f:
        config = cast(HilConfig, json.load(f))

    if len(boards) == 0:
        config_boards = list(config['boards'])
    else:
        unknown = [b for b in boards if b not in {e['name'] for e in config['boards']}]
        if unknown:
            # exiting 0 with 'No tests were run.' would read as a green HIL run
            print(f'ERROR: board(s) not in {config_file.name}: {", ".join(unknown)}')
            sys.exit(1)
        config_boards = [e for e in config['boards'] if e['name'] in boards]
    # each board's flasher and flasher_recover are agentrc's, by its probe (`hil` skill, Board
    # registry): resolved for the boards this run touches only, as the roster checks below,
    # and refused through _config_abort, which invalidates the previous report. A refused entry
    # is this run's only when the flasher filter selects the flasher it names; one naming none
    # (an unregistered probe) falls to the runs without --flasher.
    def _selected(flasher_name) -> bool:
        return flasher_name not in args.exclude_flasher and (not args.flasher or flasher_name in args.flasher)
    resolve_errors = []
    try:
        # an unreadable registry names no probe board's flasher: abort every leg on it, not filter them out
        hil_util.hil_boards().registry()
        selected = []
        for e in config_boards:
            try:
                resolved = hil_util.hil_boards().resolve(e)
            except ValueError as err:
                if _selected(_named_flasher(e)):
                    resolve_errors.append(str(err))
                    # the report's selection is by name: a nameless entry is in the refusal only
                    if isinstance(e, dict) and isinstance(e.get('name'), str):
                        selected.append(e)
            else:
                if _selected(resolved['flasher']['name']):
                    if 'dev_attached' in resolved.get('tests', {}):
                        resolve_errors.append(f'{resolved["name"]}: tests.dev_attached is now the entry\'s top-level '
                                              f'dev_attached, agentrc\'s board registry\'s for a registered board')
                    selected.append(resolved)
        config_boards = selected
    except (ImportError, ValueError) as e:
        resolve_errors = [str(e)]
        config_boards = [b for b in config_boards if isinstance(b, dict) and isinstance(b.get('name'), str)]

    # The report sidecar and the .failed re-run spec live in report_dir (CI keys it by run
    # id: persistent across attempts, private to one run)
    report_dir = Path(os.environ.get('HIL_REPORT_DIR', '.'))
    # this run's report attempt, before anything below replaces the report there: the one it
    # replaces is archived first, and an unknown schema or version is never overwritten
    try:
        hil_report.start_attempt(report_dir, args.accumulate, config_file, [b['name'] for b in config_boards])
    except Exception as e:  # noqa: BLE001 - hil_report_core.ReportError: refused, nothing changed
        print(f'ERROR: cannot begin the report in {report_dir}: {e}', flush=True)
        sys.exit(1)

    # fail roster misconfigurations before the first flash cycle -- but only for boards
    # this run actually touches: one bad roster entry must not abort other runs' subsets
    def _config_abort(msg: str):
        # loud AND leaving evidence, like the no-boards branch below: exiting with no
        # report at all lets the PR comment keep the previous push's stale table
        print(f'ERROR: {msg}', flush=True)
        hil_report.mark_report_aborted(report_dir, f'config error: {msg}', fresh=not args.accumulate)
        sys.exit(1)

    if resolve_errors:
        _config_abort(f'{config_file.name}: {"; ".join(dict.fromkeys(resolve_errors))}')
    for e in config_boards:
        try:
            hil_report.board_variants(e)
        except ValueError as err:
            # here, not in a board process after other boards have started flashing
            _config_abort(str(err))
    # the capture and its record read these unchecked: a gap would cost the board its sysview record
    bad_sysview = dict.fromkeys(f'{e["name"]}: {why}' for e in config_boards if 'sysview' in e
                                and (why := _sysview_entry_problem(e['sysview'])))
    if bad_sysview:
        _config_abort(f'"sysview" entry refused: {"; ".join(bad_sysview)}')
    bad_logger = [e['name'] for e in config_boards if e.get('logger') not in (None, 'rtt')]
    if bad_logger:
        # only the exact string activates RTT handling; anything else would silently
        # mean VCOM and reproduce the misleading 'No serial device found' failure
        _config_abort(f'unknown "logger" value (only "rtt" is supported): {", ".join(bad_logger)}')
    bad_rtt = [e['name'] for e in config_boards
               if e.get('logger') == 'rtt' and e['flasher']['name'].lower() != 'jlink']
    if bad_rtt:
        # JlinkRtt speaks JLinkExe only (the OpenOCD RTT route is manual — rtt skill)
        _config_abort(f'"logger": "rtt" needs a jlink flasher: {", ".join(bad_rtt)}')
    bad_pyocd = [e['name'] for e in config_boards if hil_flash.unfiltered_pyocd(e)]
    if bad_pyocd:
        _config_abort(f'a pyocd flasher needs a uid and one "vid_pid" pair (e.g. "0x1fc9 0x0090"): '
                      f'{", ".join(bad_pyocd)}')
    # the provider's admission (uid, args, no vid_pid), so a bad entry fails here, not mid-run
    bad_esp = dict.fromkeys(f'{e["name"]}: {why}' for e in config_boards for f in hil_flash.flashers(e, 'openocd_esp')
                            if (why := hil_flash.openocd_esp_entry_problem(f)))
    if bad_esp:
        _config_abort(f'openocd_esp flasher refused: {"; ".join(bad_esp)}')
    # once, here: the forked workers inherit the answer, and a broken esptool fails no board's flash
    if not skip_flash and any(e['flasher']['name'].lower() == 'esptool' for e in config_boards):
        try:
            hil_flash.esptool_runtime()
        except RuntimeError as err:
            _config_abort(f'esptool refused: {err}')
    rtt_no_logger_def = [e['name'] for e in config_boards
                         if e.get('logger') == 'rtt'
                         and any('LOGGER=rtt' not in v['defines'] for v in hil_report.board_variants(e))]
    if rtt_no_logger_def:
        # a prebuilt cmake-build-<board> configured with -DLOGGER=rtt is a legitimate
        # build path the roster need not describe, so warn there -- but when this run is
        # responsible for the firmware (--build, or CI where the hil-build job compiled
        # the artifact from these same defines) the flashed image is UART-logger and every
        # test times out as 'the target produced nothing'. An always-on define is
        # expressed as a single self-named variant (see the Board comment).
        msg = (f'"logger": "rtt" board has a variant without LOGGER=rtt in its defines '
               f'({", ".join(rtt_no_logger_def)})')
        if args.build or agentrc.ci():
            _config_abort(f'{msg} -- the firmware built for this run cannot serve the '
                              f'configured RTT console')
        print(f'warning: {msg} -- fine for prebuilt example sets, wrong for --build/CI '
              f'builds', flush=True)
    if not config_boards:
        # same reason the unknown -b board exits 1: 'No tests were run.' with rc 0 reads as
        # a green HIL leg, so a roster edit emptying a leg's filter stops testing silently
        msg = (f'No boards left after the flasher filter (--flasher '
               f'{args.flasher or "-"}, --exclude-flasher {args.exclude_flasher or "-"})')
        print(msg, flush=True)
        # loud AND leaving evidence: exiting with no report at all lets the PR comment
        # keep the previous push's stale table under a red job
        # fresh must be threaded through: this runs BEFORE the `if fresh:` wipe below, so
        # defaulting it here wiped an --accumulate run's accumulated rows -- the exact
        # regression the parameter exists to prevent.
        hil_report.mark_report_no_boards(report_dir, msg, fresh=not args.accumulate)
        sys.exit(1)

    build_err = 0
    # result tuples for the boards whose build check_build.py refused: reported and put in
    # the re-run spec like any failed board, or an --accumulate run keeps their old green rows
    refused_rows = []
    if args.build:
        if hil_flash.build_dir != 'cmake-build':
            print(f'warning: --build writes into cmake-build/, but -B is {hil_flash.build_dir!r}; '
                  f'tests will not find the freshly built firmware')
        print('-' * 30)
        print(f'Build phase: {len(config_boards)} board(s)')
        print('-' * 30)
        refused = []
        for board in config_boards:
            nfail, built = build_board(board, config_file.resolve())
            if built:
                build_err += nfail
            else:
                refused.append(board['name'])
                refused_rows.append(_aborted_row(board, hil_report.BUILD_REFUSED))
        print('-' * 30)
        print(f'Build phase done: {build_err + len(refused)} failed')
        print('-' * 30)
        if refused:
            # a refused board's folders still hold the firmware the build contract would not
            # build over; flashing it would test a configuration nobody asked for
            config_boards = [b for b in config_boards if b['name'] not in refused]
            if not config_boards:
                msg = f'No boards left: check_build.py refused every build ({", ".join(refused)})'
                print(msg, flush=True)
                # the partial-refusal report and re-run spec, not mark_report_no_boards: that
                # left an --accumulate run's green rows and a stale .failed standing
                _write_failed_spec(report_dir / (config_file.name + '.failed'), report_dir,
                                   refused_rows)
                scoped = sorted(set(args.board) | set(board_test))
                try:
                    hil_report.accumulate_report(
                        refused_rows, report_dir, not args.accumulate,
                        f'{len(scoped)} board(s) — {", ".join(scoped)}' if scoped else '',
                        caveat=f'**HIL run aborted: {msg}.**\n', termination='aborted')
                except Exception as e:
                    hil_report.withdraw(report_dir, e)
                    raise
                sys.exit(min(len(refused_rows), 125))
            print(f'not testing {", ".join(refused)}: check_build.py refused the build', flush=True)

    # A full run starts fresh; a re-run (--accumulate, which .failed always starts with)
    # merges so already-passed boards survive. -bt alone is not a re-run marker.
    failed_fname = report_dir / (config_file.name + '.failed')
    fresh = not args.accumulate

    seed = os.getenv('HIL_SHUFFLE_SEED') or str(int(time.time()))
    log_line(f'test-order shuffle seed: {seed} (HIL_SHUFFLE_SEED={seed} to replay); '
             f'enum timeout first/retry: {ENUM_TIMEOUT}/{ENUM_TIMEOUT_RETRY}s '
             f'(host {HOST_ENUM_TIMEOUT}/{HOST_ENUM_TIMEOUT_RETRY}s); '
             # all three are env-tunable, so a run that dies on the guard is otherwise
             # unattributable from the log alone
             f'pool guard: {POOL_TIMEOUT}s')

    config_boards = schedule_boards(config_boards, _load_controller_hints())
    log_line('dispatch order: ' + ', '.join(b['name'] for b in config_boards))

    if fresh:
        # archived by start_attempt; a run that dies before its first write must not leave
        # the previous attempt's pair published as its own
        report_dir.mkdir(parents=True, exist_ok=True)
        for f in (hil_report.REPORT_JSON, hil_report.REPORT_MD):
            (report_dir / f).unlink(missing_ok=True)
        failed_fname.unlink(missing_ok=True)
    pool_deadline = time.monotonic() + POOL_TIMEOUT
    mret = list(refused_rows)
    with _sigterm_as_interrupt():
        try:
            run_boards(config_boards, pool_deadline, mret, seed)
            # a fresh run unlinked the previous spec and report: a signal from here waits for their replacements
            unblocked = signal.pthread_sigmask(signal.SIG_BLOCK, _INTERRUPTS)
        except PoolGuardExpired:
            # a signal raised here would escape this clause past the report and the bounded exit
            with _interrupts_ignored():
                _abort_report(f'aborted: worker pool timed out after {POOL_TIMEOUT}s',
                              mret, config_boards, failed_fname, report_dir, fresh,
                              cell=hil_report.POOL_TIMEOUT_CELL)
                _exit_past_left_boards(1, f'HIL worker pool timed out after {POOL_TIMEOUT}s')
            raise RuntimeError(f'HIL worker pool timed out after {POOL_TIMEOUT}s')
        except Exception as e:
            # A board RAISED something no per-test handler guards: `mret` already holds every
            # board that finished, so keep those rows and name only the ones still in flight.
            with _interrupts_ignored():
                _abort_report(f'aborted: a worker raised {type(e).__name__}: {e}',
                              mret, config_boards, failed_fname, report_dir, fresh)
                _exit_past_left_boards(1, f'{type(e).__name__}: {e}')
            raise
        except KeyboardInterrupt as e:
            sig = signal.Signals(getattr(e, 'signum', signal.SIGINT))
            with _interrupts_ignored():
                _abort_report(f'interrupted by {sig.name}', mret, config_boards, failed_fname,
                              report_dir, fresh)
            _exit_past_left_boards(128 + sig)
            sys.exit(128 + sig)

    try:
        err_count = build_err + sum(e[1] for e in mret)
        _write_failed_spec(failed_fname, report_dir, mret)

        # refresh controller hints with the pci each board resolved this run
        try:
            ran = mret[len(refused_rows):]   # the refused rows lead mret and never ran
            uid_of = {b['name']: b['uid'] for b in config['boards']}
            if PROFILE:
                # debug snapshot of this run's resolutions only; the cache also keeps old ones
                report_dir.mkdir(parents=True, exist_ok=True)
                with (report_dir / 'hil_profile_ctrl.json').open('w') as f:
                    json.dump({uid_of[r[0]]: r[4] for r in ran if r[4]}, f, indent=1, sort_keys=True)
            _save_controller_hints(ran, uid_of)
        except Exception as e:
            # best effort: the cache only orders the next run, nothing here is worth the report
            print(f'warning: cannot persist controller hints to {CONTROLLER_CACHE}: '
                  f'{type(e).__name__}: {e}')

        # board x test result matrix -> hil_report.md (accumulates across re-runs) + stdout.
        # -b/-bt means a filtered run (PR selection or a re-run spec): say so, or the report
        # looks exactly like a full run that happened to be small
        scoped = sorted(set(args.board) | set(board_test))
        scope = f'{len(scoped)} board(s) — {", ".join(scoped)}' if scoped else ''
        try:
            report = hil_report.accumulate_report(mret, report_dir, fresh, scope)
        except Exception as e:
            hil_report.withdraw(report_dir, e)
            raise
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, unblocked)   # a signal sent meanwhile lands here
    print()
    print(report)
    print(f'\nReport written to {(report_dir / hil_report.REPORT_MD).resolve()}')

    duration = time.time() - duration
    print()
    print("-" * 30)
    print(f'Total failed: {err_count} in {duration:.1f}s')
    print("-" * 30)
    # Same clamp: exit status is a byte either way, so 256 failures would report green.
    sys.exit(min(err_count, 125))


if __name__ == '__main__':
    main()
