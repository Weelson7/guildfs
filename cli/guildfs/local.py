"""a client of this machine's backend over the local interface (docs/LocalInterface.md), standard library only
a frame: a 4 byte big-endian length, a header of that length, then the raw bytes its "bytes" field announces
a header: keys and values in turn, each a UTF-8 string ending in a NUL byte
a connection starts with a hello holding the token from the state directory; an answer is item frames
(files, peers, data), then a last frame whose "ok" says whether the request succeeded
"""

from __future__ import annotations

import os
import socket
import struct
import time
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from types import TracebackType
from typing import Any

VERSION = 1
CHUNK = 1 << 20  # raw bytes in one frame, MAX_CHUNK in app/local.hpp
CONNECT_TIMEOUT_S = 5.0
# a request fails after this long with nothing sent or received, however long it moves bytes: an
# engine step it waits for ends well within it (a 64 MiB unit gets 69 s)
SILENCE_TIMEOUT_S = 300.0
NUMBERS = frozenset(
    {"version", "size", "file_size", "versions", "untrusted", "approvals", "required", "files"}
    | {"restored", "segments", "region", "owner", "capacity", "holders", "erasure_data"}
    | {"swarm_replicas", "archive_replicas", "critical_replicas", "erasure_parity"}
    | {"critical_approvals", "repair_scan", "archive_delay", "critical_delay", "scrub"}
    | {"bytes_per_s", "delay_us", "held_bytes", "seq", "time_ms", "us", "last", "written_us"}
)


class BackendError(RuntimeError):
    """a request the backend refused or failed, with its code from docs/LocalInterface.md"""

    def __init__(self, message: str, code: str) -> None:
        super().__init__(message)
        self.code = code


class NoBackendError(BackendError):
    """no backend answers for the state directory"""


def encode(**fields: object) -> bytes:
    out = bytearray()
    for key, value in fields.items():
        text = ("true" if value else "false") if isinstance(value, bool) else str(value)
        out += key.encode() + b"\0" + text.encode() + b"\0"
    return bytes(out)


def decode(header: bytes) -> dict[str, str]:
    parts = header.split(b"\0")[:-1]
    return {parts[i].decode(): parts[i + 1].decode(errors="replace") for i in range(0, len(parts), 2)}


def typed(header: dict[str, str]) -> dict[str, Any]:
    """a header's values as JSON would have them: numbers and booleans"""
    out: dict[str, Any] = {}
    for key, value in header.items():
        if key in NUMBERS and value.isdigit():
            out[key] = int(value)
        elif value in ("true", "false"):
            out[key] = value == "true"
        else:
            out[key] = value
    return out


@dataclass
class Answer:
    last: dict[str, Any]
    items: list[dict[str, Any]] = field(default_factory=list)


