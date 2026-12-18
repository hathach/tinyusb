#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Wait, bounded, for the processes a GitHub runner's job-end cleanup would kill.

On a cancel the runner signals only a step's own process (SIGINT, 7.5 s, SIGTERM, 2.5 s, then SIGKILL:
actions/runner v2.338.0 ProcessInvoker.CancelAndKillProcessTree), and at the job's end it SIGKILLs every
process still carrying the job's RUNNER_TRACKING_ID (JobExtension, "Cleaning up orphan processes").
hil_test.py's board processes can outlive the run step, ending their cleanup: this waits for them first.

Exit 0 once none is left, 1 past --timeout (each left process named), 2 outside a runner job."""
import argparse
import os
import sys
import time


def _ancestors() -> set:
    """This process and its ancestors: they carry the job's id too, and end only after this one."""
    pids, pid = set(), os.getpid()
    while pid > 1 and pid not in pids:
        pids.add(pid)
        try:
            with open(f'/proc/{pid}/stat', encoding='utf-8', errors='replace') as f:
                pid = int(f.read().rsplit(')', 1)[1].split()[1])
        except (OSError, IndexError, ValueError):
            break
    return pids


def tracked(tracking_id: str, skip: set) -> list:
    """(pid, command line) of each readable process, `skip` aside, whose environment carries
    RUNNER_TRACKING_ID=`tracking_id`; a zombie's empty environment never does."""
    marker, left = f'RUNNER_TRACKING_ID={tracking_id}'.encode(), []
    for name in os.listdir('/proc'):
        if not name.isdigit() or int(name) in skip:
            continue
        try:
            with open(f'/proc/{name}/environ', 'rb') as f:
                if marker not in f.read().split(b'\0'):
                    continue
            with open(f'/proc/{name}/cmdline', 'rb') as f:
                cmd = f.read().replace(b'\0', b' ').decode(errors='replace').strip()
        except OSError:   # gone, or another user's
            continue
        left.append((int(name), cmd))
    return left


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument('--timeout', type=float, default=120, help='seconds to wait (default 120)')
    p.add_argument('--interval', type=float, default=1, help=argparse.SUPPRESS)
    args = p.parse_args()
    tracking_id = os.environ.get('RUNNER_TRACKING_ID', '')
    if not tracking_id:
        print('wait_job_processes: RUNNER_TRACKING_ID is not set: not in a runner job', file=sys.stderr)
        return 2
    skip, deadline, named = _ancestors(), time.monotonic() + args.timeout, False
    while left := tracked(tracking_id, skip):
        if not named:
            print('waiting up to %gs for: %s' % (args.timeout, '; '.join(f'{pid} {cmd}' for pid, cmd in left)),
                  flush=True)
            named = True
        if time.monotonic() >= deadline:
            print('::warning::still running after %gs, left to the runner\'s job-end kill: %s'
                  % (args.timeout, '; '.join(f'{pid} {cmd}' for pid, cmd in left)), flush=True)
            return 1
        time.sleep(args.interval)
    if named:
        print('all ended', flush=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
