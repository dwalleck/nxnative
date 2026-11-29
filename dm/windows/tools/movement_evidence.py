"""Bounded accepted-present and guest input evidence for the Windows forest route."""

from __future__ import annotations

from collections import deque
from dataclasses import asdict, dataclass
import math
from pathlib import Path
import re
import shutil


ROLLING_PRESENTS = 8
NEUTRAL_PRESENTS = 2
HELD_PRESENTS = 3
AFTER_RELEASE_PRESENTS = 2
# The Windows host parses LUp as analog +Y and synthesizes the stick-up bit.
MOVEMENT_STICKS = (0, 32767, 0, 0)
MOVEMENT_BUTTONS = 1 << 17  # Npad StickLUp, as returned with positive left Y.
NEUTRAL_STICKS = (0, 0, 0, 0)
ACK = re.compile(r'\[hid\] DM_CTL (press|release) returned at (\d+) ms: id=(\d+) sample=(\d+) '
                 r'buttons=(0x[0-9a-f]+|0) sticks=\((-?\d+),(-?\d+),(-?\d+),(-?\d+)\)')
ARM_REQUEST = re.compile(rb'([1-9][0-9]{0,19})(?:\r?\n)?')


@dataclass(frozen=True)
class _Frame:
    frame: int
    unix_time: float
    black: bool
    image: str


@dataclass(frozen=True)
class _Ack:
    edge: str
    host_ms: int
    player: int
    sample: int
    buttons: int
    sticks: tuple[int, int, int, int]
    observed_unix_time: float
    line: str


