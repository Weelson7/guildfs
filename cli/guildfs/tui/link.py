"""the TUI's side of the local interface: a connection per request or transfer, opened in a worker
thread (guildfs.local.Backend), and the transfers it runs; every open connection is registered, so
quitting or cancelling shuts its socket and the thread blocked on it ends at once
a transfer moves one frame (1 MiB) at a time, so a slow side slows the other through TCP's window
and no buffer grows; the screens never wait on a transfer, they sample its counter
"""

from __future__ import annotations

import contextlib
import json
import os
import socket
import subprocess
import sys
import threading
import time
from collections import deque
from collections.abc import Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from guildfs.local import Answer, Backend, BackendError
from guildfs.tui.window import Sample

SAMPLES = 20  # 10 s of samples at the screen's 0.5 s
START_TIMEOUT_S = 90
# what a request may raise: refused or failed, a connection gone, a field missing or malformed
ERRORS = (BackendError, OSError, ValueError, KeyError)


class Link:
    """requests to the backend of one state directory, from any thread"""

    def __init__(self, state: Path, setup: Path) -> None:
        self.state = state
        self.setup = setup
        self.about: dict[str, Any] = {}
        self.pid = 0  # of a backend this TUI started
        self._open: set[Backend] = set()
        self._lock = threading.Lock()

    @contextlib.contextmanager
    def backend(self) -> Iterator[Backend]:
        b = Backend(self.state)
        self.about = b.about
        with self._lock:
            self._open.add(b)
        try:
            yield b
        finally:
            with self._lock:
                self._open.discard(b)
            b.close()

    def call(self, op: str, **fields: object) -> Answer:
        with self.backend() as b:
            return b.request(op, **fields)

    def close_all(self) -> None:
        with self._lock:
            for b in self._open:
                shut(b)

    def start(self) -> int:
        """runs `guildfs start` for this state directory, as the user would type it; its process"""
        cmd = [sys.executable, "-m", "guildfs", "--setup", str(self.setup)]
        cmd += ["--state", str(self.state), "start", "--json"]
        package = str(Path(__file__).resolve().parents[2])  # where guildfs is, however it runs
        env = {
            **os.environ,
            "PYTHONPATH": os.pathsep.join([package, os.environ.get("PYTHONPATH", "")]),
        }
        done = subprocess.run(
            cmd, env=env, capture_output=True, text=True, timeout=START_TIMEOUT_S, check=False
        )
        said = json.loads(done.stdout or "{}")
        if "pid" not in said:
            raise BackendError(said.get("error", done.stderr.strip()), "")
        self.pid = int(said["pid"])
        return self.pid


def shut(b: Backend) -> None:
    """ends a connection another thread may be blocked on: close alone would not wake it"""
    with contextlib.suppress(OSError):
        b.sock.shutdown(socket.SHUT_RDWR)


@dataclass
class Transfer:
    kind: str  # put or get
    path: str
    local: Path
    storage_class: str = "swarm"
    size: int | None = None  # unknown until a get opened the file
    done: int = 0
    state: str = "waiting"  # waiting, moving, done, failed: why, cancelled
    samples: deque[Sample] = field(default_factory=lambda: deque(maxlen=SAMPLES))
    backend: Backend | None = None

    def add(self, n: int) -> None:
        self.done += n
        if self.state == "waiting":
            self.state = "moving"

    def sample(self, now: float) -> None:
        if self.state in ("waiting", "moving"):
            self.samples.append((now, self.done))

    def cancel(self) -> None:
        if self.state in ("waiting", "moving"):
            self.state = "cancelled"
            if self.backend is not None:
                shut(self.backend)

    def run(self, link: Link) -> None:
        """moves the file; the outcome is in `state`, never raised"""
        try:
            with link.backend() as b:
                self.backend = b
                if self.state == "cancelled":
                    return
                b.progress = self.add
                self._move(b)
            self.state = "done"
        except ERRORS as e:
            self.state = "cancelled" if self.state == "cancelled" else f"failed: {e}"
        self.samples.append((time.monotonic(), self.done))

    def _move(self, b: Backend) -> None:
        if self.kind == "put":
            self.size = self.local.stat().st_size
            b.put(self.local, self.path, self.storage_class)
        else:
            self.size = int(b.request("open", path=self.path).last["file_size"])
            b.get(self.path, self.local)