class Backend:
    """a connection to the backend of state directory `state`; `progress` hears the bytes of each
    data frame a put sends or a read takes"""

    def __init__(self, state: Path) -> None:
        self.progress: Callable[[int], object] = lambda _: None
        try:
            port = int((state / "backend.port").read_text())
            token = (state / "backend.token").read_text().strip()
            self.sock = socket.create_connection(("127.0.0.1", port), timeout=CONNECT_TIMEOUT_S)
        except (OSError, ValueError) as e:
            raise NoBackendError(
                f"no backend runs for {state}: start one with `guildfs start`, or run "
                "`guildfs serve` in the foreground",
                "none",
            ) from e
        self.sock.settimeout(SILENCE_TIMEOUT_S)  # per send or receive: silence, not duration
        # a small frame leaves at once: held back for the one before it to be acknowledged, each
        # small put waited 40 ms (performance.md, iteration 5)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        try:
            self.about = self.request("hello", token=token, version=VERSION).last
        except BackendError as e:
            self.close()
            raise NoBackendError(f"the backend of {state} refused this client: {e}", e.code) from e
        except OSError as e:
            self.close()
            raise NoBackendError(
                f"what listens on the port {state / 'backend.port'} names closed the connection: a "
                "backend that serves 32 commands already (try again), or no backend of this state",
                "none",
            ) from e

    def __enter__(self) -> Backend:
        return self

    def __exit__(
        self, kind: type[BaseException] | None, e: BaseException | None, tb: TracebackType | None
    ) -> None:
        self.close()

    def close(self) -> None:
        self.sock.close()

    def _send(self, header: bytes, data: bytes = b"") -> None:
        self.sock.sendall(struct.pack(">I", len(header)) + header)
        if data:  # sent as it is, not copied behind its header
            self.sock.sendall(data)

    def _exact(self, size: int) -> bytearray:
        """the next `size` bytes, received in place"""
        out = bytearray(size)
        view = memoryview(out)
        got = 0
        while got < size:
            try:
                n = self.sock.recv_into(view[got:])
            except TimeoutError as e:
                raise BackendError(
                    f"the backend said nothing for {self.sock.gettimeout():.0f} s", "timeout"
                ) from e
            if n == 0:
                raise BackendError("the backend closed the connection", "closed")
            got += n
        return out

    def answer(
        self,
        sink: Callable[[bytearray], object] | None = None,
        each: Callable[[dict[str, Any]], object] | None = None,
    ) -> Answer:
        """the items and last frame of an answer; data items go to `sink`, the others to `each` as
        they come, if given"""
        items: list[dict[str, Any]] = []
        while True:
            (length,) = struct.unpack(">I", self._exact(4))
            header = decode(bytes(self._exact(length)))
            data = self._exact(int(header.get("bytes", "0")))
            if "item" not in header:
                if header.get("ok") != "true":
                    raise BackendError(header.get("error", ""), header.get("code", ""))
                return Answer(typed(header), items)
            if header["item"] == "data" and sink is not None:
                sink(data)
            elif header["item"] != "data":
                (each or items.append)(typed(header))

    def request(self, op: str, **fields: object) -> Answer:
        self._send(encode(op=op, **fields))
        return self.answer()

    def put(self, local: Path, path: str, storage_class: str) -> int:
        """streams the local file in chunks; returns the new version"""
        if not local.is_file():
            raise OSError(f"put: {local} is no regular file")
        size = local.stat().st_size
        with local.open("rb") as f:
            self._send(encode(op="put", path=path, size=size, **{"class": storage_class}))
            for sent in range(0, size, CHUNK):
                chunk = f.read(min(CHUNK, size - sent))
                if not chunk:
                    self.close()  # the backend waits for bytes that will not come
                    raise OSError(f"{local} shrank while it was put")
                self._send(encode(item="data", bytes=len(chunk)), chunk)
                self.progress(len(chunk))
        return int(self.answer().last["version"])

    def get(self, path: str, local: Path, offset: int = 0, length: int | None = None) -> Answer:
        """streams the range into `local` through `<local>.part`, which replaces it once whole"""
        if local.is_dir():
            raise OSError(f"get: {local} is a folder; name the file to write")
        if not local.absolute().parent.is_dir():
            raise OSError(f"get: the folder {local.absolute().parent} does not exist")
        part = local.with_name(local.name + ".part")
        fields: dict[str, object] = {"path": path, "offset": offset}
        if length is not None:
            fields["length"] = length

        def write(data: bytearray) -> None:
            f.write(data)
            self.progress(len(data))

        try:
            f = part.open("wb")
        except OSError as e:
            raise OSError(f"get: cannot write {local}: {e.strerror}") from e
        try:
            with f:
                answer = self.request_into(write, **fields)
            if offset > answer.last["file_size"]:
                size = answer.last["file_size"]
                raise BackendError(f"get {path}: offset {offset} is past its end ({size} bytes)", "range")
            os.replace(part, local)
        except BaseException:
            part.unlink(missing_ok=True)
            raise
        return answer

    def request_into(self, sink: Callable[[bytearray], object], **fields: object) -> Answer:
        self._send(encode(op="read", **fields))
        return self.answer(sink)

    def follow(self, each: Callable[[dict[str, Any]], object], op: str, **fields: object) -> Answer:
        """as request, for an answer that streams (events): each item goes to `each`, with no
        timeout since events may be minutes apart"""
        self._send(encode(op=op, **fields))
        self.sock.settimeout(None)
        return self.answer(each=each)

    def ls(self, prefix: str) -> list[dict[str, Any]]:
        return self.request("ls", prefix=prefix).items

    def rm(self, path: str) -> dict[str, Any]:
        return self.request("rm", path=path).last


def listening(state: Path) -> bool:
    """whether something takes connections on the port of state directory `state`"""
    try:
        port = int((state / "backend.port").read_text())
        socket.create_connection(("127.0.0.1", port), timeout=1.0).close()
    except (OSError, ValueError):
        return False
    return True


def sync_line(d: dict[str, Any]) -> str:
    """what a sync did, and the files it left alone"""
    skipped = d.get("skipped") or []
    left = f"; skipped (a link out of the folder, or unreadable): {', '.join(skipped)}" if skipped else ""
    return f"{d['put']} put, {d['got']} got, {d['deleted']} deleted{left}"


def revoked_line(d: dict[str, Any]) -> str:
    """who was revoked and from when, as a local date and time"""
    if "at_us" not in d:
        return f"{d['revoked']} revoked"
    at = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(d["at_us"] / 1e6))
    return f"{d['revoked']} revoked from {at if d['at_us'] else 'the start'}"


def event_line(e: dict[str, Any]) -> str:
    """one of the backend's events as a line: when, what kind, and what it says"""
    at = time.strftime("%H:%M:%S", time.localtime(e.get("time_ms", 0) / 1000))
    if e["kind"] in ("put", "get"):
        what = f"{e['path']} {e['size']} bytes in {e['us'] / 1e6:.3f} s"
    elif e["kind"] in ("reachable", "unreachable"):
        what = e.get("name") or e["peer"]
    else:
        what = f"{e['op']}: {e['error']}"
    return f"{at} {e['kind']} {what}"
