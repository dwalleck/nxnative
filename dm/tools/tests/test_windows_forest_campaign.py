"""The scheduler must not spend a foreground leg on the wrong build, session or order."""
from contextlib import nullcontext, redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[3] / 'scripts/windows_forest_campaign.py'
spec = importlib.util.spec_from_file_location('forest_campaign', SCRIPT)
campaign = importlib.util.module_from_spec(spec)
spec.loader.exec_module(campaign)


class CampaignRecovery(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.d = Path(tmp.name).resolve()
        self.root = self.d / 'data'
        self.exe = self.d / 'build.exe'
        self.exe.write_bytes(b'pinned')
        self.accepted = []
        for label in ('control', 'candidate'):
            p = campaign.result(self.root, label)
            p.parent.mkdir(parents=True)
            p.write_text('{}')
            self.accepted.append({'id': label, 'result_sha256': campaign.digest(p), 'end': 10})
        manifest = {'root': str(self.root), 'prefix': 'Screen', 'files': {str(self.exe): campaign.digest(self.exe)}}
        campaign.save(self.d / 'manifest.json', manifest)
        campaign.save(self.d / 'state.json', {'accepted': self.accepted, 'attempts': [], 'active': None,
                      'blocked': None, 'cutoff': None, 'compared': False,
                      'manifest_sha256': campaign.digest(self.d / 'manifest.json')})
        path = list(sys.path)
        self.addCleanup(lambda: sys.path.__setitem__(slice(None), path))

    def cmd(self, *args):
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            return campaign.main([str(self.d), *args])

    def test_resume_launches_only_missing_leg_then_stops_on_failure(self):
        self.cmd('pause')
        seen = []

        def stopped(cmd, **_):
            label = cmd[-1]
            seen.append(label)
            p = campaign.result(self.root, label)
            p.parent.mkdir(parents=True)
            p.write_text(json.dumps({'stop_reason': 'route_deadline', 'last_milestone': {'frame': 1890},
                                     'stall_trace': {'status': 'complete'}}))
            return SimpleNamespace(returncode=1)

        with patch.object(campaign, 'preflight'), patch.object(campaign.subprocess, 'run', side_effect=stopped):
            self.assertEqual(self.cmd('resume', '--minutes', '60'), 1)
            with self.assertRaises(SystemExit):
                self.cmd('resume', '--minutes', '60')
        state = campaign.read(self.d / 'state.json')
        self.assertEqual(seen, ['Screen-3N-1'])
        self.assertEqual(state['accepted'], self.accepted)
        self.assertEqual(state['blocked']['milestone'], {'frame': 1890})
        self.assertEqual(state['blocked']['trace']['status'], 'complete')

    def test_changed_binary_or_locked_desktop_never_launches(self):
        with patch.object(campaign.subprocess, 'run', side_effect=AssertionError('unexpected launch')):
            with patch.dict(sys.modules, {'session_gate': SimpleNamespace(ready=lambda: 'locked:default')}):
                with self.assertRaises(SystemExit):
                    self.cmd('resume', '--minutes', '60')
            self.exe.write_bytes(b'replacement')
            with patch.object(campaign, 'preflight', side_effect=AssertionError('pins not checked first')):
                with self.assertRaises(SystemExit):
                    self.cmd('resume', '--minutes', '60')
        self.assertEqual(campaign.read(self.d / 'state.json')['accepted'], self.accepted)

    def test_pause_during_pin_checks_wins_over_resume(self):
        def pause(_):
            self.cmd('pause')
        with patch.object(campaign, 'check_files', side_effect=pause), patch.object(campaign, 'preflight', side_effect=AssertionError('unexpected launch')):
            self.assertEqual(self.cmd('resume', '--minutes', '60'), 0)
        state = campaign.read(self.d / 'state.json')
        self.assertTrue(campaign.paused(self.d, state))
        self.assertEqual(state['accepted'], self.accepted)


    def test_pause_reaches_running_supervisor_cleanup(self):
        # Exercise the actual cross-thread pause delivery without starting the game.
        harness = self.root / 'harness'
        harness.mkdir(parents=True)
        entered = self.d / 'entered'
        stopped = self.d / 'stopped'
        (harness / 'launch.py').write_text(
            'from pathlib import Path\nimport time\n'
            f'Path({str(entered)!r}).touch()\n'
            'try:\n    for _ in range(100): time.sleep(.05)\n'
            f'except KeyboardInterrupt:\n    Path({str(stopped)!r}).touch()\n')
        m = campaign.read(self.d / 'manifest.json')
        m['hosts'] = {'N': str(self.exe)}
        campaign.save(self.d / 'manifest.json', m)
        s = campaign.read(self.d / 'state.json')
        s.update(manifest_sha256=campaign.digest(self.d / 'manifest.json'),
                 active={'id': 'Screen-3N-1', 'side': 'N', 'deadline': time.time() + 1800})
        campaign.save(self.d / 'state.json', s)

        def request_pause():
            end = time.monotonic() + 4
            while not entered.exists() and time.monotonic() < end:
                time.sleep(.01)
            self.cmd('pause')

        thread = threading.Thread(target=request_pause)
        with (patch.object(campaign, 'preflight'),
              patch.dict(sys.modules, {'route_lease': SimpleNamespace(exclusive=lambda _: nullcontext())}),
              patch.object(sys, 'argv', [str(SCRIPT)])):
            thread.start()
            self.cmd('_leg', 'Screen-3N-1')
            thread.join(5)
        self.assertTrue(stopped.exists(), 'supervisor did not receive a scoped interruption')


if __name__ == '__main__':
    unittest.main()
