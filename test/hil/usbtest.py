#!/usr/bin/env python3
"""Run the Linux kernel usbtest/testusb battery against a TinyUSB usbtest device.

Device firmware: examples/device/usbtest (VID:PID 0525:a4a0, Gadget Zero). The firmware
advertises its capability tier in bcdDevice low byte; the battery is selected
accordingly (see examples/device/usbtest/README.md).

Requires: usbtest kernel module (CONFIG_USB_TEST), testusb binary (built from
kernel tools/usb/testusb.c), write access to the device's usbfs node
(tools/88-tinyusb.rules).

Driver loading and binding, the bounded testusb case run and its verdict, and the
upstream host controller check are agentrc's hil_usbtest (helper/agentrc.py);
this script picks the battery and its options, and owns the recovery and the report. A case
gated off by the driver's capability profile (or an in-kernel parameter check) is NOTRUN,
reported as a failure since every case in the selected battery is expected to run.

Gadget Zero's id is in usbtest's static table, so usbtest binds it by itself with that
capability profile (autoconf + ctrl_out + iso + intr) on any kernel; usbtest has no new_id
since 6.12.108. autoconf is also what enables bulk endpoint discovery; the capability flags
only unlock cases, they don't require the endpoints to exist.
"""

import argparse
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from contextlib import redirect_stdout
from pathlib import Path

sys.path.append(os.path.dirname(os.path.abspath(__file__)))  # PYTHONSAFEPATH drops it
from helper import agentrc  # noqa: E402

hil_usbtest = agentrc.load_file('skills/hil/scripts/hil_usbtest.py')

VID = '0525'
PID = 'a4a0'
CONNECT_TIMEOUT = hil_usbtest.CONNECT_TIMEOUT

# Quirk flags advertised in bcdDevice bits 4-7 (tier is bits 0-3), see usb_descriptors.h.
# Each flag maps to the cases the silicon cannot pass at the link speed it names.
QUIRK_SKIPS = {
    0x10: ('5000', (14, 21), 'EP0 OUT data stages with wLength % 4 == 1 intermittently dropped at 5 Gbps (silicon erratum)'),
    0x20: ('5000', (13,), 'halted EP answers a single STALL at 5 Gbps (silicon limitation)'),
}
RECOVER_FLASH_TIMEOUT = 90  # bound on the post-hang reflash; typical flash is 10-20s
RECOVER_RESET_TIMEOUT = 30  # bound on the post-hang probe reset; jlink ResetTarget ~130ms, stlink --rst --go ~100ms
RECOVER_SETTLE = 5          # after the recovery step, to let a freed ioctl unwind
# How long a HUNG case is watched before it counts as a wedge. HUNG only says the kill was
# not reaped within 5 s; a finite hold on the DUT's device lock looks the same and is reaped
# once it ends. Reserved on every HUNG path, recovery or not.
WEDGE_CONFIRM_S = 30
RECOVER_REAP = 5            # after the settle: a freed testusb reaps within this
# The unbounded work around the recovery step: json.loads of the roster entry, the child's
# first `import hil_flash`, convoy_safe, the BUDGET back-fill and the JSON print. Without
# it the reserve equals its own worst case exactly, and HIL_CMD_TIMEOUT and
# HIL_USBTEST_BATTERY_BUDGET are both env-overridable -- any of them moving up puts
# run_cmd's killpg back inside the reflash, orphaning the flasher on the probe.
RECOVER_OVERHEAD = 40


def recovery_reserve(flasher: dict) -> int:
    """Seconds this flasher's post-hang recovery can spend: the confirmation window, ONE
    bounded step (a probe reset where the flasher has one, else a reflash) plus run_cmd's
    post-SIGKILL reap, the settle and the reap check after it, and the overhead above.
    The caller's outer kill must sit past this or it lands mid-step and orphans the flasher
    on the probe."""
    import hil_flash
    name = (flasher.get('name') or '').lower()
    step = RECOVER_RESET_TIMEOUT if hil_flash.reset_primitive(name) else RECOVER_FLASH_TIMEOUT
    if name == 'openocd_esp':
        step += _hu().openocd_esp().CLEANUP_TIMEOUT    # its timeout bounds init; reset run and shutdown get this on top
    return (WEDGE_CONFIRM_S + step + _hu().REAP_GRACE + RECOVER_SETTLE + RECOVER_REAP
            + RECOVER_OVERHEAD)


