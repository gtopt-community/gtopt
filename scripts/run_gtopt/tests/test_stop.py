# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``run_gtopt --stop`` and the host-aware run registry."""

from __future__ import annotations

import io
import json
import os
import stat
from pathlib import Path

import pytest

from gtopt_shared import status as st
from run_gtopt import _attach, _stop
from run_gtopt._attach import find_run_by_pid, list_runs, print_run_list
from run_gtopt._stop import resolve_stop_dir, stop_run


def _status(out_dir: Path, status: str, **extra: object) -> Path:
    out_dir.mkdir(parents=True, exist_ok=True)
    path = out_dir / st.STATUS_FILE
    path.write_text(json.dumps({"status": status, **extra}), encoding="utf-8")
    return path


@pytest.fixture
def registry(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path / "cache"))
    rdir = tmp_path / "cache" / "gtopt" / "runs"
    rdir.mkdir(parents=True)
    return rdir


# -- --stop ---------------------------------------------------------------


def test_stop_no_wait_writes_private_request(tmp_path: Path) -> None:
    out_dir = tmp_path / "case" / "output"
    _status(out_dir, "running", iteration=3, method="sddp")
    out = io.StringIO()
    assert stop_run(str(out_dir), wait=0, out=out) == 0
    req = out_dir / st.STOP_REQUEST_FILE
    assert req.is_file() and not req.is_symlink()
    assert stat.S_IMODE(req.lstat().st_mode) == 0o600
    assert json.loads(req.read_text(encoding="utf-8"))["source"] == "run_gtopt --stop"
    assert "stop requested" in out.getvalue()


