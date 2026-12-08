"""Observe player foreground and Windows session lock transitions."""

from __future__ import annotations

from collections import deque
import ctypes as ct
import time
from typing import Literal, TypedDict


_LockState = Literal['locked', 'unlocked', 'unknown']
_WTS_SESSION_INFO_EX = 25  # WTSSessionInfoEx
_TIMELINE_LIMIT = 64


class _SessionState(TypedDict):
    foreground: bool | None
    lock_state: _LockState
    observed_unix_time: float


class _SessionSnapshot(TypedDict):
    last: _SessionState | None
    timeline: list[_SessionState]
    dropped_transitions: int


class _SessionInfoExPrefix(ct.Structure):
    # WTSINFOEXW: the level-one Data union is 8-byte aligned (it contains LARGE_INTEGERs).
    # Only the prefix through SessionFlags is needed; do not retain other session details.
    _fields_ = [('level', ct.c_uint32), ('_padding', ct.c_uint32), ('session_id', ct.c_uint32),
                ('connection_state', ct.c_int32), ('session_flags', ct.c_int32)]


class _WindowsSessionLock:
    def __init__(self):
        dll = getattr(ct, 'WinDLL')
        kernel = dll('kernel32')
        wts = dll('wtsapi32')
        dword = ct.c_uint32
        self._session_id = kernel.ProcessIdToSessionId
        self._session_id.restype = ct.c_int32
        self._session_id.argtypes = (dword, ct.POINTER(dword))
        self._query = wts.WTSQuerySessionInformationW
        self._query.restype = ct.c_int32
        self._query.argtypes = (ct.c_void_p, dword, ct.c_int, ct.POINTER(ct.c_void_p), ct.POINTER(dword))
        self._free = wts.WTSFreeMemory
        self._free.restype = None
        self._free.argtypes = (ct.c_void_p,)

    def __call__(self, pid: int) -> _LockState:
        session_id = ct.c_uint32()
        if not self._session_id(pid, ct.byref(session_id)):
            return 'unknown'
        buffer = ct.c_void_p()
        size = ct.c_uint32()
        if not self._query(None, session_id.value, _WTS_SESSION_INFO_EX, ct.byref(buffer), ct.byref(size)):
            return 'unknown'
        if not buffer:
            return 'unknown'
        try:
            if size.value < ct.sizeof(_SessionInfoExPrefix):
                return 'unknown'
            info = ct.cast(buffer, ct.POINTER(_SessionInfoExPrefix)).contents
            if info.level != 1 or info.session_id != session_id.value:
                return 'unknown'
            if info.session_flags == 0:  # WTS_SESSIONSTATE_LOCK on supported Windows versions
                return 'locked'
            if info.session_flags == 1:  # WTS_SESSIONSTATE_UNLOCK
                return 'unlocked'
            return 'unknown'
        finally:
            self._free(buffer)


class SessionEvidence:
    """Sample one player's session once per second by default; retain only state changes."""

    def __init__(self):
        self._lock: _WindowsSessionLock | None
        try:
            self._lock = _WindowsSessionLock()
        except (AttributeError, OSError):
            self._lock = None
        self._timeline: deque[_SessionState] = deque(maxlen=_TIMELINE_LIMIT)
        self._next_sample = 0.0
        self._dropped = 0

    def update(self, pid: int, foreground: bool | None, now: float, *, force: bool = False) -> _SessionState:
        """Return the latest state (treat as read-only); `now` is monotonic seconds."""
        last = self._timeline[-1] if self._timeline else None
        if not force and last is not None and now < self._next_sample:
            return last
        self._next_sample = now + 1.0
        lock_state: _LockState = self._lock(pid) if self._lock is not None else 'unknown'
        if last is not None and last['foreground'] == foreground and last['lock_state'] == lock_state:
            return last
        state: _SessionState = {'foreground': foreground, 'lock_state': lock_state, 'observed_unix_time': time.time()}
        if len(self._timeline) == _TIMELINE_LIMIT:
            self._dropped += 1
        self._timeline.append(state)
        return state

    def snapshot(self) -> _SessionSnapshot:
        """Return recorded states oldest first, with the first-observed time of each."""
        return {'last': self._timeline[-1] if self._timeline else None, 'timeline': list(self._timeline),
                'dropped_transitions': self._dropped}
