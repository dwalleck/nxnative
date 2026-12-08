"""Movement evidence from accepted PPMs and genuine guest HID log format."""

import json
from pathlib import Path
import sys
import tempfile
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'windows/tools'))
from movement_evidence import MovementEvidence  # noqa: E402


class WindowsMovementEvidence(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / 'incoming.ppm'
        (self.root / 'input.txt').touch()
        self.evidence = MovementEvidence(self.root)

    def capture(self, frame, stamp, *, black=False):
        rgb = b'\0' * 12 if black else b'\x10\x80\x30' * 4
        self.source.write_bytes(f'P6\n# Vulkan present {frame}, source RGBA8\n2 2\n255\n'.encode() + rgb)
        return self.evidence.capture(self.source, frame, stamp, black)

    def ack(self, edge, host_ms, sample, stamp, *, player=0, buttons='0', sticks='0,0,0,0'):
        self.evidence.log_line(
            f'[hid] DM_CTL {edge} returned at {host_ms} ms: id={player} sample={sample} '
            f'buttons={buttons} sticks=({sticks})\n', stamp)

    def queue(self):
        self.evidence = MovementEvidence(self.root, requested=True)
        self.evidence.start(10)
        self.capture(100, 11)
        self.assertTrue(self.evidence.arm(100))
        self.capture(101, 12)
        self.capture(102, 13)
        self.assertTrue(self.evidence.drive(14))

    def up_ack(self, host_ms, sample, stamp):
        self.ack('press', host_ms, sample, stamp, buttons='0x20000', sticks='0,32767,0,0')

    def frames(self, key):
        return [item['frame'] for item in self.evidence.state[key]]

    def request_arm(self, raw):
        path = self.root / 'movement.arm'
        path.write_bytes(raw)
        armed = self.evidence.consume_arm_request()
        self.assertFalse(path.exists())
        return armed

    def test_post_load_archive_is_numbered_independent_and_bounded(self):
        self.assertFalse(self.capture(10, 10))
        self.evidence.start(20)
        self.evidence.start(90)  # Verification is latched; repeated observations do not move it.
        self.assertFalse(self.capture(11, 19))
        self.assertFalse(self.capture(12, 20))
        for present in range(13, 33):
            self.assertTrue(self.capture(present, present + 10, black=present == 32))
        self.assertFalse(self.capture(32, 43))
        self.assertFalse(self.capture(33, 41))
        self.source.unlink()
        self.evidence.finish()

        state = self.evidence.state
        self.assertEqual(state['status'], 'not_requested')
        frames = state['post_load_frames']
        self.assertEqual([item['frame'] for item in frames], list(range(25, 33)))
        self.assertEqual(frames[-1]['unix_time'], 42)
        self.assertTrue(frames[-1]['black'])
        self.assertEqual(len(list((self.root / 'post-load-frames').iterdir())), 8)
        self.assertIn(b'# Vulkan present 25,', (self.root / frames[0]['image']).read_bytes())
        self.assertTrue(frames[0]['image'].endswith('present-00000025.ppm'))
        self.assertEqual((self.root / 'input.txt').read_bytes(), b'')
        json.dumps(state, allow_nan=False)

    def test_nonblack_is_not_gameplay_and_arm_names_a_retained_present(self):
        self.evidence = MovementEvidence(self.root, requested=True)
        self.assertFalse(self.request_arm(b'1\n'))
        self.assertEqual(self.evidence.state['arm_request']['reason'], 'checkpoint_not_confirmed')
        self.evidence.start(1)
        for present in range(1, 11):
            self.capture(present, present + 1, black=present == 10)
        self.assertFalse(self.evidence.drive(12))
        self.assertEqual(self.evidence.state['status'], 'awaiting_arm')

        for raw, reason in [(b'latest\n', 'invalid_present_number'), (b'1\n', 'present_not_retained'),
                            (b'10\n', 'black_present')]:
            self.assertFalse(self.request_arm(raw))
            self.assertEqual(self.evidence.state['arm_request']['reason'], reason)
        self.assertTrue(self.request_arm(b'9\r\n'))
        self.assertEqual(self.evidence.state['armed_frame']['frame'], 9)
        self.assertEqual(self.evidence.state['arm_request'], {'status': 'accepted', 'frame': 9})
        self.capture(11, 12, black=True)
        self.capture(12, 13)
        self.assertFalse(self.evidence.drive(14))
        self.evidence.finish()
        self.assertEqual(self.frames('neutral'), [12])
        self.assertEqual(self.evidence.state['reason'], 'too_few_neutral_presents')
        self.assertEqual((self.root / 'input.txt').read_bytes(), b'')

    def test_review_sequence_excludes_stale_and_black_frames_and_keeps_proof(self):
        self.evidence = MovementEvidence(self.root, requested=True, hold_seconds=12)
        self.ack('press', 500, 20, 5, buttons='0x1')  # A is still held when the slot and mesh arrive.
        self.evidence.start(10)
        self.capture(100, 11)
        self.assertTrue(self.evidence.arm(100))
        self.capture(101, 12)
        self.ack('release', 900, 21, 13)
        self.capture(102, 13)  # Tied with the release observation, not known to follow it.
        self.capture(105, 14)
        self.assertFalse(self.evidence.drive(14.5))
        self.capture(106, 15)
        self.assertTrue(self.evidence.drive(16))
        self.assertFalse(self.evidence.drive(16.1))
        self.ack('release', 900, 21, 16.2)  # Replayed menu log is not an acknowledgment.
        self.assertEqual(self.evidence.state['status'], 'awaiting_press')
        self.up_ack(1000, 22, 18)
        self.capture(107, 17)  # Delivered after the press, but published before it was observed.
        self.capture(108, 18)
        self.capture(109, 19, black=True)
        for present, stamp in [(110, 20), (120, 23), (124, 27), (125, 28)]:
            self.capture(present, stamp)
        self.assertEqual(self.frames('held'), [])
        self.assertEqual(self.frames('hold_candidates'), [110, 120, 124])
        self.ack('release', 13500, 25, 31)
        self.capture(126, 30)  # A buffered held/released frame is not an after-release capture.
        self.capture(127, 31)
        self.capture(128, 33, black=True)
        self.capture(129, 34)
        self.assertEqual(self.evidence.state['status'], 'awaiting_after_release')
        self.capture(130, 36)
        for present in range(131, 143):
            self.capture(present, present)
        self.evidence.finish()

        state = self.evidence.state
        self.assertEqual(state['status'], 'ready_for_review')  # The RGB pixels are identical; review is required.
        self.assertEqual(self.frames('neutral'), [105, 106])
        self.assertEqual(self.frames('held'), [110, 120, 124])
        self.assertEqual(self.frames('after_release'), [129, 130])
        self.assertEqual(state['press']['sample'], 22)
        self.assertEqual(state['release']['sample'], 25)
        self.assertEqual((self.root / 'input.txt').read_bytes(), b'LUp~12\n')
        images = [state['armed_frame'], *state['neutral'], *state['held'], *state['after_release'],
                  *state['post_load_frames']]
        self.assertEqual(len(list((self.root / 'post-load-frames').iterdir())), 16)
        for item in images:
            self.assertIn(f'# Vulkan present {item["frame"]},'.encode(), (self.root / item['image']).read_bytes())
        json.dumps(state, allow_nan=False)

    def test_menu_input_cannot_supply_analog_press_or_its_release(self):
        self.queue()
        self.ack('press', 1200, 20, 15, buttons='0x1')
        self.capture(103, 16)
        self.ack('release', 1600, 21, 17)
        self.evidence.finish()
        state = self.evidence.state
        self.assertEqual(state['status'], 'insufficient_evidence')
        self.assertEqual(state['reason'], 'unexpected_input_before_analog_press')
        self.assertIsNone(state['press'])
        self.assertIsNone(state['release'])
        self.assertEqual(state['held'], [])

    def test_release_must_be_neutral_and_from_the_same_player(self):
        self.queue()
        self.up_ack(1000, 10, 15)
        self.capture(103, 16)
        self.ack('release', 31000, 11, 47, player=1)
        self.ack('release', 32000, 12, 48)  # Cannot pair an unrelated later release either.
        self.evidence.finish()
        state = self.evidence.state
        self.assertEqual(state['status'], 'insufficient_evidence')
        self.assertEqual(state['reason'], 'unexpected_input_during_hold')
        self.assertIsNone(state['release'])

    def test_slow_presents_and_a_late_release_log_do_not_extend_the_hold(self):
        self.queue()
        self.up_ack(1000, 10, 15)
        self.capture(103, 20)
        self.capture(104, 50)  # Published after earliest release, before the monitor saw its log.
        self.assertEqual(self.frames('hold_candidates'), [103, 104])
        self.ack('release', 31000, 11, 60)
        self.capture(105, 90)
        self.capture(106, 140)
        self.assertEqual(self.evidence.state['status'], 'insufficient_evidence')
        self.evidence.finish()
        state = self.evidence.state
        self.assertEqual(state['status'], 'insufficient_evidence')
        self.assertEqual(state['reason'], 'too_few_held_presents')
        self.assertEqual(self.frames('held'), [103])
        self.assertEqual(self.frames('after_release'), [105, 106])
        self.assertEqual((self.root / 'input.txt').read_bytes(), b'LUp~30\n')


if __name__ == '__main__':
    unittest.main()
