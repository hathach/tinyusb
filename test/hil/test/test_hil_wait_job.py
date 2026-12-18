#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# helper/wait_job_processes.py: waits for the processes carrying the job's RUNNER_TRACKING_ID, never
# for itself, its ancestors or another job's.
# Run directly:
#   python3 test/hil/test/test_hil_wait_job.py
import os
import subprocess
import sys
import unittest
import uuid

if not sys.platform.startswith('linux'):
    raise unittest.SkipTest('reads /proc')

SCRIPT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'helper', 'wait_job_processes.py')


def _sleeper(seconds: float, tracking_id: str) -> subprocess.Popen:
    return subprocess.Popen([sys.executable, '-c', f'import time; time.sleep({seconds})'],
                            env={**os.environ, 'RUNNER_TRACKING_ID': tracking_id})


def _wait(tracking_id: str, timeout: float) -> subprocess.CompletedProcess:
    env = {k: v for k, v in os.environ.items() if k != 'RUNNER_TRACKING_ID'}
    if tracking_id:
        env['RUNNER_TRACKING_ID'] = tracking_id
    return subprocess.run([sys.executable, SCRIPT, '--timeout', str(timeout), '--interval', '0.05'],
                          env=env, capture_output=True, text=True, timeout=30)


class WaitJobProcesses(unittest.TestCase):
    def setUp(self):
        self.job = f'test-{uuid.uuid4()}'
        self.procs = []

    def tearDown(self):
        for p in self.procs:
            p.kill()
            p.wait()

    def test_nothing_left_returns_at_once(self):
        r = _wait(self.job, 5)
        self.assertEqual((r.returncode, r.stdout), (0, ''))

    def test_waits_for_a_tracked_process_to_end(self):
        self.procs.append(_sleeper(1, self.job))
        r = _wait(self.job, 10)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn(f'{self.procs[0].pid} ', r.stdout)
        self.assertIn('all ended', r.stdout)

    def test_names_what_outlives_the_timeout(self):
        self.procs.append(_sleeper(30, self.job))
        r = _wait(self.job, 0.3)
        self.assertEqual(r.returncode, 1)
        self.assertIn(f'::warning::still running after 0.3s', r.stdout)
        self.assertIn(str(self.procs[0].pid), r.stdout)

    def test_ignores_another_jobs_process(self):
        self.procs.append(_sleeper(30, f'other-{self.job}'))
        self.assertEqual(_wait(self.job, 0.3).returncode, 0)

    def test_outside_a_job_refuses(self):
        r = _wait('', 1)
        self.assertEqual(r.returncode, 2)
        self.assertIn('RUNNER_TRACKING_ID is not set', r.stderr)


if __name__ == '__main__':
    unittest.main()
