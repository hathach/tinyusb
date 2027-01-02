#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# pr_comment.yml's HIL steps, their real shell run on artifact layouts download-artifact leaves.
# Stdlib only, plus jq for the gh stub.
# The step slicer stays stdlib-only, not yaml, so these run where PyYAML is missing.
#   python3 test/hil/test/test_hil_pr_comment.py
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
import uuid
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
WORKFLOW = REPO / '.github' / 'workflows' / 'pr_comment.yml'

# --jq is gh's own filter: the stub applies it with jq to the fixture pages, as gh does per page
GH_STUB = '''#!/bin/bash
echo "gh $*" >> "$GH_LOG"
[ -n "$GH_FAIL" ] && exit 1
while [ $# -gt 0 ]; do
  if [ "$1" = --jq ]; then exec jq -r "$2" "$GH_PAGES"; fi
  shift
done
cat "$GH_PAGES"
'''


# hil_test.py on a cancel: a board process outlives it, in its cleanup until the test has seen it waited for
HARNESS_STUB = '''import pathlib, signal, subprocess, sys, time
def stop(*_):
    pathlib.Path('report').write_text('interrupted')
    subprocess.Popen([sys.executable, 'board.py'], start_new_session=True, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL)
    sys.exit(130)
signal.signal(signal.SIGINT, stop)
pathlib.Path('running').touch()
time.sleep(10)
'''
# bounded, so a failed test leaves no process
BOARD_STUB = '''import pathlib, time
end = time.monotonic() + 30
while time.monotonic() < end:
    if pathlib.Path('waited-for').exists():
        pathlib.Path('parked').touch()
        break
    time.sleep(0.02)
'''


def job_step(name, job='hil-comment'):
    """The text of the step `name` of `job`, up to the next step."""
    text = WORKFLOW.read_text(encoding='utf-8')
    job = text[text.index(f'\n  {job}:\n') + 1:]
    job = job[:re.search(r'^  \S', job[1:], re.M).start() + 1]
    i = job.index(f'      - name: {name}\n')
    nxt = job.find('\n      - name: ', i + 1)
    return job[i:nxt if nxt >= 0 else len(job)]


def step_script(name, job='hil-comment'):
    block = job_step(name, job)
    if one := re.search(r'^        run: ([^|\s].*\n)', block, re.M):
        return one[1]
    body = block[block.index('        run: |\n') + len('        run: |\n'):]
    lines = []
    for line in body.splitlines():
        if line.strip() and not line.startswith(' ' * 10):
            break
        lines.append(line[10:])
    return '\n'.join(lines).rstrip() + '\n'


def step_names():
    text = WORKFLOW.read_text(encoding='utf-8')
    return re.findall(r'^      - name: (.+)$', text, re.M)