HELPER_TIMEOUT = hil_usbtest.HELPER_TIMEOUT   # the root helpers' bound (hil_root.py verbs)

# Battery per tier, in run order: control sanity, simple bulk, queued, unaligned, unlink,
# halt/toggle, throughput last.
TIER_CASES = {
    1: [0, 9, 10, 1, 2, 3, 4, 5, 6, 7, 8, 17, 18, 19, 20, 11, 12, 24, 13, 29, 27, 28],
    2: [14, 21],
    3: [25, 26],
    4: [15, 16, 22, 23],
}

UNLINK_CASES = (11, 12, 24)   # URB unlink mid-transfer: can strand a hub TT buffer (hil_tt)
# A sibling port's failing enumeration holds the hub's device lock for its whole retry run
# (~30 s, ~65 s when the hub driver power-cycles the port); hil_tt refuses while the
# timed-out helper still waits on it, then resets again.
TT_SETTLE = 90
TT_POLL = 2

# Per-case testusb parameters (full speed / high speed). All -s/-v values are multiples
# of 512 so transfers stay packet-aligned at both speeds: the device streams whole max-size
# packets and a non-aligned IN length would babble. 14/21 must never run with defaults
# (vary >= length is -EINVAL in the kernel). SuperSpeed (5000): bulk mps is 1024, so IN sizes
# and vary steps must be 1024-multiples or the device's whole-packet source overruns the request.
PARAMS = {
    0: ('-c 1', '-c 1'),
    9: ('-c 256', '-c 500'),  # HS 1000 took 56 of 60 s with 5 batteries on a hub; 500 leaves ~2x
    10: ('-c 64 -g 16', '-c 256 -g 16'),
    **{n: ('-c 128 -s 1024 -v 512', '-c 512 -s 1024 -v 512') for n in (1, 2, 3, 4, 17, 18, 19, 20)},
    **{n: ('-c 8 -s 1024 -g 8', '-c 32 -s 1024 -g 16') for n in (5, 6, 7, 8)},
    **{n: ('-c 64 -s 1024 -g 8', '-c 256 -s 1024 -g 8') for n in UNLINK_CASES},
    13: ('-c 16 -s 512', '-c 64 -s 512'),
    29: ('-c 16 -s 512', '-c 64 -s 512'),
    27: ('-c 16 -s 1024 -g 32', '-c 128 -s 1024 -g 32'),
    28: ('-c 16 -s 1024 -g 32', '-c 128 -s 1024 -g 32'),
    14: ('-c 64 -s 512 -v 61', '-c 256 -s 512 -v 61'),
    21: ('-c 64 -s 512 -v 61', '-c 256 -s 512 -v 61'),
    25: ('-c 32 -s 512', '-c 256 -s 1024'),
    26: ('-c 32 -s 512', '-c 256 -s 1024'),
    **{n: ('-c 16 -s 512 -g 8', '-c 64 -s 1024 -g 8') for n in (15, 16, 22, 23)},
}

# SuperSpeed overrides (bulk mps 1024); cases not listed keep the high-speed params
PARAMS_SS = {
    **{n: '-c 512 -s 2048 -v 1024' for n in (1, 2, 3, 4, 17, 18, 19, 20)},
    13: '-c 64 -s 1024',
    29: '-c 64 -s 1024',
    # ctrl_out: -s must exceed EP0's 512-byte max packet, otherwise every control data stage is a
    # single packet and the EP0 packet-sequence handling is never exercised. Both WCH SuperSpeed
    # drivers shipped with a >1-packet control-OUT that always failed, and the 512-byte default
    # could not see it.
    14: '-c 256 -s 1024 -v 61',
    21: '-c 256 -s 1024 -v 61',
}

CASE_NAMES = {
    0: 'NOP', 1: 'bulk write', 2: 'bulk read', 3: 'bulk write vary', 4: 'bulk read vary',
    5: 'bulk sg write', 6: 'bulk sg read', 7: 'bulk sg write vary', 8: 'bulk sg read vary',
    9: 'ch9 subset', 10: 'queued control', 11: 'unlink reads', 12: 'unlink writes',
    13: 'ep halt set/clear', 14: 'ctrl_out write/read', 15: 'iso write', 16: 'iso read',
    17: 'bulk write unaligned', 18: 'bulk read unaligned', 19: 'bulk write premapped',
    20: 'bulk read premapped', 21: 'ctrl_out unaligned', 22: 'iso write unaligned',
    23: 'iso read unaligned', 24: 'unlink queued writes', 25: 'int write', 26: 'int read',
    27: 'bulk write perf', 28: 'bulk read perf', 29: 'toggle clear',
}

