# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""File-based run-control API: the shared reader / writer of gtopt_shared.status.

The stop file must be the own regular 0600 file gtopt's default
``api_stop_auth = owner`` trusts, written atomically and never through a
symlink; the status reader must never block on a FIFO, load a huge file
or raise on malformed input.
"""

from __future__ import annotations

import json
import os
import stat
from pathlib import Path

import pytest

from gtopt_shared import status as st


def _mode(path: Path) -> int:
    return stat.S_IMODE(path.lstat().st_mode)


# -- write_stop_request --------------------------------------------------------


def test_write_stop_request_mode_and_payload(tmp_path: Path) -> None:
    old = os.umask(0o002)  # the umask that made `touch` files 0664
    try:
        path = st.write_stop_request(tmp_path / "out", source="unit")
    finally:
        os.umask(old)
    assert path == tmp_path / "out" / st.STOP_REQUEST_FILE
    assert path.is_file() and not path.is_symlink()
    assert _mode(path) == 0o600
    assert path.lstat().st_uid == os.geteuid()
    payload = json.loads(path.read_text(encoding="utf-8"))
    assert payload["source"] == "unit"
    assert isinstance(payload["requested_at"], float)
    # No temporary left behind.
    assert [p.name for p in path.parent.iterdir()] == [st.STOP_REQUEST_FILE]


def test_write_stop_request_replaces_a_planted_symlink(tmp_path: Path) -> None:
    out = tmp_path / "out"
    out.mkdir()
    victim = tmp_path / "victim.txt"
    victim.write_text("precious\n", encoding="utf-8")
    (out / st.STOP_REQUEST_FILE).symlink_to(victim)
    path = st.write_stop_request(out)
    assert path is not None
    assert not path.is_symlink()
    assert _mode(path) == 0o600
    assert victim.read_text(encoding="utf-8") == "precious\n"


def test_write_stop_request_replaces_a_group_writable_file(tmp_path: Path) -> None:
    out = tmp_path / "out"
    out.mkdir()
    old = out / st.STOP_REQUEST_FILE
    old.write_text("{}", encoding="utf-8")
    old.chmod(0o666)
    path = st.write_stop_request(out)
    assert path is not None and _mode(path) == 0o600


def test_write_stop_request_failure_cleans_up(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    blocker = tmp_path / "f"
    blocker.write_text("", encoding="utf-8")
    assert st.write_stop_request(blocker / "out") is None  # mkdir fails

    out = tmp_path / "out"
    out.mkdir()

    def _fail(*_a: object, **_k: object) -> None:
        raise OSError("rename refused")

    monkeypatch.setattr(st.os, "replace", _fail)
    assert st.write_stop_request(out) is None
    assert not list(out.iterdir())  # the temporary was removed

    def _fail_unlink(*_a: object, **_k: object) -> None:
        raise OSError("unlink refused")

    monkeypatch.setattr(st.os, "unlink", _fail_unlink)
    assert st.write_stop_request(out) is None  # cleanup error swallowed


# -- read_status / read_status_bytes ------------------------------------------


def test_read_status_regular_file(tmp_path: Path) -> None:
    p = tmp_path / st.STATUS_FILE
    p.write_text(json.dumps({"status": "running", "iteration": 2}), encoding="utf-8")
    assert st.read_status(p) == {"status": "running", "iteration": 2}


@pytest.mark.parametrize(
    "content",
    [b"", b"{", b"[1, 2]", b"\xff\xfe not utf-8", b"[" * 100_000],
)
def test_read_status_malformed(tmp_path: Path, content: bytes) -> None:
    p = tmp_path / st.STATUS_FILE
    p.write_bytes(content)
    assert st.read_status(p) is None
    assert st.load_status(p) == {}


def test_read_status_size_cap(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    p = tmp_path / st.STATUS_FILE
    p.write_text(json.dumps({"status": "running", "pad": "x" * 200}), encoding="utf-8")
    monkeypatch.setattr(st, "MAX_STATUS_BYTES", 64)
    assert st.read_status_bytes(p, max_bytes=64) is None
    assert st.read_status(p) is None
    assert st.read_status_bytes(p, max_bytes=10_000) is not None


def test_read_status_bytes_growing_file(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A file that grows between fstat and read is still capped."""
    p = tmp_path / st.STATUS_FILE
    p.write_bytes(b"x" * 10)
    real_fstat = os.fstat

    class _Small:
        def __init__(self, inner: os.stat_result) -> None:
            self.st_mode = inner.st_mode
            self.st_size = 1

    monkeypatch.setattr(st.os, "fstat", lambda fd: _Small(real_fstat(fd)))
    assert st.read_status_bytes(p, max_bytes=5) is None