@unittest.skipUnless(shutil.which('jq') and os.name != 'nt', 'needs bash and jq')
class TestHilReportLayout(unittest.TestCase):
    """download-artifact v5 extracts a lone matching artifact into `path` itself, several each into
    `path/<artifact name>/`. The comment and sysview_ci.py read the rig from hil-reports/hil-report-<rig>/."""

    def setUp(self):
        self.d = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.d)
        stubs = self.d / 'bin'
        stubs.mkdir()
        (stubs / 'gh').write_text(GH_STUB)
        (stubs / 'gh').chmod(0o755)
        (self.d / 'runner').mkdir()
        self.reports = self.d / 'hil-reports'
        self.env = {**os.environ, 'PATH': f'{stubs}{os.pathsep}{os.environ["PATH"]}', 'REPO': 'x/y', 'RUN_ID': '42',
                    'RUNNER_TEMP': str(self.d / 'runner'), 'GITHUB_OUTPUT': str(self.d / 'out'),
                    'GH_LOG': str(self.d / 'gh.log'), 'GH_PAGES': str(self.d / 'pages.json'),
                    'GITHUB_RUN_ATTEMPT': '2'}
        self.env.pop('GH_FAIL', None)

    def artifacts(self, *pages):
        """The run's artifact listing as `gh api --paginate` prints it: one object per page."""
        self.pages(*({'artifacts': [{'name': n} for n in page]} for page in pages))

    def pages(self, *pages):
        (self.d / 'pages.json').write_text('\n'.join(map(json.dumps, pages)))

    def report(self, d, md, attempt_md=None, run_attempt=None):
        d.mkdir(parents=True)
        if run_attempt is not None:   # the workflow run's, which hil-fork writes
            (d / 'hil_report.run_attempt').write_text(f'{run_attempt}\n')
        (d / 'hil_report.md').write_text(md)
        (d / 'hil_report.json').write_text('{"rows": []}\n')
        if attempt_md is not None:   # an earlier attempt's table, archived beside the current one
            (d / 'hil_report.attempts' / '1').mkdir(parents=True)
            (d / 'hil_report.attempts' / '1' / 'hil_report.md').write_text(attempt_md)
        (d / 'audio').mkdir()
        (d / 'audio' / 'capture.wav').write_text('pcm')

    def run_step(self, name, job='hil-comment', rc=0, **env):
        r = subprocess.run(['bash', '-e', '-c', step_script(name, job)], cwd=self.d, capture_output=True, text=True,
                           env={**self.env, **env})
        self.assertEqual(r.returncode, rc, r.stdout + r.stderr)
        return r

    def comment(self, **env):
        normalized = self.run_step('Normalize HIL report layout', **env)
        self.run_step('Combine rig reports (one table per rig)', **env)
        return normalized, (self.d / 'hil_combined.md').read_text(encoding='utf-8')

    def gh_calls(self):
        log = self.d / 'gh.log'
        return log.read_text().splitlines() if log.exists() else []

    def test_a_lone_flat_artifact_is_put_back_under_its_name(self):
        self.report(self.reports, '| board | ✅ current |\n', attempt_md='| board | ❌ attempt 1 |\n')
        self.artifacts(['sysview-tinyusb.json', 'code-size-arm-gcc'], ['hil-report-tinyusb.json', 'sysview-x'])
        _, posted = self.comment()
        art = self.reports / 'hil-report-tinyusb.json'
        self.assertEqual(sorted(p.name for p in self.reports.iterdir()), ['hil-report-tinyusb.json'])
        self.assertEqual(sorted(p.name for p in art.iterdir()),
                         ['audio', 'hil_report.attempts', 'hil_report.json', 'hil_report.md'])
        self.assertEqual(self.gh_calls(), ['gh api --paginate repos/x/y/actions/runs/42/artifacts?per_page=100 '
                                           '--jq .artifacts[].name | select(startswith("hil-report-"))'])
        self.assertIn('### tinyusb.json\n', posted)
        self.assertIn('✅ current', posted)
        self.assertNotIn('attempt 1', posted, 'an archived attempt is never shown as the report')
        self.assertNotIn('No HIL run', posted)

    def test_a_lone_flat_unprepared_artifact_says_so(self):
        self.reports.mkdir()
        (self.reports / 'hil_report.unprepared').touch()
        self.artifacts(['hil-report-hfp-iar'])
        _, posted = self.comment()
        self.assertTrue((self.reports / 'hil-report-hfp-iar' / 'hil_report.unprepared').exists())
        self.assertIn('### hfp-iar\n', posted)
        self.assertIn('the latest attempt could not prepare it', posted)

    def test_nested_artifacts_are_left_alone(self):
        self.report(self.reports / 'hil-report-tinyusb.json', '| a | ✅ tinyusb |\n', attempt_md='| a | ❌ old |\n')
        self.report(self.reports / 'hil-report-tinyusb-esp.json', '| b | ✅ esp |\n', attempt_md='| b | ❌ old |\n')
        before = sorted(str(p.relative_to(self.reports)) for p in self.reports.rglob('*'))
        _, posted = self.comment()
        self.assertEqual(sorted(str(p.relative_to(self.reports)) for p in self.reports.rglob('*')), before)
        self.assertEqual(self.gh_calls(), [], 'the names are already in the layout')
        for rig, row in (('tinyusb.json', '✅ tinyusb'), ('tinyusb-esp.json', '✅ esp')):
            self.assertIn(f'### {rig}\n', posted)
            self.assertIn(row, posted)
        self.assertNotIn('❌ old', posted)

    def test_no_artifact_posts_no_run(self):
        _, posted = self.comment()
        self.assertEqual(self.gh_calls(), [])
        self.assertFalse(self.reports.exists())
        self.assertIn('No HIL run for this push', posted)

    def test_a_forks_report_says_whose_harness_ran(self):
        fork = {'FORK': 'true', 'PR': '7', 'RIG_URL': 'https://x/runs/9', 'RIG_RESULT': 'failure'}
        (self.d / 'test').symlink_to(REPO / 'test')
        (self.d / 'tools').symlink_to(REPO / 'tools')
        self.pages([{'filename': 'src/tusb.c'}, {'filename': 'test/hil/hil_test.py'}])
        _, posted = self.comment(**fork)
        self.assertIn('[Rig run](https://x/runs/9)', posted)
        self.assertIn('not run on the rig:_ `test/hil/hil_test.py`\n', posted)
        self.assertIn('the rig jobs left no report', posted)
        self.assertNotIn('no affected boards', posted)
        _, posted = self.comment(**{**fork, 'RIG_RESULT': 'skipped'})
        self.assertIn('no affected boards', posted)
        self.assertNotIn('Rig run', posted)
        self.report(self.reports / 'hil-report-tinyusb.json', '| a | ✅ |\n', run_attempt='2')
        (self.reports / 'hil-report-tinyusb.json' / 'hil_report.fork.md').write_text('_Firmware of a fork_\n')
        _, posted = self.comment(**fork, GH_FAIL='1')
        self.assertIn('could not be read', posted)
        self.assertIn('### tinyusb.json\n\n_Firmware of a fork_\n\n| a | ✅ |\n', posted)

    def test_a_fork_rig_without_a_report_is_named(self):
        (self.d / 'test').symlink_to(REPO / 'test')
        (self.d / 'tools').symlink_to(REPO / 'tools')
        self.pages([{'filename': 'src/tusb.c'}])
        fork = {'FORK': 'true', 'PR': '7', 'RIG_URL': 'https://x/runs/9', 'RIG_RESULT': 'failure'}
        missing = '### {}\n\n_HIL report unavailable: this rig left no report (see the job log)._\n'
        self.report(self.reports / 'hil-report-tinyusb.json', '| a | ✅ |\n', run_attempt='2')
        _, posted = self.comment(**fork)
        self.assertIn('### tinyusb.json\n\n| a | ✅ |\n', posted)
        self.assertIn(missing.format('hfp.json'), posted)
        self.assertEqual(posted.count('left no report'), 1, posted)
        _, posted = self.comment(FORK='false')
        self.assertNotIn('hfp.json', posted, "build.yml's rigs are a selection")
        self.report(self.reports / 'hil-report-hfp.json', '| b | ✅ |\n')
        _, posted = self.comment(**fork)
        self.assertNotIn('left no report', posted)
        shutil.rmtree(self.reports / 'hil-report-tinyusb.json')
        _, posted = self.comment(**fork)
        self.assertIn(missing.format('tinyusb.json'), posted)

    def test_a_fork_table_this_attempt_did_not_make_says_so(self):
        fork = {'FORK': 'true', 'PR': '7', 'RIG_URL': 'https://x/runs/9', 'RIG_RESULT': 'failure', 'GH_FAIL': '1'}
        earlier = '⚠️ _From an earlier attempt: the latest did not re-run this rig, or got no report from it._\n\n'
        d = self.reports / 'hil-report-hfp.json'
        self.report(d, '| b | ✅ |\n')
        self.report(self.reports / 'hil-report-tinyusb.json', '| a | ✅ |\n', run_attempt='2')
        for attempt, label in (('2\n', ''), ('1\n', earlier), (None, earlier)):
            with self.subTest(attempt):
                (d / 'hil_report.run_attempt').unlink(missing_ok=True)
                if attempt:
                    (d / 'hil_report.run_attempt').write_text(attempt)
                _, posted = self.comment(**fork)
                self.assertIn(f'### hfp.json\n\n{label}| b | ✅ |\n', posted)
                self.assertIn('### tinyusb.json\n\n| a | ✅ |\n', posted)
        _, posted = self.comment(FORK='false')
        self.assertNotIn('earlier attempt', posted, "build.yml's reports carry no attempt")

    def test_a_rig_report_carries_its_attempt(self):
        """Prepared or not, what the rig uploads is this attempt's to the comment."""
        (self.d / 'bin' / 'python3').write_text('#!/bin/bash\nexit "$PREPARE_RC"\n')
        (self.d / 'bin' / 'python3').chmod(0o755)
        d = self.reports / 'hil-report-hfp.json'
        upload = job_step('Upload HIL report', 'hil-fork')
        for rc in (0, 1):
            with self.subTest(rc=rc):
                shutil.rmtree(self.reports, ignore_errors=True)
                self.report(d, '| b | ✅ |\n')
                self.run_step('Prepare HIL report', 'hil-fork', rc=rc, HIL_REPORT_DIR=str(d), PREPARE_RC=str(rc))
                if rc:
                    self.assertEqual(sorted(p.name for p in d.iterdir()),
                                     ['hil_report.run_attempt', 'hil_report.unprepared'])
                for p in d.glob('hil_report.*'):
                    self.assertIn(f'/hil-report/{p.name}\n', upload)
                _, posted = self.comment(FORK='true', RIG_RESULT='failure', GH_FAIL='1')
                self.assertIn('### hfp.json\n\n' + ('_HIL report unavailable' if rc else '| b | ✅ |\n'), posted)

    def test_the_report_says_why_the_rig_took_no_firmware(self):
        why = 'its artifacts are 9 bytes, over the 8 limit'
        _, posted = self.comment(FORK='true', RIG_RESULT='skipped', REFUSED=why)
        self.assertIn(f'was refused: {why}._\n', posted)
        self.assertNotIn('no affected boards', posted)

    def test_the_rig_takes_a_forks_firmware_under_the_ceiling_alone(self):
        def sized(*sizes, name='binaries-gcc-{}', first=7000000001):
            return [{'id': i, 'name': name.format(i), 'size_in_bytes': s} for i, s in enumerate(sizes, first)]

        limit = 512 << 20
        unread = 'refused=the sizes of its artifacts could not be read\n'
        over = f'refused=its artifacts are {limit + 1} bytes, over the {limit} limit\n'
        cases = {'at the limit': ([sized(limit - 2, 1), sized(1, name='binaries-gcc-b', first=3)], {},
                                 'built=true\nartifacts=7000000001,7000000002,3\n'),
                 'over it on two pages': ([sized(limit), sized(1, name='binaries-gcc-b{}')], {}, over),
                 'a rerun\'s latest': ([sized(limit, 5, name='binaries-gcc-a')], {},
                                       'built=true\nartifacts=7000000002\n'),
                 'no firmware': ([sized(limit + 1, name='code-size-{}')], {}, ''),
                 'names and digests no build gives': (
                     [sized(1, name='binaries-arm-gcc--b x --cflag=-DA=1') +
                      sized(1, name='binaries-gcc-##[group]x', first=1) +
                      sized(1, name='binaries-gcc-x\n##[error]y', first=2) +
                      sized(1, name='binaries-gcc-x\n', first=3) + sized(1, name='binaries-gcc-::x', first=4) +
                      sized(1, name='::warning::y\nbinaries-gcc-z', first=8) +
                      sized(1, name='binaries-d9', first=9) +
                      [dict(a, digest=d) for a, d in zip(sized(1, 1, 1, name='binaries-gcc-d{}', first=5),
                                                         ('sha256:' + 'a' * 64, '##[group]x',
                                                          'sha256:' + 'a' * 64 + '\n'))]],
                     {}, 'built=true\nartifacts=7000000001,5\n'),
                 'a latest with a bad digest': (
                     [sized(1, name='binaries-gcc-a', first=1) +
                      [dict(sized(1, name='binaries-gcc-a', first=2)[0], digest='::x')]], {}, ''),
                 'no size': ([sized(None)], {}, None),
                 'no listing': ([sized(1)], {'GH_FAIL': '1'}, unread),
                 'no JSON': (None, {}, unread)}
        for case, (pages, env, want) in cases.items():
            with self.subTest(case):
                (self.d / 'out').write_text('')
                if pages is None:
                    (self.d / 'pages.json').write_text('<html>')
                else:
                    self.pages(*({'artifacts': page} for page in pages))
                self.run_step("Look for a fork's firmware", 'pr_number', **env)
                out = (self.d / 'out').read_text()
                if want is None:
                    self.assertRegex(out, r'^refused=')
                else:
                    self.assertEqual(out, want)

    def status_env(self, *runs):
        """The status steps' env in run 9, on a commit whose `hil-fork` status is of each of `runs`, on a page each."""
        other = {'context': 'ci/x', 'target_url': 'https://x/runs/99'}
        self.pages({'statuses': [other, {'context': 'ci/y', 'target_url': None}]},
                   *({'statuses': [other, {'context': 'hil-fork', 'target_url': f'https://x/runs/{r}'}]} for r in runs))
        return {'HEAD_SHA': 'abc', 'RIG_URL': 'https://x/runs/9', 'REFUSED': ''}

    STATUS_STEPS = (('Set the pending status', 'hil-fork-pending'), ('Set the final status', 'hil-fork-status'))

    def test_a_status_leaves_a_newer_runs_alone(self):
        # none: no run's status yet, or hil-fork-pending could not post
        for step, job in self.STATUS_STEPS:
            for runs, writes in (((), 1), ((8,), 1), ((9,), 1), ((10,), 0)):
                with self.subTest(job, runs=runs):
                    (self.d / 'gh.log').unlink(missing_ok=True)
                    self.run_step(step, job, **self.status_env(*runs), RIG_RESULT='success')
                    lookup, *posts = self.gh_calls()
                    self.assertIn('gh api --paginate repos/x/y/commits/abc/status?per_page=100 ', lookup)
                    self.assertEqual(len(posts), writes, posts)

    def test_an_unreadable_status_fails_the_step(self):
        env = {**self.status_env(), 'RIG_RESULT': 'success'}
        for step, job in self.STATUS_STEPS:
            with self.subTest(job):
                self.status_env()
                self.run_step(step, job, rc=1, **env, GH_FAIL='1')
                (self.d / 'pages.json').write_text('{}')
                self.run_step(step, job, rc=5, **env)   # jq's
        self.assertEqual([c for c in self.gh_calls() if '/statuses/' in c], [])

    def test_every_rig_result_ends_the_pending_status(self):
        env = self.status_env()
        call = 'gh api --silent repos/x/y/statuses/abc -f context=hil-fork -f state={} -f target_url=https://x/runs/9 '
        self.run_step('Set the pending status', 'hil-fork-pending', **env)
        for result in ('success', 'failure', 'cancelled', 'skipped'):
            self.run_step('Set the final status', 'hil-fork-status', **env, RIG_RESULT=result, TESTED='true')
        self.run_step('Set the final status', 'hil-fork-status', **{**env, 'REFUSED': 'too big'}, RIG_RESULT='skipped')
        calls = [c for c in self.gh_calls() if '/statuses/' in c]
        states = ('pending', 'success', 'failure', 'error', 'error', 'error')
        self.assertEqual([c.startswith(call.format(s)) for c, s in zip(calls, states, strict=True)], [True] * 6, calls)
        self.assertTrue(calls[-1].endswith('did not run: too big'), calls[-1])

    NOTHING_TESTED = 'Nothing was tested: no rig had a board to test, or every test was skipped (see the PR comment)'

    def test_legs_that_tested_nothing_are_no_pass(self):
        for result, state, text in (('success', 'error', self.NOTHING_TESTED),
                                    ('failure', 'failure', 'A rig job failed')):
            with self.subTest(result):
                self.run_step('Set the final status', 'hil-fork-status', **self.status_env(), RIG_RESULT=result,
                              TESTED='')
                self.assertIn(f' -f state={state} ', self.gh_calls()[-1])
                self.assertTrue(self.gh_calls()[-1].endswith(f'description={text}'), self.gh_calls()[-1])

    def test_a_pass_says_what_did_not_run(self):
        partly = 'The rig jobs passed; boards not run, firmware refused:{} (see the PR comment)'
        skipped = '; a rig ran none, superseded'
        stale = 'Not tested: a newer push or Build attempt superseded this one'
        for env, state, text in (
                ({'TINYUSB_REFUSED': '12'}, 'success', partly.format(' tinyusb 12')),
                ({'HFP_REFUSED': '1'}, 'success', partly.format(' hfp 1')),
                ({'TINYUSB_REFUSED': '12', 'HFP_REFUSED': '10', 'STALE': 'true'}, 'success',
                 partly.format(' tinyusb 12 hfp 10') + skipped),
                ({'STALE': 'true'}, 'success', 'The rig jobs passed' + skipped),
                ({'STALE': 'true', 'TESTED': ''}, 'error', stale),
                ({'TINYUSB_REFUSED': '3', 'RIG_RESULT': 'failure'}, 'failure', 'A rig job failed')):
            with self.subTest(env):
                self.run_step('Set the final status', 'hil-fork-status',
                              **{**self.status_env(), 'RIG_RESULT': 'success', 'TESTED': 'true', **env})
                self.assertIn(f' -f state={state} ', self.gh_calls()[-1])
                self.assertEqual(self.gh_calls()[-1].partition('description=')[2], text)
                self.assertLessEqual(len(text), 140, "GitHub's limit")

    def test_a_superseded_run_leaves_the_rig_with_a_report(self):
        (self.d / 'bin' / 'python3').write_text('#!/bin/bash\necho "$*" >> "$GH_LOG"\n'
                                                '[ "$2" != fresh ] || exit "$FRESH_RC"\n')
        (self.d / 'bin' / 'python3').chmod(0o755)
        env = {'PR': '7', 'ATTEMPT': '1', 'HEAD_SHA': 'abc', 'HIL_JSON': 'rig.json', 'HIL_REPORT_DIR': 'report'}
        for rc, stale, warns in ((0, False, False), (4, True, True), (2, False, True), (1, False, True)):
            with self.subTest(rc=rc):
                (self.d / 'out').write_text('')
                (self.d / 'gh.log').unlink(missing_ok=True)
                r = self.run_step("Check the firmware is still the PR's latest", 'hil-fork', **env, FRESH_RC=str(rc))
                self.assertEqual((self.d / 'out').read_text(), 'stale=true\n' if stale else '')
                self.assertEqual('::warning::' in r.stdout, warns, r.stdout)
                check, *reports = self.gh_calls()
                self.assertTrue(check.endswith('hil_fork.py fresh --repo x/y --pr 7 --run-id 42 --attempt 1 '
                                               '--head-sha abc --workflow build.yml'), check)
                self.assertEqual([' no-selection rig.json _Not tested: ' in c for c in reports], [True] * stale)

    def test_a_download_short_of_the_sized_artifacts_fails_the_rig_job(self):
        step = 'Check every sized artifact downloaded'
        self.assertIn('\n          ARTIFACTS: ${{ needs.pr_number.outputs.fork_artifacts }}\n', job_step(step, 'hil-fork'))
        got = self.d / 'runner' / 'fork-firmware'
        # one archive lands in the path itself, several each in its own directory; a name is the fork's
        for ids, files, rc in (('7', ['a.zip'], 0), ('7,8', ['a/a.zip', 'b/b.zip'], 0), ('7,8', ['a\nb.zip'], 1),
                               ('7,8,9', ['a/a.zip', 'b/b.zip'], 1), ('7', [], 1)):
            with self.subTest(ids=ids, files=files):
                shutil.rmtree(got, ignore_errors=True)
                for f in files:
                    (got / f).parent.mkdir(parents=True, exist_ok=True)
                    (got / f).write_text('zip')
                r = self.run_step(step, 'hil-fork', rc=rc, ARTIFACTS=ids)
                self.assertEqual('::error::' in r.stdout, rc == 1, r.stdout)

    def test_the_rig_step_fails_on_refused_firmware_with_a_report(self):
        (self.d / 'bin' / 'python3').write_text('#!/bin/bash\necho "$*" >> "$GH_LOG"\n'
                                                '[ "$2" != admit ] || { echo "$BOARDS_OUT"; exit "$ADMIT_RC"; }\n')
        (self.d / 'bin' / 'python3').chmod(0o755)
        env = {'HIL_JSON': 'rig.json', 'HIL_REPORT_DIR': 'report', 'BOARDS_OUT': ''}
        for admit_rc, boards, last in ((0, '-b a', 'test/hil/hil_test.py --retry 1 -b a rig.json'),
                                       (0, '', 'no-selection rig.json _No firmware of'),
                                       (3, '', 'no-selection rig.json _The firmware of this pull request was'),
                                       (1, '', 'hil_fork.py admit')):
            with self.subTest(rc=admit_rc, boards=boards):
                (self.d / 'out').write_text('')
                self.run_step('Test on actual hardware', 'hil-fork', rc=admit_rc,
                              **{**env, 'ADMIT_RC': str(admit_rc), 'BOARDS_OUT': boards})
                self.assertIn(last, self.gh_calls()[-1])
                self.assertEqual((self.d / 'out').read_text(), '', 'no result yet')

    def test_a_run_that_skipped_every_test_is_no_pass(self):
        """hil_test.py exits 0 on it: from its report to the status."""
        for d in ('test', 'tools'):
            (self.d / d).symlink_to(REPO / d)
        (self.d / 'bin' / 'python3').write_text(f'''#!/bin/bash
case "$1 $2" in
  */hil_fork.py\\ admit) echo '-b a' ;;
  */hil_test.py*) mkdir -p report; echo "$REPORT" > report/hil_report.json ;;
  *) exec {shlex.quote(sys.executable)} "$@" ;;
esac
''')
        (self.d / 'bin' / 'python3').chmod(0o755)
        for other, state, text in (('skip', 'error', self.NOTHING_TESTED), ('pass', 'success', 'The rig jobs passed')):
            with self.subTest(other):
                (self.d / 'out').write_text('')
                cells = {'device/hid_composite_freertos': 'skip', 'device/cdc_msc': other}
                rig = {'HIL_JSON': 'rig.json', 'HIL_REPORT_DIR': 'report',
                       'REPORT': json.dumps({'rows': [{'board': 'a', 'cells': cells}]})}
                self.run_step('Test on actual hardware', 'hil-fork', **rig)
                self.assertEqual((self.d / 'out').read_text(), '', 'the harness has run, not passed a test')
                self.run_step('Check a test passed', 'hil-fork', **rig)
                self.run_step('Set the final status', 'hil-fork-status', **self.status_env(), RIG_RESULT='success',
                              TESTED=(self.d / 'out').read_text().strip().removeprefix('rig='))
                self.assertTrue(self.gh_calls()[-1].endswith(f'description={text}'), self.gh_calls()[-1])
                self.assertIn(f' -f state={state} ', self.gh_calls()[-1])

    def test_files_it_cannot_name_are_left_with_a_warning(self):
        cases = {'none listed': ([['sysview-x']], {}),
                 'two listed': ([['hil-report-a'], ['hil-report-b']], {}),
                 'unsafe name': ([['hil-report-a b']], {}),
                 'listing failed': ([['hil-report-a']], {'GH_FAIL': '1'})}
        for case, (pages, env) in cases.items():
            with self.subTest(case):
                shutil.rmtree(self.reports, ignore_errors=True)
                self.report(self.reports, '| board | ✅ |\n')
                self.artifacts(*pages)
                normalized, posted = self.comment(**env)
                self.assertIn('::warning::cannot name the HIL report files', normalized.stdout)
                self.assertEqual(sorted(p.name for p in self.reports.iterdir()),
                                 ['audio', 'hil_report.json', 'hil_report.md'])
                self.assertIn('No HIL run for this push', posted)

    def test_a_listed_duplicate_name_is_one_artifact(self):
        # download-artifact lists with latest: true, keeping one artifact per name
        self.report(self.reports, '| board | ✅ |\n')
        self.artifacts(['hil-report-tinyusb.json'], ['hil-report-tinyusb.json'])
        _, posted = self.comment()
        self.assertTrue((self.reports / 'hil-report-tinyusb.json' / 'hil_report.md').exists())
        self.assertIn('### tinyusb.json\n', posted)


