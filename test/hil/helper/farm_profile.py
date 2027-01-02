#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""tinyusb's profile for agentrc's farm check engine (the `hil` skill's Farm check; the engine's
module docstring is the contract), run by helper/hil_farm_check.py.

Per board: the flash probe matched by its uid (never a TinyUSB DUT), then a reset through it
with tinyusb's hil_flash (esptool: rom_reset_esptool) and the engine's tracked runner. A reset
that exits 0 counts only when the provider's reset_problem finds none; lm4flash has no
reset-only mode. What an openocd_esp operation leaves open on the USJ joins the engine's ledger
(_retain).

Rosters by hostname: ci -> tinyusb.json, tusb (hifiphile rig) -> hfp.json; any other host
names its roster (a dev PC: test/hil/local.json) or is refused.
"""

import functools
import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))  # hil_flash + the helper package
import hil_flash
from helper import agentrc, hil_util, usb_observe


# --- roster -----------------------------------------------------------------------------------
def roster(host: str, config, args) -> dict:
    path = hil_util.roster_path(host, config)
    with path.open() as f:
        cfg = hil_util.hil_boards().resolve_roster(json.load(f))   # each flasher is agentrc's, by probe
    # boards-skip is parked hardware: checked only when -b names it
    return {'path': str(path), 'boards': list(cfg['boards']), 'named_only': list(cfg.get('boards-skip', []))}


def lock_name(board: dict) -> str:
    return hil_util.lock_name(board)


def probe_name(board: dict) -> str:
    return board['flasher']['name']


# --- the bus ----------------------------------------------------------------------------------
def scan_usb() -> dict:
    """busport -> {'serial', 'vidpid'} for every enumerated USB device, root hubs excluded
    (their 'serial' is a fabricated PCI address). Keyed by busport, not serial: an
    Espressif USB-Serial-JTAG bridge and the cafe device it flashes share one (the MAC)."""
    return {d['busport']: {'serial': d['serial'].lower(), 'vidpid': f"{d['vid']}:{d['pid']}"}
            for d in usb_observe.usb_scan()}


def probe_candidates(board: dict) -> list:
    """Busports of every flasher probe matching the board's flasher uid, best tier only
    (usb_observe.jlink_serial_candidates: J-Link's zero padding of an all-digit serial, never
    for an all-zero uid), excluding TinyUSB DUT firmware (hil_util.is_dut_id): a probe's uid can
    coincidentally equal its DUT's (Espressif USB-Serial-JTAG bridges derive both from the
    same MAC), and the DUT is never the probe."""
    probes = {bp: dev['serial'] for bp, dev in scan_usb().items() if not hil_util.is_dut_id(dev['vidpid'])}
    return usb_observe.jlink_serial_candidates(board['flasher']['uid'], probes)


# --- inside the engine's reservation ----------------------------------------------------------
def busy(board: dict) -> list:
    """The live users of the board's probe, hil_test.py's own busy check (hil_flash.probe_busy):
    raises when inconclusive. An engine that predates the hook never calls it."""
    return hil_flash.probe_busy(board)


def _retain(ctx, board: dict) -> None:
    """What the provider's pending_entries, and this run's hil_flash.left_pending, hold open for the
    board's USJ goes on the engine's ledger, so nothing more starts on the board and its task ends
    failed with that evidence: sessions through ctx.retain (only the contract's recovery ends them),
    the rest as entries without a receipt, which keep the logged failure open. A tracked esptool
    child gets the engine's RECHECK_WAIT to end by the provider's own recheck, and its receipt is
    never the engine's: a receipt the engine rechecks done it tidies, deleting the files by which
    the USJ's pending record proves the child ended."""
    if not (serial := hil_flash.openocd_esp_serial(board)):
        return
    p = hil_util.openocd_esp()
    children = _open_children(p, serial, time.monotonic() + _engine().RECHECK_WAIT)
    evidence = hil_flash.left_evidence(p, serial)
    ctx.retain('; '.join(map(p.describe, evidence['retained'])), evidence['retained'])
    # the engine's ledger rows (ctx.run's shape): it has no retain for tracked or unrecheckable evidence
    for r, cleanup in [(r, 'pending') for r in children] + [(r, 'unknown') for r in evidence['unrecheckable']]:
        entry = {'cmd': p.describe(r), 'cleanup': cleanup, 'receipt': None}
        if entry not in ctx.ledger:
            ctx.ledger.append(entry)


def _engine():
    return agentrc.load_file('skills/hil/scripts/hil_farm_check.py')


def _open_children(p, serial, deadline) -> list:
    """The tracked esptool children the provider still lists open for the USJ once none is, or at
    `deadline`: this run's left_pending ones are latched into the same record (or held unlisted)."""
    while (children := p.pending_entries(serial)['receipts']) and time.monotonic() < deadline:
        time.sleep(0.1)
    return children


def reset(ctx, board: dict):
    name = board['flasher']['name'].lower()
    reset_fn = hil_flash.rom_reset_esptool if name == 'esptool' else hil_flash.reset_primitive(name)
    if reset_fn is None:
        return None
    op = failure = None
    try:
        op = reset_fn(board, run=functools.partial(ctx.run, verbose=ctx.args.verbose))
        # hil_flash's judged failure (`.problem`), else a reset that exited 0 without the target's answer
        if why := getattr(op, 'problem', '') or op.returncode == 0 and hil_util.provider().reset_problem(name, op):
            failure = RuntimeError(why)
            failure.operation = op
    except BaseException as e:  # noqa: BLE001 - raised below, once what is open is recorded
        failure = e
    try:
        _retain(ctx, board)
    except Exception as lost:   # e.g. agentrc's source changed under the run
        print(f'warning: {board["name"]}: open operations not recorded: {lost!r}', flush=True)
        if failure is None:
            lost.operation = op
            raise
    if failure:
        raise failure
    return op