def _hu():
    """The helper module, imported lazily like every other helper use in this file."""
    from helper import hil_util
    return hil_util


def _tt():
    from helper import hil_tt
    return hil_tt


def _uo():
    from helper import usb_observe
    return usb_observe


def reset_tt_settled(dev, budget_end=None):
    """Reset_TT on the device's hub port, retried for up to TT_SETTLE s and none started past
    `budget_end` (monotonic): True once confirmed."""
    deadline = time.monotonic() + TT_SETTLE
    if budget_end is not None:
        deadline = min(deadline, budget_end)
    while True:
        if _tt().reset_tt(dev['sysname'], dev['speed'], run=lambda cmd, **kw: _hu().run_cmd(cmd, **kw)):
            return True
        if time.monotonic() + TT_POLL > deadline:
            return False
        time.sleep(TT_POLL)
        if time.monotonic() > deadline:   # overslept
            return False


def find_device(serial):
    """The usbtest device answering `serial` (any, when None): hil_usbtest.find_device's
    {sysname, serial, node, speed, tier}, {'ambiguous': [sysnames]} while a dual-port part
    answers one serial on two nodes, or None."""
    return hil_usbtest.find_device(VID, PID, serial)


def check_host_compat(dev):
    """Refuse to run when the DUT's upstream host controller is known-incompatible
    (hil_usbtest.check_host_compat)."""
    hil_usbtest.check_host_compat(dev['node'])


def bind_usbtest(dev):
    """Bind the device's interface 0 to usbtest (hil_usbtest.ensure_usbtest_bound)."""
    hil_usbtest.ensure_usbtest_bound(f"{dev['sysname']}:1.0", dev['node'])


set_pattern = hil_usbtest.set_pattern


def run_case(num, dev, testusb, quick, timeout):
    fs_hs = PARAMS[num][0 if dev['speed'] == '12' else 1]
    if dev['speed'] == '5000' and num in PARAMS_SS:
        fs_hs = PARAMS_SS[num]
    if quick:
        fs_hs = re.sub(r'-c (\d+)', lambda m: f'-c {max(1, int(m.group(1)) // 8)}', fs_hs)
    result = {'num': num, 'name': CASE_NAMES[num], 'params': fs_hs}
    # HUNG carries `_proc`, the killed child main() watches after the recovery step
    result.update(hil_usbtest.run_case(testusb, dev['node'], num, fs_hs.split(), timeout,
                                       wedge_confirm=WEDGE_CONFIRM_S))
    if result['status'] == 'PASS' and num in (27, 28) and result['secs'] > 0:
        opts = dict(zip(fs_hs.split()[::2], fs_hs.split()[1::2]))
        total = int(opts['-c']) * int(opts['-s']) * int(opts['-g'])
        result['mbps'] = round(total / result['secs'] / 1e6, 2)
    return result


