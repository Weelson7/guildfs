"""guildfs sync (S14): keeps a local folder and a guild prefix in step, two ways, from an index of the
last pass (one JSON file per folder and prefix in the state directory): a local file new or changed
since is put, a guild file newer than the index whose local copy did not change is got, a file synced
before and now missing on one side is deleted on the other, and a file changed on both sides is put
from the local side, so the guild keeps the other change in its history
"""

from __future__ import annotations

import hashlib
import json
import os
import threading
import time
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:  # needed only to type the client
    from guildfs.local import Backend


@dataclass
class Pair:
    """a folder and the guild prefix it mirrors, the state directory that keeps their index, and
    the storage class files are put in"""

    folder: Path
    prefix: str
    state: Path
    storage_class: str = "swarm"
    emptied: bool = False  # the folder was emptied on purpose: its files go from the guild too
    # opens one more connection to the backend, which serves each at once: with it, WORKERS files
    # are carried at a time; without, one
    connect: Callable[[], Backend] | None = None


WORKERS = 8
# a file to carry: its relative path, its index entry, its local stamp and its version in the guild
Job = tuple[str, Any, list[int] | None, int | None]


@dataclass
class Counts:
    put: int = 0
    got: int = 0
    deleted: int = 0
    skipped: list[str] = field(default_factory=list)  # left alone: a link out, an unreadable file


def _index_file(state: Path, folder: Path, prefix: str) -> Path:
    tag = hashlib.sha256(f"{folder.resolve()}\0{prefix}".encode()).hexdigest()[:16]
    return state / f"sync-{tag}.json"


def _stamp(p: Path) -> list[int] | None:
    """what tells a change of a local file: [mtime_ns, size]; None if it is not there"""
    if not p.is_file():
        return None
    st = p.stat()
    return [st.st_mtime_ns, st.st_size]


def _syncable(rel: str) -> bool:
    """whether a relative path names a file inside the folder: no empty, absolute, `.` or `..`
    part, no backslash, and not a download in progress (get writes <name>.part first)"""
    parts = rel.split("/")
    return (
        bool(rel)
        and "\\" not in rel
        and all(p not in ("", ".", "..") for p in parts)
        and not rel.endswith(".part")
    )


def _local(folder: Path, skipped: list[str]) -> dict[str, list[int]]:
    """every regular file under the folder that sync may carry, by relative path; a link to a file
    outside the folder, and a file that cannot be read, are named in `skipped` and left alone"""
    out: dict[str, list[int]] = {}
    root = folder.resolve()
    for p in sorted(folder.rglob("*")):
        rel = p.relative_to(folder).as_posix()
        if not p.is_file() or not _syncable(rel):
            continue
        if not p.resolve().is_relative_to(root) or not os.access(p, os.R_OK):
            skipped.append(rel)
            continue
        st = p.stat()
        out[rel] = [st.st_mtime_ns, st.st_size]
    return out


def _load(index_path: Path) -> dict[str, Any]:
    """the index of the last pass; an unreadable one counts as none, so every file is compared
    afresh (a change on both sides is then put from the folder)"""
    try:
        loaded = json.loads(index_path.read_text())
    except (OSError, ValueError):
        return {}
    return loaded if isinstance(loaded, dict) else {}


def _save(index_path: Path, index: dict[str, Any]) -> None:
    """replaces the index whole, so a crash leaves the old one or the new one"""
    index_path.parent.mkdir(parents=True, exist_ok=True)
    temporary = index_path.with_suffix(".tmp")
    temporary.write_text(json.dumps(index, sort_keys=True))
    os.replace(temporary, index_path)


def _carry(client: Backend, pair: Pair, prefix: str, job: Job) -> tuple[str, Any, str]:
    """carries one file whichever way it changed; answers its path, its new index entry (None once
    it is on neither side) and what was done: put, got, deleted or nothing"""
    rel, known, here, there = job
    folder = pair.folder
    changed_here = here is not None and (known is None or here != known["local"])
    changed_there = there is not None and (known is None or there != known["version"])
    stamp = _stamp(folder / rel)  # before an upload, so an edit during it is seen next pass
    done = ""
    if changed_here:
        there = client.put(folder / rel, prefix + rel, pair.storage_class)
        done = "put"
    elif changed_there and there is not None:
        (folder / rel).parent.mkdir(parents=True, exist_ok=True)
        client.get(prefix + rel, folder / rel)
        done = "got"
    elif known is not None and here is None and there is not None:
        client.rm(prefix + rel)
        done, there = "deleted", None
    elif known is not None and there is None and here is not None:
        (folder / rel).unlink()
        done, here = "deleted", None
    here = stamp if changed_here else _stamp(folder / rel)
    whole = here is not None and there is not None
    return rel, {"local": here, "version": there} if whole else None, done


def _carry_all(client: Backend, pair: Pair, prefix: str, jobs: list[Job]) -> list[tuple[str, Any, str]]:
    """every job, WORKERS at a time when the pair can open connections, each worker on its own"""
    connect = pair.connect
    if connect is None or len(jobs) < 2:
        return [_carry(client, pair, prefix, job) for job in jobs]
    own = threading.local()
    opened: list[Backend] = []

    def one(job: Job) -> tuple[str, Any, str]:
        if not hasattr(own, "client"):
            own.client = connect()
            opened.append(own.client)
        return _carry(own.client, pair, prefix, job)

    try:
        with ThreadPoolExecutor(WORKERS) as pool:
            return list(pool.map(one, jobs))
    finally:
        for c in opened:
            c.close()


def sync_once(client: Backend, pair: Pair) -> Counts:
    folder, state = pair.folder, pair.state
    prefix = pair.prefix if not pair.prefix or pair.prefix.endswith("/") else pair.prefix + "/"
    if not folder.is_dir():
        raise RuntimeError(
            f"sync: {folder} is no folder (missing, renamed, not mounted?); nothing was changed"
        )
    index_path = _index_file(state, folder, prefix)
    index = _load(index_path)
    counts = Counts()
    local = _local(folder, counts.skipped)
    if index and not local and not pair.emptied:
        raise RuntimeError(
            f"sync: {folder} is empty and {len(index)} files were synced from it before: nothing was "
            "changed, as a folder that is not mounted looks the same; pass --emptied to delete them "
            "in the guild"
        )
    remote = {
        e["path"][len(prefix) :]: e["version"]
        for e in client.ls(prefix)
        if e["kind"] == "file" and _syncable(e["path"][len(prefix) :])
    }
    names = sorted((set(local) | set(remote) | set(index)) - set(counts.skipped))
    jobs: list[Job] = [(rel, index.get(rel), local.get(rel), remote.get(rel)) for rel in names]
    for rel, entry, done in _carry_all(client, pair, prefix, jobs):
        if done:
            setattr(counts, done, getattr(counts, done) + 1)
        if entry is None:
            index.pop(rel, None)
        else:
            index[rel] = entry
    _save(index_path, index)
    return counts


def sync(client: Backend, pair: Pair, watch: bool = False, interval: float = 5.0) -> Counts:
    """one pass, or with `watch` passes until interrupted, which ends them quietly"""
    total = Counts()
    try:
        while True:
            c = sync_once(client, pair)
            total.put, total.got, total.deleted = (
                total.put + c.put,
                total.got + c.got,
                total.deleted + c.deleted,
            )
            total.skipped = c.skipped  # what the last pass left alone
            if not watch:
                return total
            time.sleep(interval)
    except KeyboardInterrupt:
        if not watch:
            raise
    return total