@pytest.mark.skipif(not hasattr(os, "mkfifo"), reason="POSIX FIFOs")
def test_read_status_never_blocks_on_a_fifo(tmp_path: Path) -> None:
    p = tmp_path / st.STATUS_FILE
    os.mkfifo(p)
    assert st.read_status(p) is None  # returns at once, no writer needed


def test_read_status_directory_and_missing(tmp_path: Path) -> None:
    d = tmp_path / st.STATUS_FILE
    d.mkdir()
    assert st.read_status(d) is None
    assert st.read_status(tmp_path / "missing.json") is None
    assert st.read_status(None) is None
    assert st.read_status(tmp_path / "missing.json", since=0.0) is None


def test_read_status_bytes_read_error(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    p = tmp_path / st.STATUS_FILE
    p.write_text("{}", encoding="utf-8")

    def _fail(*_a: object) -> bytes:
        raise OSError("EIO")

    monkeypatch.setattr(st.os, "read", _fail)
    assert st.read_status_bytes(p) is None


def test_read_status_since(tmp_path: Path) -> None:
    p = tmp_path / st.STATUS_FILE
    p.write_text('{"status": "done"}', encoding="utf-8")
    os.utime(p, (1000.0, 1000.0))
    assert st.read_status(p, since=2000.0) is None
    assert st.read_status(p, since=500.0) == {"status": "done"}


# -- wait_for_terminal_status -------------------------------------------------


class _Clock:
    def __init__(self) -> None:
        self.t = 0.0

    def now(self) -> float:
        return self.t

    def sleep(self, dt: float) -> None:
        self.t += dt


def test_wait_for_terminal_status_reaches_terminal(tmp_path: Path) -> None:
    p = tmp_path / st.STATUS_FILE
    seen: list[str] = []
    states = iter(["running", "running", "stopped"])
    clock = _Clock()

    def _sleep(dt: float) -> None:
        clock.sleep(dt)
        p.write_text(json.dumps({"status": next(states)}), encoding="utf-8")

    p.write_text('{"status": "initializing"}', encoding="utf-8")
    final = st.wait_for_terminal_status(
        p,
        poll=1.0,
        on_update=lambda d: seen.append(d["status"]),
        clock=clock.now,
        sleep=_sleep,
    )
    assert final == {"status": "stopped"}
    assert seen == ["initializing", "running", "running", "stopped"]


def test_wait_for_terminal_status_timeout(tmp_path: Path) -> None:
    clock = _Clock()
    final = st.wait_for_terminal_status(
        tmp_path / "missing.json",
        timeout=3.0,
        poll=1.0,
        clock=clock.now,
        sleep=clock.sleep,
    )
    assert final is None
    assert clock.t == pytest.approx(3.0)


def test_terminal_statuses_match_the_cpp_writers() -> None:
    for s in (
        "done",
        "stopped",
        "max_iterations",
        "stalled",
        "error",
        "converged",
    ):
        assert s in st.TERMINAL_STATUSES
    for s in ("running", "initializing"):
        assert s not in st.TERMINAL_STATUSES


# -- registry entry names -----------------------------------------------------


def test_registry_host_sanitises() -> None:
    assert st.registry_host("node-2.example.org") == "node-2.example.org"
    assert st.registry_host("we ird/hÖst") == "we_ird_h_st"
    assert st.registry_host() == st.registry_host(None)


@pytest.mark.parametrize(
    ("name", "expected"),
    [
        ("1234", (1234, "")),
        ("1234@node-1", (1234, "node-1")),
        ("abc", None),
        ("@host", None),
        ("12x@host", None),
    ],
)
def test_parse_registry_entry(name: str, expected: tuple[int, str] | None) -> None:
    assert st.parse_registry_entry(name) == expected