class TestHilReportSteps(unittest.TestCase):
    def test_the_report_download_is_bounded_and_best_effort(self):
        # a download stalled before response headers never ends on its own; the comment must still post
        block = job_step('Download HIL reports')
        self.assertRegex(block, r'\n        timeout-minutes: \d+\n')
        self.assertIn('\n        continue-on-error: true\n', block)

    def test_normalize_runs_between_the_download_and_its_readers(self):
        names = step_names()
        i = names.index('Normalize HIL report layout')
        self.assertEqual(names[i - 1], 'Download HIL reports')
        self.assertLess(i, names.index('Check the run is still the PR\'s latest'), 'sysview_ci.py unrecorded')
        self.assertLess(i, names.index('Combine rig reports (one table per rig)'))
        # a failed or cut step must not skip the combine and the post after it
        block = job_step('Normalize HIL report layout')
        self.assertRegex(block, r'\n        timeout-minutes: \d+\n')
        self.assertIn('\n        continue-on-error: true\n', block)
        self.assertNotIn('\n        if:', block)


@unittest.skipUnless(sys.platform.startswith('linux'), 'reads /proc')
class TestForkRunCancel(unittest.TestCase):
    def test_a_cancel_reaches_the_harness_and_its_boards_are_waited_for(self):
        d = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, d)
        python = shlex.quote(sys.executable)
        (d / 'harness.py').write_text(HARNESS_STUB)
        (d / 'board.py').write_text(BOARD_STUB)
        (d / 'python3').write_text(f'''#!/bin/bash
case "$1" in
  */hil_fork.py) echo "-b a" ;;
  */hil_test.py) exec {python} harness.py ;;
  *) script=$1; shift; exec {python} {shlex.quote(str(REPO))}/"$script" "$@" ;;
esac
''')
        (d / 'python3').chmod(0o755)
        env = {**os.environ, 'PATH': f'{d}{os.pathsep}{os.environ["PATH"]}', 'RUNNER_TEMP': str(d),
               'GITHUB_OUTPUT': str(d / 'out'), 'HIL_JSON': 'rig.json', 'HIL_REPORT_DIR': str(d),
               'RUNNER_TRACKING_ID': f'test-{uuid.uuid4()}'}

        def start(step):
            # from a file, as the runner does: `bash -c` execs its last command by itself
            (d / 'step.sh').write_text(step_script(step, 'hil-fork'))
            return subprocess.Popen(['bash', '-e', 'step.sh'], cwd=d, env=env, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, start_new_session=True)

        run = start('Test on actual hardware')
        self.addCleanup(run.stdout.close)
        deadline = time.monotonic() + 10
        while not (d / 'running').exists() and time.monotonic() < deadline:
            time.sleep(0.02)
        self.assertTrue((d / 'running').exists(), 'the harness did not start')
        run.send_signal(signal.SIGINT)   # to the step's own process alone, as the runner
        try:
            rc = run.wait(5)
        except subprocess.TimeoutExpired:
            os.killpg(run.pid, signal.SIGKILL)
            run.wait()
            self.fail('the cancel did not reach the harness')
        self.assertEqual((rc, (d / 'report').read_text()), (130, 'interrupted'))
        wait = start('Wait for stopped HIL boards')
        seen = wait.stdout.readline()   # its first line names what it waits for, or none came: it has ended
        (d / 'waited-for').touch()
        out, _ = wait.communicate(timeout=20)
        self.assertRegex(seen, r'^waiting up to 120s for: \d+ .*board\.py')
        self.assertEqual((wait.returncode, out), (0, 'all ended\n'))
        self.assertTrue((d / 'parked').exists())


if __name__ == '__main__':
    unittest.main()
