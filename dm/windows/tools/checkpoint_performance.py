"""Recognize and time the neutral Ocarina forest route from accepted Windows presents."""

from __future__ import annotations

import math
from pathlib import Path
import shutil


DEFAULT_FRAMES = 6
MAX_FRAMES = 64
DEFAULT_NO_PROGRESS_SECONDS = 600
_SESSION_GRACE_SECONDS = 15
_ACTIVE_NO_PROGRESS_SECONDS = 120
_ROUTE_MILESTONES = ('title_menu', 'save_slot_open', 'first_mesh')


class _ForestReference:
    def __init__(self, reference: Path):
        try:
            from PIL import Image, ImageChops, ImageStat
        except ImportError as error:
            raise ValueError('--performance-reference needs Pillow in the checkpoint runner environment') from error
        self._image, self._chops, self._stat = Image, ImageChops, ImageStat
        with Image.open(reference) as image:
            if image.width * 9 != image.height * 16:
                raise ValueError(f'{reference}: forest comparison requires the full 16:9 scanout')
            normal = self._normalize(image)
        self._thumbnail = self._thumb(normal)
        # The fixed heart HUD is a second signal independent of the forest backdrop.
        pixels = normal.load()
        self._hearts = [(x, y, color) for y in range(3, 31) for x in range(5, 64)
                        if (color := pixels[x, y])[0] - max(color[1:]) > 65]
        if len(self._hearts) < 32:
            raise ValueError(f'{reference}: forest reference lacks the red heart HUD in the expected position')

    def _normalize(self, image):
        return image.convert('RGB').resize((480, 270), self._image.Resampling.BICUBIC)

    def _thumb(self, image):
        return image.resize((48, 27), self._image.Resampling.BICUBIC)

    def inspect(self, path: Path) -> dict:
        with self._image.open(path) as image:
            if image.width * 9 != image.height * 16:
                return {'scene_mae': None, 'heart_match': None, 'matched': False}
            normal = self._normalize(image)
        diff = self._chops.difference(self._thumb(normal), self._thumbnail)
        scene_mae = sum(self._stat.Stat(diff).mean) / 3
        pixels = normal.load()
        heart_match = sum(max(abs(a - b) for a, b in zip(pixels[x, y], color)) < 23
                          for x, y, color in self._hearts) / len(self._hearts)
        return {'scene_mae': scene_mae, 'heart_match': heart_match,
                'matched': scene_mae < 18 and heart_match > .75}


