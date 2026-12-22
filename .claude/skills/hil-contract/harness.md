# HIL harness internals

For authors of the harness, its scripts and the CI jobs that run them; the contract is [SKILL.md](SKILL.md), read first.

## Loading agentrc

The harness's shared scripts (the lock mechanics, the bounded sysfs reads and bus scan of `test/hil/helper/usb_observe.py`, the RTT console, and the `hil` skill's Flashers: the bounded command runner behind `test/hil/helper/hil_util.py` and the per-flasher commands and pyOCD launcher behind `test/hil/hil_flash.py`) are loaded by `test/hil/helper/agentrc.py` through agentrc's `hil_load` (one module per file per process) from the agentrc it selects: a `.agentrc/` that `hil_remote.py` staged at the tree's root, else in CI (`CI` or `GITHUB_ACTIONS` true) the commit `test/hil/agentrc.json` pins, fetched into `lib/agentrc` by `python3 test/hil/helper/agentrc.py fetch`, else the installed agentrc, `"${AGENTRC_DIR:-$HOME/.claude}"`, never fetched; `python3 test/hil/helper/agentrc.py check` prints which. Missing, off the pin, of another `agentrc_source.py` API, unlike its staged manifest or lacking a file of its scripts' closure, every HIL entry point refuses before any board access.

## Interrupted board task

Limit (`hil_lock.BoardTask`'s): a signal that lands as the task's `__exit__` is entered leaves the flock held while the process lives. No entry point goes on after one: `hil_test.py` runs each board in a process of its own (`run_boards`) that ends with its task or its interrupt, and `run_case.py` and `wedge_drill.py` exit after their one task, so the flock goes with the process and the next take logs the record.

## Stop handling

- In CI the run step `exec`s `hil_test.py`, since a cancelled step's runner (v2.338.0) signals only the step's own
  process: SIGINT, SIGTERM 7.5 s later, SIGKILL 2.5 s after that. `HIL_STOP_GRACE_S: '5'` keeps the report inside that
  window, and the next step, `test/hil/helper/wait_job_processes.py`, waits up to 120 s for the board processes left
  ending their cleanup before the runner SIGKILLs, at the job's end, every process with the job's
  `RUNNER_TRACKING_ID`. A job timeout's budget for that wait is unverified.
- No signal is lost as a board process forks: the run blocks SIGINT and SIGTERM until the process is enrolled, so its
  stop reaches it, and the process until its handlers are in, so one sent to it then ends it before its board starts.

## `openocd_esp` and `read_security`

The provider lists each session and esptool child before starting it, so an interrupted operation is judged by what its pending record lists, an entry still unreceipted there going in as unrecheckable evidence, never as a proven cleanup; an interrupt before any entry is listed started nothing, so the board's failure is logged with no receipts and a later successful park resolves it.

Before the flash, `test/hil/hil_flash.py` takes the build's segments from agentrc (`segments_from_flash_args`). An FTDI JTAG route (its uid the adapter serial) runs no separate security read: its openocd flash session reads the eFuses itself, so no esptool receipt appears for it. A USB-Serial/JTAG flasher's security state comes first from agentrc's `read_security`, its esptool child run through agentrc's own `run_tracked` (with `REAP_GRACE` and `-v`; a caller's runner would lose its write-ahead entry, so `run=` never reaches it) and its Operation handed to the flash, which agentrc refuses unless that child is proven ended (`done`); one `pending` or `unknown` goes in the pending record and stops the board as [SKILL.md](SKILL.md)'s Reservation says, its receipt named `esptool child, record <record>`, or an unreceipted entry when it left none.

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