def recover_hang(board_json, fw, proc, dev):
    """The ONE bounded post-hang recovery step, which recovery_reserve budgets: a probe reset
    where the flasher has one -- it fails the in-flight URB at the source so the ioctl returns
    and the queued kill lands, is non-destructive and ~130 ms -- else a reflash of the firmware
    under test (esptool). Never a root-port cycle: that bounces every fixture under the port
    and cannot remove power anyway (usb-kernel-recover). True only when the killed testusb
    reaped: a clean reset or flash proves the probe reached the MCU, not that the D-state
    holder let go."""
    if not (board_json and fw):
        print('no --recover-board/--recover-fw: the device stays wedged', file=sys.stderr)
        return False
    try:
        board = json.loads(board_json)
        bname, fname = board['name'], board['flasher']['name']
        import hil_flash   # deferred: stdlib-only unless recovery actually runs
        flash_fn = hil_flash.flash_primitive(fname)
    except Exception as e:   # malformed/short json, import failure, unknown flasher
        print(f'recovery unavailable ({e})', file=sys.stderr)
        return False
    # our own testusb is D-state on this DUT's node, so a flasher that enumerates by OPENING
    # usbfs nodes blocks on it, survives SIGKILL and becomes a second stray
    if not hil_flash.convoy_safe(board['flasher']):
        print(f'{fname} is not convoy-safe for delivery (it enumerates by '
              f'opening usbfs nodes, and this DUT has a D-state holder on '
              f'its own node): skipping the recovery rather than adding a '
              f'second stray. Give the board a flasher_recover entry (openocd '
              f'pinned with vid_pid or over a VID-filtered interface cfg), in '
              f'agentrc\'s board registry for a board with a probe, to enable '
              f'recovery for it.',
              file=sys.stderr)
        return False
    reset_fn = hil_flash.reset_primitive(fname)
    # flasher banners must stay off stdout, which carries the --json result; a raising
    # flasher must not cost the battery its JSON report
    try:
        with redirect_stdout(sys.stderr):
            if reset_fn:
                print(f'auto-recovering: resetting {bname} via {fname} probe', file=sys.stderr)
                ret = reset_fn(board, timeout=RECOVER_RESET_TIMEOUT)
                print(f'reset rc {ret.returncode}', file=sys.stderr)
            else:
                print(f'auto-recovering: reflashing {bname} via {fname}', file=sys.stderr)
                ret = flash_fn(board, fw, timeout=RECOVER_FLASH_TIMEOUT)
                if ret.returncode != 0:
                    print(f'reflash failed (rc {ret.returncode})', file=sys.stderr)
    except Exception as e:
        print(f'recovery step raised: {e}', file=sys.stderr)
    time.sleep(RECOVER_SETTLE)     # let the freed ioctl unwind
    try:
        proc.wait(timeout=RECOVER_REAP)
    except subprocess.TimeoutExpired:
        print(f'{dev["sysname"]}: testusb still in D state on {dev["node"]} '
              f'-- the device lock was never released', file=sys.stderr)
        return False
    print('recovery freed the device: testusb reaped', file=sys.stderr)
    return True


def recovery_left() -> dict:
    """What recover_hang's openocd_esp operation left not proven ended, by USJ serial
    (hil_flash.left_pending): this process's latch ends with it, and the provider's record can
    clear an entry before the parent checks the board, so the --json result hands it on."""
    return getattr(sys.modules.get('hil_flash'), 'left_pending', {})


def strays_on(serial):
    """D-state testusb processes holding the usbfs node of the device with this serial.

    recover_hang only runs inside a live battery: a run cancelled or SIGKILLed mid-wedge
    leaves its testusb orphaned on the node, and the next run's flasher blocks on it (#4126).
    Matched from the holder's `-D` node to the device, never by scanning for our serial: the
    held device's `serial` attribute is exactly the one that cannot be read.
    """
    uo = _uo()
    return [h for h in uo.dstate_holders('testusb')
            if (uo.usb_node_serial(h['node']) or '').lower() == serial.lower()]