class MovementEvidence:
    """One collector per new run directory; call serially from the monitor.

    * Call start(time.time()) when both the exact save open and mesh are observed.
    * Call capture(path, present, ppm_mtime, black) for each accepted PPM. The
      path is borrowed only for this call and must contain a complete, immutable
      PPM. The present number and Unix mtime come from that same file. Eight
      numbered PPMs roll over; the arm and at most seven proof PPMs are pinned.
    * Forward each complete DM_CTL edge log in host order, even before start,
      with its observation time from time.time(). Use the capture file's mtime,
      not the time the monitor found or copied it, to place captured presents.
    * Arm only after independently seeing playable forest gameplay in a retained
      present. arm(present) or consume_arm_request() does not classify images.
      For file requests, publish an ASCII present number atomically as
      movement.arm, with no concurrent replacement of an outstanding request.
    * Call drive(time.time()) between captures while the player can still read
      input.txt. The runner owns that append-only file; nobody should write other
      commands after the save confirmation. The collector queues one LUp hold.
    * After the final log drain and capture, call finish(); state is a fresh
      JSON-safe snapshot, with image paths relative to the run directory.
      ready_for_review attests to the capture sequence, not player movement.
    """

    def __init__(self, root: Path, *, requested: bool = False, hold_seconds: float = 30):
        if not math.isfinite(hold_seconds) or not 1 <= hold_seconds <= 120:
            raise ValueError('movement hold must be between 1 and 120 seconds')
        self._root = root
        self._requested = requested
        duration = str(hold_seconds).removesuffix('.0')
        self._hold_seconds = float(duration)
        self._command = f'LUp~{duration}'
        self._start = None
        self._files: dict[int, _Frame] = {}
        self._rolling: deque[_Frame] = deque(maxlen=ROLLING_PRESENTS)
        self._armed = None
        self._arm_floor = 0
        self._arm_request = None
        self._neutral: deque[_Frame] = deque(maxlen=NEUTRAL_PRESENTS)
        self._held: list[_Frame] = []
        self._after_release: list[_Frame] = []
        self._queued_at = None
        self._last_ack = None
        self._press = None
        self._release = None
        self._held_until = None
        self._interference = None
        self._hold_interrupted = False
        self._finished = False

    def start(self, unix_time: float) -> None:
        if self._start is None and not self._finished:
            if not math.isfinite(unix_time):
                raise ValueError('checkpoint observation time must be finite')
            self._start = unix_time

    def capture(self, path: Path, frame: int, unix_time: float, black: bool) -> bool:
        """Return whether this PPM was admitted to the post-load archive."""
        if frame <= 0 or not math.isfinite(unix_time):
            raise ValueError('capture requires a positive present number and finite timestamp')
        if self._finished or self._start is None or unix_time <= self._start:
            return False
        if self._rolling:
            latest = self._rolling[-1]
            if frame <= latest.frame or unix_time < latest.unix_time:
                return False

        image = f'post-load-frames/present-{frame:08d}.ppm'
        target = self._root / image
        if not self._files:
            target.parent.mkdir()
        staged = target.with_suffix('.tmp')
        try:
            shutil.copyfile(path, staged)
            staged.replace(target)
        finally:
            staged.unlink(missing_ok=True)
        saved = _Frame(frame, unix_time, black, image)
        self._files[frame] = saved
        self._rolling.append(saved)
        if self._armed is not None and not black and frame > self._arm_floor:
            self._record_proof(saved)
        self._prune()
        return True

    def _record_proof(self, saved: _Frame) -> None:
        stamp = saved.unix_time
        if self._queued_at is None:
            if (stamp > self._armed.unix_time and
                    (self._last_ack is None or
                     (self._last_ack.edge == 'release' and stamp > self._last_ack.observed_unix_time))):
                self._neutral.append(saved)
        elif self._press is not None and not self._hold_interrupted:
            if (len(self._held) < HELD_PRESENTS and stamp > self._press.observed_unix_time and
                    (self._held_until is None or stamp < self._held_until)):
                self._held.append(saved)
            elif (len(self._after_release) < AFTER_RELEASE_PRESENTS and self._release is not None and
                  stamp > self._release.observed_unix_time):
                self._after_release.append(saved)

    def _prune(self) -> None:
        keep = {item.frame for items in (self._rolling, self._neutral, self._held, self._after_release)
                for item in items}
        if self._armed is not None:
            keep.add(self._armed.frame)
        for frame in self._files.keys() - keep:
            (self._root / self._files[frame].image).unlink()
            del self._files[frame]

    def _arm_rejection(self, frame: int) -> str | None:
        if not self._requested:
            return 'not_requested'
        if self._finished:
            return 'collection_finished'
        if self._start is None:
            return 'checkpoint_not_confirmed'
        if self._armed is not None:
            return 'already_armed'
        if frame not in self._files:
            return 'present_not_retained'
        if self._files[frame].black:
            return 'black_present'
        return None

    def arm(self, frame: int) -> bool:
        """Pin the operator-confirmed frame and wait for newer neutral presents."""
        if self._arm_rejection(frame) is not None:
            return False
        self._armed = self._files[frame]
        self._arm_floor = self._rolling[-1].frame
        return True

    def consume_arm_request(self) -> bool:
        """Consume a movement.arm request; invalid or stale requests never arm."""
        if not self._requested or self._finished:
            return False
        request = self._root / 'movement.arm'
        try:
            with request.open('rb') as file:
                raw = file.read(64)
        except FileNotFoundError:
            return False
        except OSError as error:
            self._arm_request = {'status': 'rejected', 'reason': 'request_unreadable', 'detail': str(error)}
            return False
        try:
            request.unlink(missing_ok=True)
        except OSError as error:
            self._arm_request = {'status': 'rejected', 'reason': 'request_not_consumed', 'detail': str(error)}
            return False
        match = ARM_REQUEST.fullmatch(raw)
        if not match:
            self._arm_request = {'status': 'rejected', 'reason': 'invalid_present_number'}
            return False
        frame = int(match[1])
        rejection = self._arm_rejection(frame)
        if rejection is not None:
            self._arm_request = {'status': 'rejected', 'reason': rejection, 'frame': frame}
            return False
        self.arm(frame)
        self._arm_request = {'status': 'accepted', 'frame': frame}
        return True

    def drive(self, unix_time: float) -> bool:
        """Append the exact command once; pass a timestamp sampled before the write."""
        if self._finished or self._queued_at is not None or len(self._neutral) != NEUTRAL_PRESENTS:
            return False
        if not math.isfinite(unix_time) or unix_time < self._neutral[-1].unix_time:
            raise ValueError('command time precedes its neutral evidence or is not finite')
        with (self._root / 'input.txt').open('ab') as ctl:
            ctl.write((self._command + '\n').encode('ascii'))
        self._queued_at = unix_time
        return True

    def log_line(self, line: str, observed_unix_time: float) -> None:
        if not self._requested or self._finished:
            return
        line = line.rstrip('\r\n')
        match = ACK.fullmatch(line)
        if not match:
            return
        if not math.isfinite(observed_unix_time):
            raise ValueError('guest acknowledgement observation time must be finite')
        ack = _Ack(match[1], int(match[2]), int(match[3]), int(match[4]), int(match[5], 0),
                   (int(match[6]), int(match[7]), int(match[8]), int(match[9])), observed_unix_time, line)
        old = self._last_ack
        if old is not None and (ack.sample <= old.sample or ack.host_ms < old.host_ms or
                                ack.observed_unix_time < old.observed_unix_time):
            return
        self._last_ack = ack
        if self._queued_at is None:
            if self._neutral:
                self._neutral.clear()
                self._prune()
            return
        if observed_unix_time < self._queued_at or self._proof_window_closed():
            return

        if self._press is None:
            if ack.edge == 'press' and ack.buttons == MOVEMENT_BUTTONS and ack.sticks == MOVEMENT_STICKS:
                self._press = ack
            else:
                self._note_interference('unexpected_input_before_analog_press', ack)
        elif self._release is None and not self._hold_interrupted:
            self._record_release(ack)
        elif self._release is not None:
            self._note_interference('unexpected_input_after_release', ack)
            self._after_release[:] = [item for item in self._after_release if item.unix_time < observed_unix_time]
            self._hold_interrupted = True
            self._prune()

    def _record_release(self, ack: _Ack) -> None:
        elapsed_ms = ack.host_ms - self._press.host_ms
        if (ack.edge != 'release' or ack.player != self._press.player or ack.buttons != 0 or
                ack.sticks != NEUTRAL_STICKS or elapsed_ms + 1 < self._hold_seconds * 1000):
            self._note_interference('unexpected_input_during_hold', ack)
            self._hold_interrupted = True
            self._held.clear()
        else:
            self._release = ack
            # The guest cannot have pressed before the append started. Combining
            # this lower bound with the guest edge interval (rounded to ms in
            # the host log) gives the earliest possible release in Unix time.
            # Using release observation as the upper bound could include a
            # post-release image published before the monitor drained the log.
            self._held_until = min(ack.observed_unix_time, self._queued_at + (elapsed_ms - 1) / 1000)
            self._held[:] = [item for item in self._held if item.unix_time < self._held_until]
        self._prune()

    def _note_interference(self, reason: str, ack: _Ack) -> None:
        if self._interference is None:
            self._interference = (reason, ack)

    def _complete(self) -> bool:
        return (self._interference is None and self._release is not None and
                len(self._held) == HELD_PRESENTS and len(self._after_release) == AFTER_RELEASE_PRESENTS)

    def _proof_window_closed(self) -> bool:
        return self._hold_interrupted or len(self._after_release) == AFTER_RELEASE_PRESENTS

    def finish(self) -> None:
        self._finished = True

    def _result(self) -> tuple[str, str | None]:
        if not self._requested:
            return 'not_requested', None
        if self._complete():
            return 'ready_for_review', None
        if self._start is None:
            pending, missing = 'awaiting_checkpoint', 'checkpoint_not_confirmed'
        elif self._armed is None:
            pending, missing = 'awaiting_arm', 'forest_not_armed'
        elif self._queued_at is None:
            pending = 'awaiting_neutral' if len(self._neutral) < NEUTRAL_PRESENTS else 'ready_to_send'
            missing = 'too_few_neutral_presents' if len(self._neutral) < NEUTRAL_PRESENTS else 'command_not_sent'
        elif self._press is None:
            pending, missing = 'awaiting_press', 'no_matching_analog_press'
        elif self._release is None:
            pending, missing = 'awaiting_release', 'no_matching_neutral_release'
        else:
            pending = 'awaiting_after_release'
            missing = 'too_few_held_presents' if len(self._held) < HELD_PRESENTS else 'too_few_after_release_presents'
        if self._finished or self._proof_window_closed():
            return 'insufficient_evidence', self._interference[0] if self._interference else missing
        return pending, None

    @property
    def state(self) -> dict:
        status, reason = self._result()
        verified_hold = self._release is not None
        return {
            'requested': self._requested, 'status': status, 'reason': reason,
            'post_load_frames': [asdict(item) for item in self._rolling],
            'arm_request': self._arm_request.copy() if self._arm_request is not None else None,
            'armed_frame': asdict(self._armed) if self._armed is not None else None,
            'neutral': [asdict(item) for item in self._neutral],
            'command': ({'line': self._command, 'hold_seconds': self._hold_seconds, 'queued_unix_time': self._queued_at}
                         if self._requested else None),
            'press': asdict(self._press) if self._press is not None else None,
            'held': [asdict(item) for item in self._held] if verified_hold else [],
            'hold_candidates': [] if verified_hold else [asdict(item) for item in self._held],
            'release': asdict(self._release) if verified_hold else None,
            'after_release': [asdict(item) for item in self._after_release],
            'interference': ({'reason': self._interference[0], 'ack': asdict(self._interference[1])}
                             if self._interference is not None else None),
        }
