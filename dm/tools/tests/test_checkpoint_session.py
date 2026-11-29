"""Sample player session evidence without locking the test machine."""

import ctypes as ct
import json
from pathlib import Path
import struct
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch


WINDOWS_TOOLS = Path(__file__).resolve().parents[3] / 'dm/windows/tools'
sys.path.insert(0, str(WINDOWS_TOOLS))
from checkpoint_session import SessionEvidence  # noqa: E402


class WindowsSessions:
    def __init__(self):
        self.buffer = None
        self.flag = 1
        self.level = 1
        self.reported_session = 7
        self.size = 20
        self.lookup = Mock(side_effect=self.session_id)
        self.query = Mock(side_effect=self.session_info)
        self.free = Mock()

    def dll(self, name):
        if name == 'kernel32':
            return SimpleNamespace(ProcessIdToSessionId=self.lookup)
        if name == 'wtsapi32':
            return SimpleNamespace(WTSQuerySessionInformationW=self.query, WTSFreeMemory=self.free)
        raise AssertionError(name)

    def session_id(self, pid, output):
        ct.cast(output, ct.POINTER(ct.c_uint32))[0] = 7
        return 1

    def session_info(self, server, session, info_class, output, size):
        # WTSINFOEXW on Windows ARM64: its Data union starts at byte 8 and SessionFlags at byte 16.
        self.buffer = ct.create_string_buffer(struct.pack('<I4xIii', self.level, self.reported_session, 0,
                                                         self.flag))
        ct.cast(output, ct.POINTER(ct.c_void_p))[0] = ct.addressof(self.buffer)
        ct.cast(size, ct.POINTER(ct.c_uint32))[0] = self.size
        return 1


class CheckpointSession(unittest.TestCase):
    def setUp(self):
        self.windows = WindowsSessions()
        with patch.object(ct, 'WinDLL', self.windows.dll, create=True):
            self.evidence = SessionEvidence()

    def test_samples_once_per_second_and_records_only_transitions(self):
        initial = self.evidence.update(123, False, 10.0)
        self.assertEqual(initial['lock_state'], 'unlocked')  # Background is not locked.
        self.assertIsInstance(initial['observed_unix_time'], float)
        self.assertEqual(self.evidence.update(123, True, 10.5), initial)
        self.assertEqual(self.windows.query.call_count, 1)
        self.assertEqual(self.windows.lookup.call_args.args[0], 123)
        self.assertEqual(self.windows.query.call_args.args[:3], (None, 7, 25))
        self.assertEqual(self.evidence.update(123, False, 11.0), initial)
        foreground = self.evidence.update(123, True, 12.0)
        self.assertTrue(foreground['foreground'])
        self.assertEqual(foreground['lock_state'], 'unlocked')
        self.windows.flag = 0
        locked = self.evidence.update(123, True, 13.0)
        self.assertEqual(locked['lock_state'], 'locked')
        self.assertEqual(self.evidence.snapshot()['timeline'], [initial, foreground, locked])
        self.assertEqual(self.windows.free.call_count, 4)

    def test_failed_or_unrecognized_lock_queries_are_unknown(self):
        self.assertEqual(self.evidence.update(123, False, 0.0)['lock_state'], 'unlocked')
        self.windows.flag = -1
        unknown = self.evidence.update(123, False, 1.0)
        self.assertEqual(unknown['lock_state'], 'unknown')
        self.windows.flag = 0
        for now, field, value in ((2.0, 'level', 2), (3.0, 'size', 19), (4.0, 'reported_session', 8)):
            with self.subTest(field=field):
                with patch.object(self.windows, field, value):
                    self.assertEqual(self.evidence.update(123, False, now), unknown)
        self.assertEqual(self.windows.free.call_count, 5)
        with patch.object(self.windows.query, 'side_effect', lambda *_: 0):
            self.assertEqual(self.evidence.update(123, False, 5.0), unknown)
        with patch.object(self.windows.lookup, 'side_effect', lambda *_: 0):
            self.assertEqual(self.evidence.update(123, False, 6.0), unknown)
        self.assertEqual(self.windows.query.call_count, 6)
        self.assertEqual(self.windows.free.call_count, 5)
        self.assertEqual(len(self.evidence.snapshot()['timeline']), 2)

    def test_unavailable_windows_api_does_not_hide_observed_foreground(self):
        with patch.object(ct, 'WinDLL', Mock(side_effect=OSError), create=True):
            evidence = SessionEvidence()
        self.assertEqual(evidence.snapshot(), {'last': None, 'timeline': [], 'dropped_transitions': 0})
        last = evidence.update(123, True, 0.0)
        self.assertTrue(last['foreground'])
        self.assertEqual(last['lock_state'], 'unknown')

    def test_bounded_snapshot_preserves_latest_state(self):
        for second in range(100):
            last = self.evidence.update(123, bool(second % 2), float(second))
        snapshot = self.evidence.snapshot()
        self.assertEqual(snapshot['last'], last)
        self.assertEqual(snapshot['timeline'][-1], last)
        self.assertEqual(len(snapshot['timeline']), 64)
        self.assertEqual(snapshot['dropped_transitions'], 36)
        self.assertEqual(json.loads(json.dumps(snapshot, allow_nan=False)), snapshot)


if __name__ == '__main__':
    unittest.main()