def test_stop_waits_for_terminal_and_removes_request(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    out_dir = tmp_path / "output"
    status = _status(out_dir, "running", iteration=4, method="sddp")
    calls: list[float | None] = []

    def _wait(path: Path, **kw: object) -> dict[str, object]:
        calls.append(kw.get("timeout"))  # type: ignore[arg-type]
        on_update = kw["on_update"]
        assert callable(on_update)
        on_update({"status": "running", "iteration": 4, "method": "sddp"})
        on_update({"status": "running", "iteration": 4, "method": "sddp"})
        assert path == status
        assert (out_dir / st.STOP_REQUEST_FILE).is_file()
        return {"status": "stopped", "iteration": 5}

    monkeypatch.setattr(_stop, "wait_for_terminal_status", _wait)
    out = io.StringIO()
    assert stop_run(str(out_dir), out=out) == 0
    assert calls == [None]
    text = out.getvalue()
    assert "Ctrl-C to stop waiting" in text
    assert text.count("status=running iteration=4 method=sddp") == 1
    assert "run ended: status=stopped iteration=5" in text
    assert not (out_dir / st.STOP_REQUEST_FILE).exists()


def test_stop_timeout_keeps_request(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    out_dir = tmp_path / "output"
    _status(out_dir, "running")
    monkeypatch.setattr(_stop, "wait_for_terminal_status", lambda *_a, **_k: None)
    out, err = io.StringIO(), io.StringIO()
    assert stop_run(str(out_dir), wait=5, out=out, err=err) == 3
    assert "at most 5 s" in out.getvalue()
    assert "no terminal status within 5 s" in err.getvalue()
    assert (out_dir / st.STOP_REQUEST_FILE).is_file()


def test_stop_real_wait_loop(tmp_path: Path) -> None:
    """End to end with the real poller: the status is already final
    after the request (a run that just finished its iteration)."""
    out_dir = tmp_path / "output"
    status = _status(out_dir, "running")

    real_write = st.write_stop_request

    def _write_and_finish(d: Path, source: str = "x") -> Path | None:
        p = real_write(d, source=source)
        status.write_text('{"status": "stopped"}', encoding="utf-8")
        return p

    mp = pytest.MonkeyPatch()
    mp.setattr(_stop, "write_stop_request", _write_and_finish)
    try:
        assert stop_run(str(out_dir), wait=30, poll=0.01, out=io.StringIO()) == 0
    finally:
        mp.undo()
    assert not (out_dir / st.STOP_REQUEST_FILE).exists()


@pytest.mark.parametrize("final", ["done", "stopped", "converged", "error"])
def test_stop_ended_run_writes_nothing(tmp_path: Path, final: str) -> None:
    out_dir = tmp_path / "output"
    _status(out_dir, final)
    out = io.StringIO()
    assert stop_run(str(out_dir), out=out) == 0
    assert "run already ended" in out.getvalue()
    assert not (out_dir / st.STOP_REQUEST_FILE).exists()


def test_stop_unresolvable_target(tmp_path: Path) -> None:
    err = io.StringIO()
    assert stop_run(str(tmp_path / "nope"), err=err) == 2
    assert "could not resolve" in err.getvalue()


def test_stop_write_failure(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    out_dir = tmp_path / "output"
    _status(out_dir, "running")
    monkeypatch.setattr(_stop, "write_stop_request", lambda *_a, **_k: None)
    err = io.StringIO()
    assert stop_run(str(out_dir), out=io.StringIO(), err=err) == 1
    assert "could not write" in err.getvalue()


def test_resolve_stop_dir(tmp_path: Path) -> None:
    case = tmp_path / "case"
    out_dir = case / "results"
    status = _status(out_dir, "running")
    assert resolve_stop_dir(str(case)) == out_dir.resolve()
    assert resolve_stop_dir(str(status)) == out_dir.resolve()
    empty = tmp_path / "fresh"
    empty.mkdir()
    # No status yet: the directory itself.
    assert resolve_stop_dir(str(empty)) == empty.resolve()
    assert resolve_stop_dir(str(tmp_path / "missing")) is None


def test_stop_by_pid(registry: Path, tmp_path: Path) -> None:
    out_dir = tmp_path / "output"
    _status(out_dir, "running")
    (registry / f"{os.getpid()}@{st.registry_host()}").write_text(
        str(out_dir), encoding="utf-8"
    )
    assert resolve_stop_dir(str(os.getpid())) == out_dir


def test_main_stop_flag(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    from run_gtopt import main as main_mod  # noqa: PLC0415

    seen: list[tuple[str, float | None]] = []

    def _stop_run(target: str, *, wait: float | None = None) -> int:
        seen.append((target, wait))
        return 3

    monkeypatch.setattr(main_mod, "stop_run", _stop_run)
    with pytest.raises(SystemExit) as exc:
        main_mod.main(["--stop", str(tmp_path), "--stop-wait", "7"])
    assert exc.value.code == 3
    assert seen == [(str(tmp_path), 7.0)]


# -- host-aware registry ------------------------------------------------------


def test_registry_other_host_never_pruned(
    registry: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    out_a = tmp_path / "a" / "output"
    out_b = tmp_path / "b" / "output"
    _status(out_a, "running")
    _status(out_b, "running")
    here = st.registry_host()
    (registry / f"4242@{here}").write_text(str(out_a), encoding="utf-8")
    other = registry / "4242@some-other-host"
    other.write_text(str(out_b), encoding="utf-8")
    monkeypatch.setattr(_attach, "_pid_alive", lambda _pid: False)
    runs = list_runs(prune_stale=True)
    # The local dead run is pruned; the other host's entry stays listed.
    assert [(r.pid, r.host) for r in runs] == [(4242, "some-other-host")]
    assert other.exists()
    assert not (registry / f"4242@{here}").exists()
    buf = io.StringIO()
    monkeypatch.setattr("sys.stdout", buf)
    print_run_list(runs)
    assert "[host some-other-host]" in buf.getvalue()


def test_registry_local_host_entry_alive(
    registry: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    out_dir = tmp_path / "output"
    _status(out_dir, "running")
    here = st.registry_host()
    (registry / f"77@{here}").write_text(str(out_dir), encoding="utf-8")
    (registry / "77@x").mkdir()  # not a file: skipped
    (registry / "78@x").write_text("", encoding="utf-8")  # empty: skipped
    monkeypatch.setattr(_attach, "_pid_alive", lambda pid: pid == 77)
    runs = list_runs()
    assert [(r.pid, r.host, r.alive) for r in runs] == [(77, here, True)]
    info = find_run_by_pid(77)
    assert info is not None and info.output_dir == out_dir
    (registry / f"77@{here}").write_text("", encoding="utf-8")
    assert find_run_by_pid(77) is None
