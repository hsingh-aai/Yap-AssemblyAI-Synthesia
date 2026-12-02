"""Idle watchdog: end the session after N seconds with nothing happening, to save avatar minutes.

"Something happening" is: the user talking (or holding push-to-talk), the agent thinking or
speaking, or any RPC from the bridge. Pure asyncio, no LiveKit imports, so it is unit-tested.
"""

from __future__ import annotations

import asyncio
import time
from collections.abc import Awaitable, Callable


class IdleWatchdog:
    def __init__(self, timeout_s: float, *, clock: Callable[[], float] = time.monotonic) -> None:
        self._timeout = timeout_s
        self._clock = clock
        self._last_activity = clock()
        self._busy: set[str] = set()
        self._task: asyncio.Task[None] | None = None

    @property
    def enabled(self) -> bool:
        return self._timeout > 0

    def touch(self) -> None:
        """Record activity now."""
        self._last_activity = self._clock()

    def set_busy(self, reason: str, busy: bool) -> None:
        """While any reason is busy (e.g. 'ptt', 'agent', 'user'), the session never counts as idle."""
        if busy:
            self._busy.add(reason)
        else:
            self._busy.discard(reason)
        self.touch()

    def idle_for(self) -> float:
        if self._busy:
            return 0.0
        return max(0.0, self._clock() - self._last_activity)

    def expired(self) -> bool:
        return self.enabled and not self._busy and self.idle_for() >= self._timeout

    def start(self, on_idle: Callable[[], Awaitable[None]], *, poll_s: float = 1.0) -> None:
        if not self.enabled or self._task is not None:
            return
        self.touch()
        self._task = asyncio.create_task(self._run(on_idle, poll_s), name="idle_watchdog")

    async def _run(self, on_idle: Callable[[], Awaitable[None]], poll_s: float) -> None:
        while True:
            await asyncio.sleep(poll_s)
            if self.expired():
                await on_idle()
                return

    async def aclose(self) -> None:
        task, self._task = self._task, None
        # on_idle runs inside the watchdog task, and usually closes the watchdog: cancelling
        # the current task there would abort on_idle itself (bug seen live on 10 Nov 2026).
        if task is None or task.done() or task is asyncio.current_task():
            return
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