class PerformanceWindow:
    """One bounded window of consecutive, session-qualified forest scanouts."""

    def __init__(self, root: Path, reference: Path, *, frames: int, no_progress_seconds: float):
        if not 2 <= frames <= MAX_FRAMES:
            raise ValueError(f'--performance-frames must be between 2 and {MAX_FRAMES}')
        if not math.isfinite(no_progress_seconds) or no_progress_seconds <= 0:
            raise ValueError('--performance-no-progress-seconds must be positive and finite')
        self._root = root
        self._reference = _ForestReference(reference)
        self._active_limit = min(no_progress_seconds, _ACTIVE_NO_PROGRESS_SECONDS)
        self._frames: list[dict] = []
        self._route_stage = 0
        self._session_bad_since: float | None = None
        self._last_candidate_present = 0
        self.stop_reason: str | None = None
        self.stop_error: str | None = None
        self.settings = {'reference': str(reference.resolve()), 'target_frames': frames,
                         'no_progress_seconds': no_progress_seconds, 'active_no_progress_seconds': self._active_limit,
                         'session_grace_seconds': _SESSION_GRACE_SECONDS}
        self.state = dict(self.settings, status='preparing', reason=None, waiting_for='title_menu',
                          last_progress=None, last_candidate=None, best_consecutive_frames=0,
                          saw_loading_black=False, saw_loading_clear=False, frames=self._frames)

    def start(self, now: float) -> None:
        self._started = self._last_progress = now
        self.state['status'] = 'collecting'
        self._progress(now, 'player_launched')

    def _progress(self, now: float, milestone: str) -> None:
        self._last_progress = now
        self.state['last_progress'] = {'milestone': milestone, 'elapsed_s': now - self._started}

    def _fail(self, stop_reason: str, reason: str, error: str) -> None:
        self.stop_reason, self.stop_error = stop_reason, error
        self.state.update(status='incomplete', reason=reason)

    def _clear_window(self) -> None:
        for frame in self._frames:
            (self._root / frame['image']).unlink(missing_ok=True)
        self._frames.clear()

    def update(self, now: float, *, title_matched: bool, slot_open: bool, mesh_unix_time: float | None,
               frame: dict | None, session: dict) -> None:
        if self.stop_reason:
            return
        foreground, lock = session['foreground'], session['lock_state']
        qualified = foreground is True and lock == 'unlocked'
        if qualified:
            self._session_bad_since = None
        else:
            self._clear_window()
            if self._session_bad_since is None:
                self._session_bad_since = max(now, self._started + _SESSION_GRACE_SECONDS)
            if now - self._session_bad_since >= self._active_limit:
                reason = ('session_locked' if lock == 'locked' else
                          'session_not_foreground' if foreground is not True else 'session_lock_unknown')
                self._fail('performance_session_unqualified', reason,
                           f'performance session was not foreground and unlocked for {self._active_limit:g} seconds ({reason})')
                return

        # Both clocks are based on monotonic time; presents and focus changes are
        # not progress. In particular rebuilding an interrupted streak to its old
        # length cannot indefinitely defer the deadline.
        waiting_for = self.state['waiting_for']
        anchored = self.state['best_consecutive_frames'] > 0
        limit = self._active_limit if anchored else self.settings['no_progress_seconds']
        if now - self._last_progress >= limit:
            stop = 'performance_window_stalled' if anchored else 'performance_no_progress'
            self._fail(stop, f'no_progress_awaiting_{waiting_for}',
                       f'performance checkpoint made no progress for {limit:g} seconds while awaiting {waiting_for}')
            return

        route_stage = (0 if not title_matched else 1 if not slot_open else 2 if mesh_unix_time is None else 3)
        if route_stage > self._route_stage:
            self._route_stage = route_stage
            self._progress(now, _ROUTE_MILESTONES[route_stage - 1])
            self.state['waiting_for'] = _ROUTE_MILESTONES[route_stage] if route_stage < 3 else 'visible_forest'
        if (route_stage != 3 or not qualified or frame is None or frame['unix_time'] <= mesh_unix_time
                or frame['unix_time'] < session['observed_unix_time'] or frame['frame'] <= self._last_candidate_present):
            return

        self._last_candidate_present = frame['frame']
        # The observed fade and return to nonblack can each extend the loading
        # budget once. A loading spinner or a cycling wrong scene cannot keep it alive.
        if not anchored:
            if frame['black'] and not self.state['saw_loading_black']:
                self.state['saw_loading_black'] = True
                self._progress(now, 'loading_fade_black')
            elif not frame['black'] and self.state['saw_loading_black'] and not self.state['saw_loading_clear']:
                self.state['saw_loading_clear'] = True
                self._progress(now, 'loading_fade_cleared')
        scores = ({'scene_mae': None, 'heart_match': None, 'matched': False} if frame['black'] else
                  self._reference.inspect(self._root / frame['image']))
        evidence = {key: frame[key] for key in ('frame', 'unix_time', 'black')}
        evidence.update(scores, foreground=foreground, lock_state=lock,
                        session_observed_unix_time=session['observed_unix_time'])
        self.state['last_candidate'] = evidence
        if not scores['matched']:
            self._clear_window()
            return

        if self._frames:
            previous = self._frames[-1]
            if frame['frame'] != previous['frame'] + 1 or frame['unix_time'] <= previous['unix_time']:
                self._clear_window()
        interval = frame['unix_time'] - self._frames[-1]['unix_time'] if self._frames else None
        image = f"performance-frames/present-{frame['frame']:08d}.ppm"
        target = self._root / image
        if not self._frames:
            target.parent.mkdir(exist_ok=True)
        shutil.copyfile(self._root / frame['image'], target)
        self._frames.append(dict(evidence, image=image, interval_s=interval))
        if len(self._frames) > self.state['best_consecutive_frames']:
            self.state['best_consecutive_frames'] = len(self._frames)
            self._progress(now, 'visible_forest' if not anchored else 'consecutive_forest_frame')
            self.state['waiting_for'] = 'consecutive_forest_frames'
        if len(self._frames) == self.settings['target_frames']:
            self.stop_reason = 'performance_window_captured'
            self.state.update(status='complete', reason='consecutive_verified_forest_frames', waiting_for=None)

    def finish(self, reason: str) -> None:
        if self.stop_reason is None:
            self.state.update(status='incomplete', reason=reason)