def recover_strays(board, strays):
    """Free this board's node from `strays` (strays_on) before it is flashed: recover_hang's
    probe reset through the convoy-safe recovery flasher, then confirm every stray is gone.

    Returns '' when they are gone, or when the convoy-safe recovery flasher has no reset-only
    mode (esptool), whose flash then delivers the reset. Otherwise the reason the
    board stays wedged: flashing it would block on the held node and add another stray.
    """
    import hil_flash
    name = board['name']
    nodes = ', '.join(sorted({s['node'] for s in strays}))
    pids = ', '.join(str(s['pid']) for s in strays)
    print(f'{name}: D-state testusb (pid {pids}) holds {nodes}, left by an earlier run')
    rec = hil_flash.recover_flasher(board)
    fname = rec['name']
    if not hil_flash.convoy_safe(rec):
        return f'{name}: a D-state testusb holds {nodes} and {fname} cannot deliver a reset past it'
    reset_fn = hil_flash.reset_primitive(fname)
    if reset_fn is None:
        print(f'{fname} has no reset-only mode; its flash delivers the reset')
        return ''
    print(f'auto-recovering: resetting {name} via {fname} probe')
    try:
        reset_fn({**board, 'flasher': rec}, timeout=RECOVER_RESET_TIMEOUT)
    except Exception as e:   # the reap check below is the verdict either way
        print(f'recovery step raised: {e}')
    time.sleep(RECOVER_SETTLE)
    deadline = time.monotonic() + RECOVER_REAP
    while True:
        held = [s for s in strays if _uo().proc_holds(s)]
        if not held:
            print('reset freed the device: testusb reaped')
            return ''
        if time.monotonic() >= deadline:
            return (f'{name}: testusb pid {", ".join(str(s["pid"]) for s in held)} still in '
                    f'D state on {nodes} after a reset via {fname}')
        time.sleep(0.5)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--serial', help='board uid (USB serial string) to select the device')
    p.add_argument('--tier', type=int, choices=sorted(TIER_CASES),
                   help='override tier (default: from device bcdDevice)')
    p.add_argument('--tests', help='comma-separated case numbers, overrides tier battery')
    p.add_argument('--quick', action='store_true', help='divide iteration counts by 8')
    p.add_argument('--json', action='store_true', help='machine-readable output on stdout')
    p.add_argument('--testusb', default=None, help='path to testusb binary')
    p.add_argument('--timeout', type=int, default=120, help='per-case timeout in seconds')
    p.add_argument('--recover-board', help='board JSON (name + flasher) for the post-hang '
                   'recovery (a probe reset, else a reflash); without it a HUNG case leaves '
                   'the device wedged')
    p.add_argument('--recover-fw', help='firmware path the post-hang recovery reflashes when '
                   'the flasher has no reset primitive')
    p.add_argument('--budget', type=int, default=0,
                   help='stop starting new cases after this many seconds (0 = no limit). '
                        'Callers that impose their own outer bound set this BELOW it, '
                        'reserving the remainder for the post-hang recovery -- see '
                        'recovery_reserve() for what that step costs')
    args = p.parse_args()
    t_start = time.monotonic()
    sys.stdout.reconfigure(line_buffering=True)  # per-case results visible when piped/logged
    _hu().provider()   # an incomplete flash provider is refused before the device is touched

    testusb = args.testusb or shutil.which('testusb') or os.path.expanduser('~/testusb')
    if not os.access(testusb, os.X_OK):
        sys.exit('testusb binary not found: build kernel tools/usb/testusb.c '
                 'and install it, or pass --testusb')

    # retry briefly: after a flash the enumeration may still be settling, and a dual-port
    # part's stale same-serial node takes a moment to drop off (see find_device)
    deadline = time.monotonic() + 8
    while True:
        dev = find_device(args.serial)
        if dev and 'ambiguous' not in dev:
            break
        if time.monotonic() > deadline:
            if dev and 'ambiguous' in dev:
                sys.exit(f"multiple devices with serial {args.serial}: {', '.join(dev['ambiguous'])} "
                         '— stale enumeration from another port? replug or retry')
            sys.exit(f'no {VID}:{PID} device'
                     + (f' with serial {args.serial}' if args.serial else ''))
        time.sleep(0.5)

    # a stale/foreign device advertising an out-of-range tier must not silently run an
    # empty battery ('0/0 passed' would read as green in CI)
    bcd = dev['tier']   # bcdDevice low byte: tier in bits 0-3, quirk flags in bits 4-7
    quirks = bcd & 0xf0
    tier = args.tier or bcd & 0x0f
    if not 1 <= tier <= max(TIER_CASES):
        sys.exit(f"device advertises tier {tier} (bcdDevice ...{bcd:02x}); reflash a usbtest build "
                 f"or pass --tier 1..{max(TIER_CASES)} — refusing to run an unknown/empty battery")
    if args.tests:
        cases = []
        for tok in args.tests.split(','):
            tok = tok.strip()
            if not tok.isdecimal() or int(tok) not in PARAMS:  # isdecimal rejects unicode digits
                sys.exit(f'--tests: {tok!r} is not a known case number (valid 0..{max(PARAMS)})')
            # results are keyed by case number: an unrun duplicate would vanish from the report
            if int(tok) in cases:
                sys.exit(f'--tests: case {int(tok)} is listed twice')
            cases.append(int(tok))
    else:
        cases = [n for t in range(1, tier + 1) for n in TIER_CASES[t]]

    info = f"device {dev['serial']} {dev['node']} speed={dev['speed']} tier={tier}"
    if not args.json:
        print(info)

    # before touching the device: an incompatible host exits here, before any bind
    check_host_compat(dev)

    results = []
    # quirk-gated skips apply to the tier battery only; explicit --tests still runs the cases.
    # Each erratum names the link speed it applies to, since a quirk bit advertised by a part that
    # supports both speeds is not necessarily a limitation at both.
    if not args.tests:
        for flag, (speed, skip_cases, why) in QUIRK_SKIPS.items():
            if not quirks & flag or dev['speed'] != speed:
                continue
            for num in [n for n in cases if n in skip_cases]:
                results.append({'num': num, 'name': CASE_NAMES[num], 'status': 'SKIP',
                                'detail': f'{why} (bcdDevice quirk 0x{flag:02x})'})
                if not args.json:
                    r = results[-1]
                    print(f"test {num:2d} {r['name']:22s} {r['status']:6s} {r['detail']}")
            cases = [n for n in cases if n not in skip_cases]
    unrecovered_hang = False
    try:
        bind_usbtest(dev)
        set_pattern(0)  # tier 1 firmware sources zeros; also required by perf cases 27/28

        abort_reason = None   # set on any early exit; drives the BUDGET back-fill below
        for num in cases:
            # An ordinary case timeout is a FAIL and the loop continues, each burning
            # --timeout+5s, so without this the run can still be in the case loop when the
            # outer timeout SIGKILLs it before it emits JSON. Checked before dispatch: worst
            # overshoot is one case.
            if args.budget and time.monotonic() - t_start > args.budget:
                abort_reason = f'battery budget {args.budget}s exhausted'
                break
            results.append(run_case(num, dev, testusb, args.quick, args.timeout))
            r = results[-1]
            if not args.json:
                extra = f" {r.get('secs', '')}s" if r['status'] == 'PASS' else f" {r.get('detail', '')}"
                extra += f" {r['mbps']} MB/s" if 'mbps' in r else ''
                print(f"test {num:2d} {r['name']:22s} {r['status']:6s}{extra}")
            if r.get('late_cleared'):
                # something held the DUT's device lock past the kill: the rest of this
                # battery could stall the same way, and a re-run costs less than the guesswork
                abort_reason = f'battery ended on a late-cleared timeout in case {num}'
                print(f'case {num} timed out; the kill landed late, not a wedge', file=sys.stderr)
                break
            if r['status'] == 'HUNG':
                # Set before the recovery: an exception there reaches the finally with it set.
                unrecovered_hang = True
                abort_reason = 'battery aborted on a kernel-side hang'
                print('aborting battery: kernel-side hang, device wedged mid-transfer',
                      file=sys.stderr)
                unrecovered_hang = not recover_hang(args.recover_board, args.recover_fw,
                                                    r.pop('_proc'), dev)
                break
            if (num in UNLINK_CASES or r['status'] != 'PASS') and \
                    not reset_tt_settled(dev, t_start + args.budget if args.budget else None):
                # unconfirmed (hil_tt.reset_tt) even after waiting out a hub-lock stall: the rest
                # may stall on the same port. Not a wedge of this device.
                abort_reason = f'Reset_TT after case {num} unconfirmed'
                if r['status'] == 'PASS':   # the battery must not read as a clean pass
                    r.update(status='FAIL', detail=abort_reason)
                break
            # re-resolve: a re-enumeration changes the node path. The concrete serial, not
            # args.serial (may be None), so this never retargets another usbtest device.
            live = find_device(dev['serial'])
            if live and live.get('ambiguous'):
                # the dual-port WCH parts answer one serial on two nodes around a
                # re-enumeration: stop and latch board_wedged rather than file the rest
                # under a device we cannot identify
                abort_reason = (f'serial {dev["serial"]} matches more than one device '
                                f'({", ".join(live["ambiguous"])}) after case {num}')
                unrecovered_hang = True
                break
            if not live:
                # a serial read that gave up looks like a disconnect but is probably a
                # wedge: fail closed and latch board_wedged
                if _uo().path_stranded(str(Path(_uo().SYS_USB_DEVICES) / dev['sysname'] / 'serial')):
                    abort_reason = (f'cannot tell whether the device is still present '
                                    f'after case {num}: its serial read gave up')
                    unrecovered_hang = True
                    break
                abort_reason = f'device dropped off the bus after case {num}'
                # after the LAST case nothing is back-filled, so the run would read as a clean
                # pass; a FAIL/NOTRUN keeps its own errno and dmesg
                if num == cases[-1] and r['status'] == 'PASS':
                    r.update(status='FAIL', detail=abort_reason)
                break
            dev = live
        if abort_reason:
            # one BUDGET entry per case never dispatched: a shrunken denominator (4/5, not
            # 4/30) hides that most of the battery never ran
            ran = {r['num'] for r in results}
            results += [{'num': n, 'status': 'BUDGET', 'detail': f'not run: {abort_reason}'}
                        for n in cases if n not in ran]
    finally:
        # Nothing is written: unbind takes the uninterruptible device_lock (the unbind path
        # has wedged a host xHCI), and a binding left behind claims nothing else.
        if unrecovered_hang and any(r['status'] == 'HUNG' for r in results):
            # testusb still holds the device lock in a usbfs ioctl (see usb-kernel-recover)
            print('unrecovered hang: the device keeps its usbfs lock until the DUT is reset '
                  'or the host is power-cycled (usb-kernel-recover skill)', file=sys.stderr)
        elif unrecovered_hang:
            # the ambiguous/unreadable-serial aborts: no case hung, so no held lock is known
            print(f'reported wedged: {abort_reason}', file=sys.stderr)

    # BUDGET, not NOTRUN: NOTRUN is a case the kernel gated off, a real result that stays in
    # `failed`; counting never-run cases as failures sends a maintainer bisecting them
    notrun = [r for r in results if r['status'] == 'BUDGET']
    # SKIP is the same idea from the other side: cases the DEVICE documents as unsupported via
    # its bcdDevice quirk bits. Never executed either, so they stay out of `failed` and are
    # reported separately rather than silently shrinking the denominator.
    skipped = sum(1 for r in results if r['status'] == 'SKIP')
    failed = [r for r in results if r['status'] not in ('PASS', 'BUDGET', 'SKIP')]
    ran = len(results)
    if args.json:
        # `wedged` also covers the aborts with no HUNG case, which the caller cannot infer
        print(json.dumps({'serial': dev['serial'], 'speed': dev['speed'], 'tier': tier,
                          'passed': ran - len(failed) - len(notrun) - skipped,
                          'failed': len(failed), 'notrun': len(notrun), 'skipped': skipped,
                          'wedged': bool(unrecovered_hang),
                          'left_pending': recovery_left(),
                          'cases': results}, indent=2))
    else:
        print(f"{ran - len(failed) - len(notrun) - skipped}/{ran} passed"
              + (f", {len(notrun)} not run" if notrun else "")
              + (f", {skipped} skipped" if skipped else ""))
        for r in failed:
            print(f"  FAILED test {r['num']}: {r.get('detail', '')}")
            if r.get('dmesg'):
                print('    ' + r['dmesg'].replace('\n', '\n    '))
    if failed:
        print('diagnose failed cases with the usbtest skill, "Failed case" '
              '(.claude/skills/usbtest/SKILL.md)', file=sys.stderr)
    # BUDGET entries and a wedged device after a passing last case are not a success either
    return len(failed) + len(notrun) or int(unrecovered_hang)


class Terminated(KeyboardInterrupt):
    """SIGTERM, unwinding as a Ctrl-C does: run_cmd then kills its child, whose own session the
    caller's killpg does not reach."""


_interrupted = False


def on_interrupt(signum, frame):
    """The first SIGINT or SIGTERM unwinds the run; a later one of either must not cut that short.
    A flag, not SIG_IGN: agentrc's InterruptHold puts this handler back as it releases."""
    global _interrupted
    if _interrupted:
        return
    _interrupted = True
    raise Terminated if signum == signal.SIGTERM else KeyboardInterrupt


if __name__ == '__main__':
    signal.signal(signal.SIGTERM, on_interrupt)
    if signal.getsignal(signal.SIGINT) is not signal.SIG_IGN:   # a run started with SIGINT ignored keeps it so
        signal.signal(signal.SIGINT, on_interrupt)
    try:
        sys.exit(main())
    except Terminated:   # no traceback: hil_test.py reports this stderr when there is no JSON
        sys.exit(128 + signal.SIGTERM)
