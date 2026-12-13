"""A small single-threaded event loop: readers (select) and timers.

The daemon sleeps in select() until a socket is readable or the next timer
is due; nothing polls. A callback that raises is logged and the loop goes on.
"""
import collections
import heapq
import itertools
import os
import selectors
import sys
import time
import traceback


class Timer:
    __slots__ = ("when", "cb", "cancelled")

    def __init__(self, when, cb):
        self.when, self.cb, self.cancelled = when, cb, False

    def cancel(self):
        self.cancelled = True


class Loop:
    def __init__(self, clock=time.monotonic):
        self.clock = clock
        self.sel = selectors.DefaultSelector()
        self.timers = []
        self._seq = itertools.count()
        self.running = False
        self._soon = collections.deque()
        self._r, self._w = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
        self.sel.register(self._r, selectors.EVENT_READ, self._wakeup)

    def add_reader(self, f, cb):
        try:
            self.sel.register(f, selectors.EVENT_READ, cb)
        except KeyError:
            self.sel.modify(f, selectors.EVENT_READ, cb)

    def remove_reader(self, f):
        try:
            self.sel.unregister(f)
        except (KeyError, ValueError, OSError):
            pass

    def call_at(self, when, cb):
        t = Timer(when, cb)
        heapq.heappush(self.timers, (when, next(self._seq), t))
        return t

    def call_later(self, delay, cb):
        return self.call_at(self.clock() + delay, cb)

    def call_soon_threadsafe(self, cb):
        self._soon.append(cb)
        try:
            os.write(self._w, b"x")
        except BlockingIOError:
            pass

    def _wakeup(self):
        try:
            while os.read(self._r, 512):
                pass
        except BlockingIOError:
            pass
        while self._soon:
            self._call(self._soon.popleft())

    @staticmethod
    def _call(cb):
        try:
            cb()
        except Exception:   # keep serving; log the bug
            traceback.print_exc(file=sys.stderr)

    def run_once(self, max_wait=None):
        while self.timers and self.timers[0][2].cancelled:
            heapq.heappop(self.timers)
        timeout = max_wait
        if self.timers:
            due = max(0.0, self.timers[0][0] - self.clock())
            timeout = due if timeout is None else min(timeout, due)
        for key, _ev in self.sel.select(timeout):
            self._call(key.data)
        now = self.clock()
        while self.timers and self.timers[0][0] <= now:
            _w, _s, t = heapq.heappop(self.timers)
            if not t.cancelled:
                self._call(t.cb)

    def run(self):
        self.running = True
        while self.running:
            self.run_once()

    def stop(self):
        self.running = False
        self.call_soon_threadsafe(lambda: None)
