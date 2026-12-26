---
name: hil-contract
description: The TinyUSB HIL contract, under agentrc's `hil` rules. Use when running TinyUSB HIL tests on physical boards, when a HIL run fails, hangs, reports a board locked, or produces a report you need to interpret, or when copying firmware to a test rig (ci.lan, hifiphile/tusb, or a dev PC). For a farm check (board/probe health) follow the `hil` skill's Farm check with the launcher this contract's Farm check names.
---

# HIL contract

TinyUSB's HIL mechanics; agentrc's `hil` skill holds the rules every project's HIL shares (locks, running, reporting, verdicts, retries) and is read first.

## Hosts/rosters

**Run `hostname` first** — it tells you which host you are on, which determines the default config and whether remote mode is possible. Rule of thumb: only `ci` and `tusb` are infra rigs; **any other hostname is a dev PC** and uses `local.json`.

| Host                              | Local config                         | Remote (SSH → ci.lan)?                                 |
|-----------------------------------|--------------------------------------|--------------------------------------------------------|
| `ci` (the rig)                    | `test/hil/tinyusb.json` (large pool) | no — boards are already local                          |
| `tusb` (hifiphile's external rig) | `test/hil/hfp.json`                  | no outbound SSH to dev PCs/ci; SSH-reachable FROM both |
| anything else (a dev PC)          | `test/hil/local.json`                | yes (large pool, `test/hil/tinyusb.json`)              |

Default to **local**. Use **remote** only when on a dev PC and the request or task scope names `remote`/`ci.lan`. Never attempt remote on `ci`.

htpc, a dev PC, also carries TinyUF2's rig, `test/hil/local.json` in that checkout (its contract's Hosts/rosters): a rig-wide operation there holds that roster's lock names too (Reservation).

`ci`'s boards are shared with other projects, whose firmware can enumerate with a serial only their roster has. A
rig-wide operation on `ci` (Reservation) takes `test/hil/tinyusb.json` and the current `test/hil/ci.json` of each of
these, from the default branch unless one is named; a copy of the file will do where the rig has no checkout:

- `adafruit/tinyuf2`
- `adafruit/Adafruit_nRF52_Bootloader`
- `adafruit/Adafruit_TinyUSB_Arduino`
- `adafruit/Adafruit_SPIFlash`
- `adafruit/ArduinoCore-samd`
- `adafruit/Adafruit_nRF52_Arduino`
- `adafruit/arduino-esp32`, branch `hathach/agent-master`

`tusb` (ssh alias `hifiphile`) is HiFiPhile's rig: **a session of another account operates nothing on it, asked or
not** (`hil` Rig owners). GitHub CI runs `hil-tinyusb (hfp.json)`, `hil-hfp-iar` and `hil-fork (hfp.json)` there.

A roster lists `boards` and parked `boards-skip`. Common entry fields: `name` (the board's lock name unless the entry has `probe`: then the lock is agentrc's registry `name` for that probe, `hil_util.lock_name`), `uid` (the serial TinyUSB firmware reports), `probe`, `tests`, and optional `variant`, `logger`, `toolchain`, `uart_uid`, `note`; `test/hil/hil_test.py`'s `Board` type is the full shape. A board's `flasher {name, uid, args, vid_pid, verify}` and optional `flasher_recover` are agentrc's, from its board registry (`skills/hil/boards.json` of the agentrc `test/hil/helper/agentrc.py` selects, `hil` Board registry) by `probe`, the serial of the debug probe the board is wired to, never the roster's: a rig board's wiring changes by an agentrc commit, installed where the harness runs and bumped in CI's pin `test/hil/agentrc.json`. The registry holds only the `ci` farm's boards: `hfp.json`, the contributor rig, keeps each board's own `flasher` (and `flasher_recover`) in the roster, without `probe`. Every reader of a flasher resolves the entry through `hil_util.hil_boards()`. A review may add or enable a `local.json` entry on a dev PC: name, board uid, tests, a flashable example to run on it, and `probe` when the registry holds the board's probe, else the board's own `flasher`.

If `local.json` is missing on a dev PC, ask the user to supply one before a `hil_test.py` run or a farm check. An agent that cannot ask (`hil-operator`) does not run `hil_test.py`: it returns the no-run rows Results defines, `detail` naming the missing `test/hil/local.json`. Fall back to `tinyusb.json` only when the request or task scope says so; a manual session locks by board name as Reservation says.

## Farm check

The launcher for the `hil` skill's Farm check is `test/hil/helper/hil_farm_check.py` (`[CONFIG] [-b BOARD]... [--json] [--report-dir DIR] [-v]`): agentrc's engine from the agentrc `test/hil/helper/agentrc.py` selects, with this repo's profile `test/hil/helper/farm_profile.py`. Run it before a HIL campaign, after rig maintenance/reboot, or when boards fail to flash; from a dev PC, on the rig's own checkout: `ssh ci.lan 'cd ~/code/tinyusb && python3 test/hil/helper/hil_farm_check.py'`. Without CONFIG it takes `ci`'s or `tusb`'s roster above and refuses on any other host, so a dev PC names `test/hil/local.json`; `-b` may name `boards-skip` entries.

- Probe: the board's flasher `uid` among the bus serials, never TinyUSB DUT firmware (`cafe:*` or usbtest's `0525:a4a0`; an ESP USJ shares its DUT's serial); a J-Link's zero-padded serial matches when no exact one does.
- Reset: the flasher's reset-only command through `test/hil/hil_flash.py`; esptool's is agentrc's ROM-loader reset (`chip_id` without the stub, `rom_reset_esptool`), kept out of `hil_test.py`'s resets. Nothing is flashed: the board runs whatever image it had. A reset that exits 0 counts only when its output shows the target answered and nothing in it says the reset did not happen (the provider's `reset_problem`). A WCH board's reset over openocd reports no failure of its own, so its `ok` shows only that the chip answered. lm4flash has no reset-only mode (`unsupported`). An `openocd_esp` board's reset runs the provider's session; Reservation says what one left not proven ended does to the board.

## Selection

`tools/change_impact.py` maps a diff to affected boards/tests (used by CI on PRs; fail-open
to the full matrix). Manual use:

```bash
if SEL=$(python3 tools/change_impact.py --base master test/hil/tinyusb.json) &&
   FULL=$(printf '%s' "$SEL" | python3 -c "import json,sys; print(json.load(sys.stdin)['full'])") &&
   ARGS=$(printf '%s' "$SEL" | python3 -c "import json,sys; print(json.load(sys.stdin)['args']['tinyusb.json'])"); then
  if [ "$FULL" = "True" ] || [ -n "$ARGS" ]; then
    python3 test/hil/hil_test.py $ARGS test/hil/tinyusb.json   # $ARGS empty when full: run everything
  else
    echo "diff affects nothing on this rig - skip HIL"
  fi
else
  echo "selector failed - no selection: not a skip, not a full run; fix it and select again" >&2
  false
fi
```

A fork's pull request is tested by `pr_comment.yml`'s `hil-fork` alone (agentrc's `hil` skill, Fork pull requests):
the default branch's harness over the images `test/hil/helper/hil_fork.py admit` takes from the fork's build, on every
`tinyusb.json` and `hfp.json` board that build covers. Its report is in that workflow's run, and a re-run repeats the
whole selection.

An empty selection means the diff touched nothing `change_impact.py` maps to a board or test;
what it cannot map (an example absent from the HIL lists, a Type-C example) contributes nothing
and is named with its reason on stderr: report that as uncovered, never as covered. Read `full`,
never `args` alone: `args` is empty for BOTH `full: true` (run the whole matrix — a broad or
unclassified change) and "nothing selected" (skip). Skip only when `full` is false AND `args` is empty.

A caller with a changed-file list passes it as `--diff-file <file>` instead of `--base`. `-t` lists tests for every board, filtered through each board's capability flags or its
`only` list; `-bt <board>:<tests>` names one board's tests outright and overrides that filter for
it (`_tests_for` in `hil_test.py`). In a checkout without `tools/change_impact.py`, use `tools/ci_select.py`, chosen by that file's absence alone, never after a failed run.

## Build

Examples must be built for the target board(s) — see [Build and Validate](../../../CLAUDE.md#build-and-validate). Build them with the `build` skill's `--shared --variants <config>`, naming the HIL config the run uses: it writes the `cmake-build/cmake-build-<variant>/` folders `hil_test.py` flashes from by default, each with its variant's `flags` and `defines`, and refuses a folder still configured with options neither the variant nor the command line supplies. A local `hil_test.py --build` runs that same build for the selected boards first. A **remote** run stages the same folders; see Execution. (This applies to `hil_test.py`; the farm check never builds: see Farm check.)

A bare `--shared` takes nothing from the roster and builds only `cmake-build-<board>/`, so a self-named variant is built without its flags (`raspberry_pi_pico`'s `CFG_TUH_RPI_PIO_USB=1`) and any other variant stays unbuilt. An unbuilt variant's tests report `Skip (no binary)` without failing the run (`stm32f723disco-DMA` goes untested). On a run of one test per variant (a single-test `-bt`, or `-t` tests the board's `only` or capabilities leave at one) without `--skip-flash`, a later unbuilt variant instead fails `same-PID boundary ... not cleared (no board_test binary)`, naming `board_test`, not the missing build.

A delegated remote run is bound to its build: the build writes a build receipt of the HEAD it built,
and the run passes it, refusing before it touches the rig when HEAD, the roster or a staged file
no longer match it, or a tracked file (the harness it stages, the roster) has changed since HEAD
(rebuild, which writes a new one). A retry of a subset of those boards reuses
it; a local `hil_test.py` run takes none.

```bash
python3 .claude/skills/build/scripts/check_build.py --board raspberry_pi_pico2 --board stm32f723disco --shared --variants test/hil/tinyusb.json --receipt .hil-remote/build-1790000000.json
python3 .claude/skills/hil-contract/scripts/hil_remote.py --run-id hil-1790000000 --receipt .hil-remote/build-1790000000.json -b raspberry_pi_pico2 -b stm32f723disco
```

The build refuses a receipt for a tree that is not clean before or after it (commit a
`hw/bsp/family.json` it rewrote, then build again). `.hil-remote/` is ignored.

A CI firmware artifact is the one delegated run without a receipt: download it straight into a
fresh `-B` dir under `cmake-build/`, never a symlink to it (the staging rsync would copy the link).
Run it from a checkout whose harness and roster match the artifact's head, since those are staged
from the checkout. Report the artifact's name, run, head and staged sha256s beside the results.

```bash
mkdir -p cmake-build && mkdir cmake-build/ci-36166669952
gh run download 36166669952 -n 'binaries-arm-gcc--b raspberry_pi_pico_w' -D cmake-build/ci-36166669952
python3 .claude/skills/hil-contract/scripts/hil_remote.py --run-id hil-1790000000 -B cmake-build/ci-36166669952 -b raspberry_pi_pico_w
```

## Execution

### Arguments

- **Board:** `-b BOARD_NAME`, repeatable for a subset (`-b a -b b`); omit to run all boards in the config. Give a whole set to ONE run rather than one run per board: it spreads the boards across host controllers in dispatch order, while a second `hil_test.py` running alongside multiplies the load on the same xHCI cards. (A marginal DUT port bouncing under concurrent batteries has killed a uPD720201: fix the port or pull the board.)
- **Pass-through:** `-v`, `-r N`, etc. forwarded unchanged.

### Local

Set `CONFIG` per Hosts/rosters:

```bash
CONFIG=test/hil/local.json      # on ci use: CONFIG=test/hil/tinyusb.json

# All boards in the config:
python3 test/hil/hil_test.py "$CONFIG"

# A single board (replace stm32f723disco):
python3 test/hil/hil_test.py -b stm32f723disco "$CONFIG"
```

### Remote (dev PC → ci.lan only)

`scripts/hil_remote.py` takes `hil_test.py`'s own arguments, minus the config. It stages the harness, the config and the firmware the run will read under `-B` (default `cmake-build`, the `build` skill's `--shared` layout), runs `hil_test.py` on `ci.lan` with `tinyusb.json`, and copies the report pair, the rig report's attempt records (`hil_report.attempts/`) and `<config>.failed` back to the checkout root in one fetch. agentrc's `hil_report_core.adopt` makes the rig's pair the checkout's report, the local one archived first, or withdraws the local one (an `HIL report unavailable` notice) when the rig's is not usable as this run's; its docstring lists when. Whenever the report did not come home readable, the run exits nonzero even if `hil_test.py` exited 0, and the rig's report and records are kept under `.hil-remote/collect-*/`. The transport is agentrc's `hil_remote_core`, loaded from the installed agentrc; the rig gets that agentrc's closure staged as `.agentrc/` at its tree's root, which its harness loads instead, and a build receipt binds its commit and file digests:

```bash
# All boards built under cmake-build/:
python3 .claude/skills/hil-contract/scripts/hil_remote.py
# A subset — repeat -b, ONE invocation for the whole set:
python3 .claude/skills/hil-contract/scripts/hil_remote.py -b raspberry_pi_pico2 -b stm32f723disco -t host/cdc_msc_hid -r 1
```

An agent launches it with `--run-id` and waits on it as Timing says.

It refuses, before touching the rig, when no `rsync` is on PATH, or when the local `hil_report.json` is of an unknown schema or version (it would be replaced unarchived). On a Windows dev PC that must be
an MSYS2 or Cygwin `rsync.exe` in an absolute PATH dir, and it must find its own distribution's
`ssh` first on PATH, since with Windows OpenSSH (`System32\OpenSSH`) the argument conversion and
the pipes rsync relies on break. There it also refuses a config or firmware dir on another drive
than the checkout, which rsync cannot name, and snapshots receipt-pinned firmware under
`.hil-remote/`. The Windows path is not yet proved end to end on a rig.

One invocation per board is wrong here, not merely slow: each run `rm -rf`s `REMOTE_DIR`
and rewrites the report, so the current report holds only the last board's rows. A second run sharing
`REMOTE_DIR` is refused, before the wipe, while the first holds `<REMOTE_DIR>.lock`. The rig
needs `flock`; setup fails without it.

Before touching the rig it refuses a board not in the config, then applies `--flasher` and
`--exclude-flasher` (`no board left after the flasher filter` when none survives), then refuses a
requested board the filter kept with none of its `<-B>/cmake-build-<variant>` dirs, naming the dirs
it looked for (a variant's build flags are in the config); a board the filter drops needs no build.
Without `-b` it refuses with `nothing to test` when no board the filter kept is built, and stages
what is built without a word about unbuilt variants. With `-b` it also warns for each variant of a
requested board with no build; Build says what `hil_test.py` then reports for it. `--build` is
refused: the rig receives binaries only.

Exit 200 means the remote tree stopped being this run's after staging (another run sharing
`REMOTE_DIR` replaced it): `hil_test.py` did not run and nothing was copied back, so any local
`hil_report` pair or `<config>.failed` is from an earlier run. Re-run; never report from it.

Env overrides: `REMOTE`, `REMOTE_DIR`, `CONFIG`, `ROOT_DIR`.

### Timing

Runs take 2-5 min per board, but a stuck fleet runs to `HIL_POOL_TIMEOUT` — 60 min
unless the env pins it. The run logs its guard in the startup line; never declare a run
stuck before THAT value has elapsed.
The Bash tool caps a foreground timeout at 10 min, so **run it in the background** --
never a foreground timeout, which would kill the run before its own guard can write a
report. A background command is stopped at the same 10 min unless it names a longer `timeout`,
and 7200000 ms (2 h) is the most it can name: enough for the default guard plus staging. A pinned
`HIL_POOL_TIMEOUT` must leave room under that ceiling for staging, the guard's abort and park, and
the copy-back (keep it well under 7200 s), or the launch is killed first and the run ends `dead`.

A remote run is launched once, in the background, with a new `--run-id` (a used one is
refused), then waited on in the foreground; write the id literally in both calls, since a shell
variable does not survive from one tool call to the next:

```bash
# Bash run_in_background: true, timeout 7200000 (the ceiling; see above for a pinned guard)
# a delegated run adds its --receipt (Build)
python3 .claude/skills/hil-contract/scripts/hil_remote.py --run-id hil-1790000000 --receipt .hil-remote/build-1790000000.json -b raspberry_pi_pico2 -b stm32f723disco
# foreground, Bash timeout 600000
python3 .claude/skills/hil-contract/scripts/hil_remote.py wait hil-1790000000
```

`wait` blocks up to 9.5 min and prints one JSON line:

- `done` (exit 0): the run's `exit` and the `reports` it copied back. Read only those; an
  empty list means no report is from this run, whatever the checkout holds.
- `running` (exit 3): call `wait` again.
- `dead` (exit 4): the run ended without its done record (killed, or its session died); no
  local report is from it.

A local `hil_test.py` run has no done record; wait for its completion notification.

## Reservation

The `ci` rig also hosts a GitHub Actions runner that flashes boards and runs HIL as part of CI, never stopped (`hil` Board locks). Each board's lock is taken through `test/hil/helper/hil_lock.py`, under its lock name: agentrc's registry `name` for a board with `probe`, whatever this roster calls it, else its roster `name` (`hil_util.lock_name`). `python3 "${AGENTRC_DIR:-$HOME/.claude}"/skills/hil/scripts/hil_boards.py lock <config> <board>` prints it; the helper's named `hold` and `release` take lock names, never roster names. The harness's shared scripts (the lock mechanics, the bounded sysfs reads and bus scan of `test/hil/helper/usb_observe.py`, the RTT console, and the `hil` skill's Flashers: the bounded command runner behind `test/hil/helper/hil_util.py` and the per-flasher commands and pyOCD launcher behind `test/hil/hil_flash.py`) are loaded by `test/hil/helper/agentrc.py` through agentrc's `hil_load` (one module per file per process) from the agentrc it selects: a `.agentrc/` that `hil_remote.py` staged at the tree's root, else in CI (`CI` or `GITHUB_ACTIONS` true) the commit `test/hil/agentrc.json` pins, fetched into `lib/agentrc` by `python3 test/hil/helper/agentrc.py fetch`, else the installed agentrc, `"${AGENTRC_DIR:-$HOME/.claude}"`, never fetched; `python3 test/hil/helper/agentrc.py check` prints which. Missing, off the pin, of another `agentrc_source.py` API, unlike its staged manifest or lacking a file of its scripts' closure, every HIL entry point refuses before any board access.

`hil_test.py`, `run_case.py` and `wedge_drill.py` take each board through agentrc's `hil_lock.board_task` (`hil` Board locks), protected for every flasher: the record is marked `cleanupOwed`, its group the board alone, so a task killed before its end leaves it for the next take to log found-left. Under the taken lock, before any hardware access, the busy check (`probe_busy` in `test/hil/hil_flash.py`: agentrc's `hil_flash.probe_users` for the board's flasher and its recovery flasher) refuses the board when it names a live process using the probe, or when it cannot rule one out (`/proc` may hide other users' processes, a read failed, or the flasher has no probe lookup); the lock is then released with nothing logged. The check is a snapshot of probe users, never proof the probe is idle: on an ST-LINK board (either entry) it counts every `STM32_Programmer_CLI` but one selecting only another ST-LINK by `sn=` (whose discovery opens this one too), and it misses a GDB client attached to its server, a process that opens the probe after it, and every DUT-side process; a stray `testusb` on the DUT never refuses admission (Recovery sweeps it inside the run). The farm check's profile exposes the same check as its `busy(board)` hook, which engines older than that hook ignore. Each task ends on one cleanup verdict: `hil_test.py`'s and `wedge_drill.py`'s come from their verdict collector (`board_task(..., verdict=)`), which the task calls at its end under its own interrupt hold, and `run_case.py`'s is its last act under the lock:

- `hil_test.py`: restored when the final `device/board_test` park succeeded, a failed test included, and also when an interrupt or exception follows that park (the run still aborts); clean under `--skip-flash` once every operation ended; failed for a pending provider cleanup (below), a wedged board with or without `--skip-flash`, a park that failed or had no firmware, a SystemView capture flash left unparked, or an exception or interrupt before the park.
- `run_case.py`: restored when `--after park` parked; clean for `--after leave` with a complete, unwedged verdict, or a peer found under the lock; failed for a failed flash or park, no enumeration, an incomplete verdict, a wedge, an exception or a SIGTERM.
- `wedge_drill.py`: restored when parked, clean while untouched, failed otherwise; a probe process that may still hold the probe goes in as unrecheckable evidence.

A failed verdict appends a `failed` event, with its tracked child receipts and retained sessions, to `/tmp/tinyusb-hil-locks/<lock>.cleanup.jsonl`, clears the record once that event is logged (one it could not log keeps the record for the next take to log found-left) and releases the flock; a restored one first resolves the open failures its take found whose own evidence is ended. A task that did not end as its verdict asked (`BoardTask.ended_cleanly` false: a record not cleared, a failure not logged, under the bypass too, a handle not closed) fails the board as a `cleanup-pending` cell `board task ended with errors; <lock>: ...`, and `run_case.py` and `wedge_drill.py` exit 1 with it in `error` (`run_case.py`'s `pass` false); an interrupt replayed as a task ends aborts it the same way, exit 1, whatever verdict it gave; each publishes its result only after the task ended, deciding on `ended_cleanly`, never on its error text, and naming how the lock ended with `BoardTask.describe()`. Advisory errors of a clean end (an interrupt hold not installed, a restoration not logged) are only shown: in the run's log and `previous-cleanup-failure` as `board task notes`, or on the scripts' stderr. A failed park is the next take's notice, not a test failure of its own run. Limit (`hil_lock.BoardTask`'s): a signal that lands as the task's `__exit__` is entered leaves the flock held while the process lives. No entry point goes on after one: `hil_test.py` runs each board in a process of its own (`run_boards`) that ends with its task or its interrupt, and `run_case.py` and `wedge_drill.py` exit after their one task, so the flock goes with the process and the next take logs the record.

Stopping a `hil_test.py` run:

- Signal its main process: SIGTERM to its pid, or SIGINT to its process group (Ctrl-C). It SIGTERMs each running board
  process once, whose task runs its interrupt path once (verdict, record, flock), and waits up to `STOP_GRACE_S`
  (`HIL_STOP_GRACE_S`, default 60 s) for them. It then writes the report of what finished, with an `**HIL run interrupted by
  SIGTERM.**` (or `SIGINT`) notice naming the rest, and the re-run spec, and exits 143 (130).
- A board process still in its cleanup after the grace is named and left to end on its own, never killed in it; the
  run then exits past it (without the interpreter's unbounded join of its children) once its report is written.
- In CI the run step `exec`s `hil_test.py`, since a cancelled step's runner (v2.338.0) signals only the step's own
  process: SIGINT, SIGTERM 7.5 s later, SIGKILL 2.5 s after that. `HIL_STOP_GRACE_S: '5'` keeps the report inside that
  window, and the next step, `test/hil/helper/wait_job_processes.py`, waits up to 120 s for the board processes left
  ending their cleanup before the runner SIGKILLs, at the job's end, every process with the job's
  `RUNNER_TRACKING_ID`. A job timeout's budget for that wait is unverified.
- No signal is lost as a board process forks: the run blocks SIGINT and SIGTERM until the process is enrolled, so its
  stop reaches it, and the process until its handlers are in, so one sent to it then ends it before its board starts.
- A SIGKILLed run's board processes get SIGTERM from the kernel (Linux `PR_SET_PDEATHSIG`) and end the same way, with
  no report.
- A board process that ends without its row (killed, crashed) is reported at once as a failed row for that board,
  `❌ board process died (killed by SIGKILL)` or `(exit code N)`, and the run goes on. So never signal a board process
  alone: its board ends as a died row.

The provider's `openocd_esp` flasher (`hil` Flashers) is supported by `hil_test.py` and the farm check; `run_case.py` refuses it, its docstring says why. Whatever an `openocd_esp` operation leaves not proven ended agentrc lists in that probe's pending record (`hil_openocd_esp.pending(serial)`, `serial` the flasher uid, in `/tmp/tinyusb-hil-locks/`: `usj-<MAC, : as _>.openocd-esp-pending.json` for a USB-Serial/JTAG probe, `jtag-<adapter serial>.openocd-esp-pending.json` for an FTDI JTAG adapter, e.g. `jtag-86666369.openocd-esp-pending.json` for `adafruit_metro_esp32s3`), a session and the security read's state dir before they start (write-ahead; the state dir's entry gives way to the read's own receipt once that is listed), so a run killed outright still leaves them listed, and every later flash, reset and `read_security` on that probe refuses while it lists one, whatever process asks. `hil_test.py` and the farm check read the same record (`pending_refusal`, `pending_entries`), and also latch what an operation left in their own run (`hil_flash.left_pending`, from the returned Operation or a raised one's, a record that could not list it included): either stops that board for the rest of the run, with no retry, later variant or park, even once the record clears an entry that has since ended, and ends its task failed with the tracked child receipts and the retained sessions, and an unreceipted entry, an unreadable record or the pending detail when nothing else is named as unrecheckable evidence. The `cleanup-pending` cell names the record and receipts, log and any logging error; the farm row's cleanup records the release, the retained sessions and each tracked or unrecheckable entry as an unresolved run. The provider lists each session and esptool child before starting it, so an interrupted operation is judged by what its pending record lists, an entry still unreceipted there going in as unrecheckable evidence, never as a proven cleanup; an interrupt before any entry is listed started nothing, so the board's failure is logged with no receipts and a later successful park resolves it. A bench board with an open `openocd_esp` cleanup failure must be recovered before another run or farm check accesses it; the free flock does not gate access, the pending record does while it lists an entry.

A later take admits a free flock and reports the open failures in its handle's `cleanup_failures`, including any stale cleanup-owing record or legacy takeover journal it found. `hil_test.py` logs them before hardware access and reports the latest plus the count of additional open failures in `previous-cleanup-failure`, an informational cell excluded from test counts and verdicts; the farm check uses `previousCleanupFailure` and `openCleanupFailures`. A successful `device/board_test` park is `hil_test.py`'s restored verdict, which runs `resolve_restored` on the failures its take found: only failures whose own receipts and retained sessions are proven ended close, and the rest stay open, counted in the cell (`N still open`). `--skip-flash` never claims restoration. The report retains what the take found even if the task then resolves it.

Before the flash, `test/hil/hil_flash.py` takes the build's segments from agentrc (`segments_from_flash_args`). An FTDI JTAG route (its uid the adapter serial) runs no separate security read: its openocd flash session reads the eFuses itself, so no esptool receipt appears for it. A USB-Serial/JTAG flasher's security state comes first from agentrc's `read_security`, its esptool child run through agentrc's own `run_tracked` (with `REAP_GRACE` and `-v`; a caller's runner would lose its write-ahead entry, so `run=` never reaches it) and its Operation handed to the flash, which agentrc refuses unless that child is proven ended (`done`); one `pending` or `unknown` goes in the pending record and stops the board as above, its receipt named `esptool child, record <record>`, or an unreceipted entry when it left none. `read_security` runs the esptool package of the interpreter of the `esptool` on PATH, whatever its version, which its `source` records; the bench ran 5.2.0 and 5.3.1. Another version goes in a versioned venv first on PATH (`python3 -m venv ~/tmp/esptool-5.3.1-venv && ~/tmp/esptool-5.3.1-venv/bin/pip install esptool==5.3.1 'bitstring<5'`, then `PATH=~/tmp/esptool-5.3.1-venv/bin:$PATH` for the run), never over a host's own esptool. The `esptool` flasher's `write_flash` runs the same esptool, and 5.3.1 accepts the underscore spellings it passes (`write_flash`, `--before=default_reset`, a build's `--flash_mode`) with deprecation warnings.

- `hil_test.py` self-locks each board for its flash+test (holder reason `hil_test.py`). A locked board fails immediately (`<board>  Failed: board locked: {holder info}`) without flashing — in CI, re-run the failed job later. A board refused by a live legacy cleanup holder (`hil` Board locks) fails the same way but gets a `recovery-blocker` cell naming the holder instead of `board-locked`, and is returned as a blocker, never re-run. A board the busy check refuses fails the same way with a `probe-busy` cell, `❌ probe in use by pid <pid> (<command>)` or `❌ probe check: <why>`, and is returned not-run; the take's open failures still go in `previous-cleanup-failure`.
- For usbtest bring-up or case diagnosis, load the `usbtest` skill before a manual case run; its `run_case.py` takes and releases the lock itself, through its board task (above). This contract still supplies the lock helper, the lock names and rig selection.
- For hardware work outside `hil_test.py` (JLink/GDB, manual flashing, `usbtest.py`, serial poking), hold the lock first and release it when done — release is mandatory cleanup. Proceed only when the lookup and the hold both succeeded; on a failure stop, with no hardware work and no `release` (it would end another session's holder):

```bash
LOCK=$(python3 "${AGENTRC_DIR:-$HOME/.claude}"/skills/hil/scripts/hil_boards.py lock "$CONFIG" BOARD) &&
  python3 test/hil/helper/hil_lock.py hold "$LOCK" --reason "why"
# ... hardware work ...
python3 test/hil/helper/hil_lock.py release "$LOCK"
```

- A hold refused by another holder: `hil_lock.py status` gives the holder and reason to report. A holder reason of `hil_test.py` is a battery run, on `ci` usually a CI job mid-test; waiting and the budget follow `hil` Board locks; a `role: cleanup-holder` holder is reported as a recovery blocker, released only through the owning project's recovery procedure, and `hil_lock.py release` refuses to kill it.

- A manual session on a dev-bench board with no entry in this host's HIL config locks it by an agreed board name, with no config: `hil_lock.py hold BOARD --reason "..."` only reserves that name, so verify the probe serial and board identity yourself. A named-board lock needs no config; config-driven tools (`hil_test.py`, `hil_lock.py hold --all`) still need this host's config, and a farm check off `ci` and `tusb` refuses without one.
- Rig-wide operations affect every board, so they hold every board on the host first (`hil` Board locks). Every `hil_reserve.py run` needs every project on the host to load agentrc at or after 2dec666, whose `hil_lock` checks the reservation's host fence (here the `test/hil/agentrc.json` pin CI runs and the rig's installed agentrc, which `python3 test/hil/helper/agentrc.py check` on the rig names; every other project's pin the same), and the farm setup that exempts the lock directory from `/tmp` cleanup; until then no reservation runs. A root-port cycle (`usb_recover.sh root-cycle`, rung 2 of `usb-kernel-recover`) runs only through agentrc's `hil_reserve.py`, with one `--roster` per roster of this host (Hosts/rosters): `python3 "${AGENTRC_DIR:-$HOME/.claude}"/skills/hil/scripts/hil_reserve.py run root-cycle <busport> --roster <roster> --roster <roster> ... --reason "..."`. It refuses when a device under that root port is not explained by those rosters, holds every board of every roster in one process around the cycle, and releases every lock when it ends unless a descendant of its command survives or its host fence cannot be cleared, which keeps the host; its BLOCKER line says `holding` or `released` and how to release (`hil` Board locks). Unless the cycle ended clean with every device back, the blocker and unproven receipts are logged on every board; the next task reports them. A hub power cycle is of one leaf's port and runs only through `hil_reserve.py run hub-cycle <busport>`, the leaf's busport, with the same rosters and `--reason`; `usb-kernel-recover` says which leaf may be cycled. A rig-wide step that `hil_reserve.py run` has no verb for (section 3a's exception below, `usb-kernel-recover` section 5's `uhubctl ... -a on`, and its sysrq and hypervisor rungs once the user approved them) takes a manual hold, never a step that has a verb: `hil_lock.py hold --all --reason "..."` (this host's config as the farm check picks it, else `test/hil/local.json`; it refuses when that is missing and no `--config` names one) plus, when the host's other rosters (Hosts/rosters) have lock names that config lacks, one `hil_lock.py hold <names> --reason "..."` for those names alone (a name the first hold took refuses the second). Proceed only when every hold succeeded; on a refusal, `hil_lock.py release` a name of each hold you took, never `release --all`, then wait within the budget or return the holder (`hil` Board locks). A hub reconfigure (`usb-kernel-recover` section 3a, one hub's children failing enumeration) runs through `hil_reserve.py run hub-authorize <hub busport> --hub-id <vid:pid> --hub-board <lock> ...`, with the same rosters and `--reason` as a root-port cycle, but for section 3a's exception (a hub a released blocker left at `authorized` 0, restored under the hold above); it stays refused until the rig's installed `usb_recover` is refreshed by `hil-farm-setup`, and section 3a and its `--help` have the declarations. A controller operation (`usb-kernel-recover`'s `pci-rebind`, `pci-bind`, for a dead controller) runs only through `hil_reserve.py run pci-rebind <pciaddr>` (`pci-bind <pciaddr>` for a controller left driverless), with the same rosters and `--reason` as a root-port cycle; its `--help` has what it checks, holds and judges. It also stays refused until the rig's installed `usb_recover` is refreshed by `hil-farm-setup`.
- `hil_lock.py status` lists holders. Locks auto-release when the holder process dies (kernel flock); `/tmp` clears on reboot.
- Forcing past a lock, only when `hil` Board locks allows it for that board: `HIL_NO_BOARD_LOCK=1 python3 test/hil/hil_test.py -b <that board> ...` bypasses the guard without killing the holder. It bypasses every board the run selects, so name no other; set it on that one command, never exported, since `hil_remote.py` forwards `HIL_*` to the rig. It risks colliding with whatever holds it. The busy check still runs and a failed cleanup is still logged, while a restoration resolves nothing; `run_case.py` and `wedge_drill.py` ignore the variable.

## Results

Interactively, the summary table is shown with its footer counts; commentary covers a notice from the
list below, a retry, a wedged board.

A delegated run (`hil-operator`) builds its output, from the directory the run wrote its
report to, with:

```bash
python3 test/hil/helper/hil_report.py <config> -b BOARD [-b BOARD...]
```

Copy it verbatim (`hil` Reporting): rows are named per variant, a variant name need not start with the board
name, and lock contention is a cell rather than a phrase, so any of it re-derived by hand has come
out wrong before. What it cannot show is in Limits; where Verdicts needs it, it is read from
the run's output (`Skip (no binary)` and `Skipped` lines; each red usbtest row's last
`device/usbtest` failure line and, in full failure output, usbtest's per-case JSON), never from
the reply, which stays the JSON the operator returns: the launcher keeps the operator's transcript.
`testedHead` for a review row is the build receipt's head (Build), or HEAD of the tree a local run built.
`hil_test.py` exits with its failure count (capped at 125); `hil_report.py` exits 0 whenever it
wrote its JSON, a failing one included: read `pass`, never its exit. It exits 1 without JSON when
the report is missing or of an unknown schema or version: the sidecar carries agentrc's
`hil_report_core` metadata (`_hil`: attempt id, predecessor, how the run ended) beside its own
fields, and every attempt a later one replaced is kept under `hil_report.attempts/`. `results` has exactly one
entry per requested board. `pass` is the verdict of
this report snapshot: every row can pass on an aborted or no-boards run, so the run-level
`caveat` (aborted, no boards; empty on every other run) gates it. `--accumulate`
clears an earlier attempt's caveat by design, so the verdict of a retry sequence is the caller's,
and a re-run's own caveat fails the sequence. `python3 test/hil/helper/hil_report.py sequence <config> [-b BOARD]...
[--report-dir DIR]` prints that sequence verdict from every linked attempt (agentrc's `sequence_verdict`:
`{current, sequence}`; every board an attempt selected decides whether the next is an eligible retry, and a board passes only with a passing test cell), with the same exits; a run that could not publish its report leaves a withdrawal
record (`HIL report unavailable` notice) that blocks the sequence. Each row's `wedged`
is the report's own verdict (a `board-wedged` cell: a confirmed hang, or one the battery could
not rule out) and is copied with the row; the
top-level `wedged` names requested boards, never a variant row name.
A run refused with `board(s) not in <config>` (`hil_test.py`) or `not in the config: ...`
(`hil_remote.py`) is re-run without the unknown names only while
a known name remains — an empty `-b` list runs every configured board — keeping the full
requested list on the `hil_report.py` call, which emits a `ran: false` row for each unknown
board. When no run started (a missing config, every name unknown, a refused hold with no
permitted retry, a scope gap, no build for the head), it authors the rows instead: one per requested
board, `ran: false`, `pass: false`, `locked` as observed, the reason in `detail`, top-level
`pass: false`, `caveat` empty — and reads no stale report.

The operator retries a test failure once, under `hil`'s Caller rules (how: below); any other
outcome returns to the caller as it is. The whole board set goes to ONE run (Execution); a
locked board is admitted again, once its holder releases and within the budget, by a hand-scoped
`--accumulate -b <board>` run (below) carrying the original `-t`/`-bt` selection, which is not the
retry. A board still wedged after usbtest's
in-run recovery (Recovery) is reported for a separately dispatched recovery action.

**First check what sits above the table.** These notices can appear there; match on a
PREFIX, since each carries trailing detail:

- `**HIL run aborted: worker pool timed out after …s.**`,
  `**HIL run aborted: a worker raised …**` and `**HIL run interrupted by SIGTERM.**` (or
  `SIGINT`) — the pool guard fired, a board raised, or the run was stopped. The
  notice counts what happened: "N board(s) below finished and are this run's; K never
  reported and are NOT in the table: <names>. The re-run spec covers those", plus, when
  `check_build.py` refused a board under `--build`, ", and the M whose build check_build.py
  refused: <names>." The N finished boards' rows are this run's: report them. The K named
  boards are not this run's whatever the table shows — on a fresh run they have no row, on
  an `--accumulate` retry a previous attempt's row survives under the notice and
  `hil_report.py` still folds it into `results` as ran — so name them as not run. The M
  refused boards DO have a `build refused` row, reported ran=false/pass=false (not run,
  failed), but sit outside N; the `<config>.failed` re-run spec covers both K and M. Never
  `"pass": true`.
- `**HIL run aborted: config error: …**` and `**HIL run aborted: No boards left: check_build.py
  refused every build (…)**` — boards were selected but none was tested: a roster error or,
  under `--build`, `check_build.py` refusing every board. A fresh run shows no table on the
  first; an `--accumulate` run keeps the previous attempt's rows under the notice, and they are
  not this run's. On the all-refused-build case, a fresh run AND an `--accumulate` run alike
  write every board's `build refused` row as this run's — report them ran=false/pass=false;
  `--accumulate` also keeps an earlier LOCKED/WEDGED cell for that board, and the
  `<config>.failed` re-run spec is written or refreshed to name the boards. The exit code is
  nonzero; never `"pass": true`.
- `**HIL run selected no boards.**` — the filters intersected to nothing. A fresh run shows
  no table; an `--accumulate` run keeps the previous attempt's rows under the notice, and
  they are not this run's. The exit code is nonzero. Report the filter the message shows,
  never `"pass": true`.

The operator's retry (above) runs with `-v`; `hil`'s gate on it matters here because the `.failed` spec
lists locked and wedged boards too, and an accumulated retry would clear a caveat the caller
must keep. Retry from the `<config>.failed` spec the run just wrote, which
already begins with `--accumulate` and restricts each board to its failed tests. A hand-scoped
`-b <board>` retry MUST pass `--accumulate` too: a fresh run unlinks the report, replacing the
whole-fleet table with a one-row table. A usbtest battery that ran every case is final:
never retried, its FAIL, NOTRUN or HUNG cases go to the `usbtest` skill for diagnosis. One that
stopped early (BUDGET cases) is retried like any other failure, under the same gate.
The spec still lists a final battery: before the retry, drop `device/usbtest` from that board's
`-bt`, or the board's `-b` and `-bt` both when it lists nothing else. `-bt` is per board, so this
also drops the battery of a variant of that board that stopped early: report that variant's BUDGET
cases as not run. A board the spec lists with no `-bt` and whose battery is final is dropped too:
reported, never retried. With no board left there is no retry: a bare `--accumulate` runs every
board.
If a board or fixture stops enumerating, or a tool of
yours hangs in D state, that is a wedge: save `dmesg | tail -50` as an artifact beside the
report (never into the report's rows) and name the board in `wedged`, without recovering it.
If a retry is still not enough, an interactive
session may add temporary debug prints to `hil_test.py`; a non-editing operator returns the
failure for diagnosis instead.

### Verdicts

The caller maps each requested board onto the `hil` verdicts from the copied output:

- blocker: a `board-wedged` cell (a row's `wedged`) or the board in the operator's top-level
  `wedged`; a `cleanup-pending` cell, which the report folds as a FAIL and never as `wedged` (an
  `openocd_esp` operation left not proven ended, recovered under Recovery, never retried); a `recovery-blocker` cell
  (refused by a live legacy cleanup holder, its holder in `detail`: never waited on or retried, and `sequence`
  keeps it a blocker after a later attempt's pass); an `HIL run aborted`
  notice, the boards it never reported included; a launched run that left no report.
- fail: a FAIL cell, or a usbtest FAIL case. A HUNG case the in-run recovery cleared is not a
  blocker by itself; the row's `wedged` decides.
- not-run: `locked`, `build refused`, a `lock-unavailable` cell (the host's lock dir is unusable: rig-side, not
  re-admitted until it is repaired), a `probe-busy` cell (a live user of the board's probe, or a busy check that could
  not rule one out: re-run once the probe is free), a board not in the config, a run that never started (the
  cases Results lists); a FAIL cell whose row's output shows the flash failed before any test
  ran, and a usbtest row red only from NOTRUN or BUDGET cases, though the report folds both as
  failures (Limits); a skipped test (`Skip (no binary)`), which its row lists in `skipped` and folds
  `pass: false`, while the row's other cells keep their own verdicts.
- pass: every requested test ran and passed; a row with a skipped requested test is not a pass
  for that test, and the copied output stays as it is.

## Recovery

A board whose usbtest battery reported the device wedged (a HUNG case the in-run recovery could not clear, or a device it could no longer identify afterwards) gets a `board-wedged` cell and the rest of its examples are skipped for that run; that in-run recovery is a probe reset, or a reflash where the flasher has no reset. No admission marker blocks the next run. Before a board's first flash, a run without `--skip-flash` looks for a D-state `testusb` on that board's usbfs node, which a cancelled or killed run leaves behind, and resets the board through its convoy-safe recovery flasher (`flasher_recover`, else `flasher`); a board it cannot free is reported `board-wedged` without being flashed. The sweep is recovery inside the run's board task, after admission: a DUT-side process never refuses the board. A stray on a board outside the run is not swept. Interactively, follow `usb-kernel-recover` from its triage before running it again; a delegated run follows Results. `usb-kernel-recover` shows what a real wedge looks like and how to clear it; `usb-kernel-debug` explains WHY the kernel rejected a device (dmesg analysis).

A dispatched recovery action is its own operation, never part of a run: the prompt names one
board, its busport, the rung ceiling, the budget and the reservation. Follow `usb-kernel-recover`
from its triage up to that ceiling and never above it, holding the rig-wide reservation (Reservation) for every rig-wide rung.
The skill is the installed agentrc's: `"${AGENTRC_DIR:-$HOME/.claude}"/skills/usb-kernel-recover/SKILL.md`, its script
`"${AGENTRC_DIR:-$HOME/.claude}"/skills/usb-kernel-recover/scripts/usb_recover.sh` run under `sudo` by that path,
quoted as shown, except a root-port cycle, a hub power cycle, a hub reconfigure or a controller operation, which runs as
Reservation says, through its `hil_reserve.py run`; a host without that install, `tusb` so far, has no shared
recovery until it has one.
Rung 1 resets through the board's recovery flasher (`flasher_recover`, else `flasher`); one that
is not `convoy_safe`, JLinkExe included, runs only behind `usb_recover.sh shield` on the board's
busport, unshielded afterwards;
sysrq and the hypervisor rungs need the user and are returned as the blocker in a headless run.
Report the cleanup explicitly: the board's state, plus any shield record or hold still standing.

A `cleanup-pending` cell has one of two causes. One for a pending `openocd_esp` cleanup, like a farm check row whose cleanup names an `openocd_esp` receipt, has released its lock with the failure logged. A `board task ended with errors; <lock>: ...` cell is the lock's own failure, and its `describe()` text says how the lock ended: a failure `NOT logged`, or a record not cleared, kept the holder record for the next take to log found-left, so the board's `/tmp/tinyusb-hil-locks/<lock>.cleanup.jsonl` may hold no failure for it yet (`hil_lock.py status` shows that record as `stale`). A recovery dispatch names the board and the failure, logged or that cell's, and takes a normal hold under its lock name (Reservation); a hold refused because a `lock NOT released` task's process still lives is reported with its holder (`hil` Board locks). Under that hold it reads the open failures with `hil_lock.py status`: for a cell whose failure was not logged, the `found-left` failure its own take logged from the retained record is the failure it names before going on; with no such entry (a bypassed lock keeps no record, or the take could not log it) the cell's text is the only evidence, and the board needs separately reviewed recovery. It ends each retained session with `python3 "${AGENTRC_DIR:-$HOME/.claude}"/skills/hil/scripts/hil_openocd_esp.py end --receipt <receipt>`. Exit 0 proves that session ended; `targetReset: false` in the result means the target was left as the session left it, so the board gets a flash or reset before it is trusted. Exit 1, or an unproven init, needs separately reviewed recovery; agentrc's `hil` skill (`hil_openocd_esp.py end`) says which session `end` resets and which it refuses. An `esptool child, record <record>` receipt has no `end`: it must recheck `done` through agentrc's `hil_process.recheck`. A native session record whose receipt file was unwritten, or an unrecheckable receipt, needs separately reviewed recovery too. Under the same hold, `python3 "${AGENTRC_DIR:-$HOME/.claude}"/skills/hil/scripts/hil_openocd_esp.py pending --serial <probe serial>` (the flasher uid: the USJ's MAC, or the FTDI adapter's serial) prints what the probe's pending record lists, each entry's kind and whether it ended, and the refusal with its remedy, exiting 1 while one is open; the record clears itself once every entry has ended. An unreceipted entry or an unreadable record clears only with the reviewed recovery's note: `... pending --serial <probe serial> --note '<what proved it ended>'`, logged to the record's `.cleared.jsonl`. Release the recovery task's own hold when its work ends; a failed cleanup is logged, never kept locked for another task. Only after restoring the board, `resolve_restored` records which failures' own evidence is resolved.

A live cleanup holder from an older helper is the legacy exception: its flock still blocks admission. A recovery dispatch naming that holder ends its sessions and uses `python3 test/hil/helper/hil_lock.py release --token <token>` only once their cleanup is proven. A stale record on a free flock is logged by the next take, never taken over or manually unlocked.

## Limits

`hil_lock.py` fails closed: a lock dir, lock file or holder record it cannot use refuses the board before any
hardware access, as `<board>  Failed: board lock unavailable: <OS error>` with a `lock-unavailable` cell of
`❌ board lock unavailable: <OS error>`.

`hil_report.py` still folds two things: a FAIL cell from a flash that failed before any test ran is folded
`ran: true`, and a red usbtest cell is `❌ passed/total` whichever cases made it red; the `device/usbtest` failure
line lists those cases per status (`FAIL: [...]; HUNG: [...]; NOTRUN: [...]; BUDGET: [...]`). A skipped cell
(`Skip (no binary)`) is listed in the row's `skipped` and the row folds `pass: false`. `--accumulate` keeps each
changed row's earlier cells in the sidecar's `history`, oldest first, which `summarize()` exposes per board.
A pool-guard or abort report written over an unreadable sidecar keeps the earlier Markdown below its
table as labelled legacy text: those rows are in no JSON, and no verdict is read from them.

A board whose flasher probe has no VCOM (or whose BSP has no UART) uses RTT as its console — "No serial device found for /dev/serial/by-id/…" on every host test is the symptom. Config: `"logger": "rtt"` (jlink flashers only) plus a self-named variant carrying the define — `"variant": [{"name": "<board>", "defines": ["LOGGER=rtt"]}]` — and prebuilt example sets must carry the same `-DLOGGER=rtt`. Details: the `rtt` skill.

## Harness tests

Unit suites (no hardware) live in `test/hil/test/test_*.py`; the `hil-test` pre-commit hook
runs every `test_hil*.py`, `change-impact-test` `test_change_impact.py`, `test_ci_metrics.py` and
`test_hil_util.BottomLayer`. `test_change_impact.py` covers only selection, `test_ci_metrics.py`
only the code-size plumbing; the build and pool guards live in `test_hil_bounded.py` and
`test_hil_util.py` (the bounded sysfs reads' and the runner's own tests are agentrc's, with the modules); `test_hil_flash.py`
covers the flash adapters, the provider's loading and the rosters by its rules, `test_hil_report.py` the report document, `test_hil_rtt.py` and `test_hil_agentrc.py` how the harness loads agentrc's scripts and `test_hil_farm_check.py` the farm check's profile and its launcher's wiring to the
engine. Run them all when changing `test/hil`:
`for f in test/hil/test/test_*.py; do python3 "$f"; done` (about a minute, half of it
`test_hil_bounded.py`'s deliberate hang/timeout simulation).
