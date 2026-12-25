# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Subprocess / log-tailing tests for run_gtopt._runner.

The ``subprocess`` module used by ``_runner`` is replaced by a fake so no
real process (and never a real solver) is launched.
"""

from __future__ import annotations

import io
import json
import signal
import threading
from pathlib import Path
from types import SimpleNamespace
from collections.abc import Callable
from typing import Any

import pytest

from run_gtopt import _runner, _tui
from run_gtopt._runner import (
    _build_gtopt_cmd,
    _build_ld_library_path,
    _plugin_resolutions,
    _readelf_dynamic,
    _find_case_json,
    _resolve_log_dir,
    _resolve_log_dir_candidates,
    _run_batch,
    _run_interactive,
    _snapshot_gtopt_logs,
    _tail_log_to,
    _wait_for_new_log,
    _wait_for_new_log_multi,
    _watch_and_tail,
    _watch_and_tail_multi,
    check_solution,
    run_check_lp,
    run_gtopt,
    run_plexos2gtopt,
    run_plp2gtopt,
)


def _no_popen(cmd: list[str]) -> Any:
    raise AssertionError(f"unexpected Popen({cmd})")


class _FakeSubprocess:
    """Drop-in for the ``subprocess`` module as used by ``_runner``."""

    DEVNULL = -3
    STDOUT = -2

    def __init__(self, returncode: int = 0, stdout: str = "", stderr: str = ""):
        self.returncode = returncode
        self.stdout = stdout
        self.stderr = stderr
        self.calls: list[tuple[list[str], dict[str, Any]]] = []
        self.on_run: Callable[[list[str]], None] | None = None
        self.popen_factory: Callable[[list[str]], Any] = _no_popen

    def run(self, cmd: list[str], **kwargs: Any) -> SimpleNamespace:
        self.calls.append((cmd, kwargs))
        if self.on_run is not None:
            self.on_run(cmd)
        return SimpleNamespace(
            returncode=self.returncode, stdout=self.stdout, stderr=self.stderr
        )

    def Popen(self, cmd: list[str], **kwargs: Any) -> Any:  # noqa: N802  # pylint: disable=invalid-name
        self.calls.append((cmd, kwargs))
        return self.popen_factory(cmd)


@pytest.fixture(name="fake_sp")
def _fake_sp(monkeypatch: pytest.MonkeyPatch) -> _FakeSubprocess:
    fake = _FakeSubprocess()
    monkeypatch.setattr(_runner, "subprocess", fake)
    return fake


# ---------------------------------------------------------------------------
# Converters / command building
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("rc", [0, 3])
def test_run_converters(fake_sp: _FakeSubprocess, tmp_path: Path, rc: int) -> None:
    fake_sp.returncode = rc
    assert run_plp2gtopt("plp2gtopt", tmp_path, tmp_path / "o", ["-y", "1"]) == rc
    assert fake_sp.calls[-1][0][-2:] == ["-y", "1"]
    assert run_plexos2gtopt("plexos2gtopt", tmp_path, tmp_path / "o") == rc
    assert run_plexos2gtopt("plexos2gtopt", tmp_path, tmp_path / "o", ["-q"]) == rc
    assert fake_sp.calls[-1][0] == [
        "plexos2gtopt",
        str(tmp_path),
        "-o",
        str(tmp_path / "o"),
        "-q",
    ]


def test_build_gtopt_cmd(tmp_path: Path) -> None:
    assert _build_gtopt_cmd("g", tmp_path) == ["g", str(tmp_path)]
    assert _build_gtopt_cmd("g", tmp_path, 4, "zstd", ["--x"]) == [
        "g",
        str(tmp_path),
        "--x",
    ]


# ---------------------------------------------------------------------------
# LD_LIBRARY_PATH / RUNPATH
# ---------------------------------------------------------------------------


def test_readelf_dynamic_parses_needed_and_runpath(
    fake_sp: _FakeSubprocess, tmp_path: Path
) -> None:
    fake_sp.stdout = (
        " 0x1 (NEEDED) Shared library: [libc.so]\n"
        " 0x1 (NEEDED) Shared library: [libhighs.so.1]\n"
        " 0xe (SONAME) Library soname: [libx.so]\n"
        " 0x1d (RUNPATH) Library runpath: [/opt/a:$ORIGIN::/opt/b]\n"
        " 0xf (RPATH) Library rpath: [/ignored/second]\n"
    )
    assert _readelf_dynamic(tmp_path / "x.so") == (
        ["libc.so", "libhighs.so.1"],
        ["/opt/a", "$ORIGIN", "/opt/b"],
    )


def test_readelf_dynamic_malformed_and_missing(
    fake_sp: _FakeSubprocess, tmp_path: Path
) -> None:
    fake_sp.stdout = "RPATH without brackets\n (NEEDED) no brackets either\n"
    assert _readelf_dynamic(tmp_path / "x.so") == ([], [])

    def _raise(_cmd: list[str]) -> None:
        raise FileNotFoundError("readelf")

    fake_sp.on_run = _raise
    assert _readelf_dynamic(tmp_path / "x.so") == ([], [])


def _fake_elf(
    monkeypatch: pytest.MonkeyPatch, table: dict[str, tuple[list[str], list[str]]]
) -> None:
    """readelf stand-in: plugin file name -> (NEEDED, RUNPATH)."""
    monkeypatch.setattr(
        _runner, "_readelf_dynamic", lambda so: table.get(Path(so).name, ([], []))
    )


def _lib(path: Path) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("", encoding="utf-8")
    return path


def test_plugin_resolutions_origin_and_first_match(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    plugin = _lib(tmp_path / "plugins" / "libgtopt_solver_x.so")
    _lib(tmp_path / "plugins" / "libown.so.1")
    _lib(tmp_path / "first" / "libdup.so.1")
    _lib(tmp_path / "second" / "libdup.so.1")
    _fake_elf(
        monkeypatch,
        {
            plugin.name: (
                ["libown.so.1", "libdup.so.1", "libc.so.6"],
                ["$ORIGIN", str(tmp_path / "first"), str(tmp_path / "second")],
            )
        },
    )
    assert _plugin_resolutions(plugin) == {
        "libown.so.1": (tmp_path / "plugins").resolve(),
        "libdup.so.1": (tmp_path / "first").resolve(),
    }


def test_build_ld_library_path_own_tree_only(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    bin_dir = tmp_path / "bin"
    plugins = bin_dir / "plugins"
    _lib(plugins / "libgtopt_solver_a.so")
    _lib(plugins / "libgtopt_solver_b.so")
    solver_lib = tmp_path / "solver_lib"
    _lib(solver_lib / "libsolver.so.1")
    _fake_elf(
        monkeypatch,
        {
            "libgtopt_solver_a.so": (["libsolver.so.1"], [str(solver_lib)]),
            "libgtopt_solver_b.so": ([], [str(solver_lib), str(plugins)]),
        },
    )
    monkeypatch.setenv("LD_LIBRARY_PATH", "/existing")
    parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert str(plugins.resolve()) in parts
    assert str(bin_dir.resolve()) in parts
    # A plugin's RUNPATH is never exported: it applies on dlopen anyway.
    assert str(solver_lib.resolve()) not in parts
    assert parts[-1] == "/existing"

    monkeypatch.delenv("LD_LIBRARY_PATH")
    assert "/existing" not in _build_ld_library_path(str(bin_dir / "gtopt"))


def test_build_ld_library_path_two_plugins_same_soname(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """#1114: one plugin's RUNPATH dir must not shadow another's libhighs.

    The CPLEX plugin's RUNPATH holds ``local_lib`` (a stale
    ``libhighs.so.1``), the HiGHS plugin's RUNPATH the right HiGHS.  The
    old code merged both RUNPATHs into ``LD_LIBRARY_PATH``, CPLEX's first,
    so the HiGHS plugin loaded the stale libhighs.
    """
    prefix = tmp_path / "prefix"
    bin_dir = prefix / "bin"
    plugins = prefix / "lib" / "gtopt" / "plugins"
    _lib(bin_dir / "gtopt")
    _lib(plugins / "libgtopt_solver_cplex.so")
    _lib(plugins / "libgtopt_solver_highs.so")
    local_lib = tmp_path / "local_lib"
    _lib(local_lib / "libhighs.so.1")
    _lib(local_lib / "libcplex.so")
    highs = tmp_path / "highs-hipo" / "lib"
    _lib(highs / "libhighs.so.1")
    _fake_elf(
        monkeypatch,
        {
            "libgtopt_solver_cplex.so": (["libcplex.so"], [str(local_lib)]),
            "libgtopt_solver_highs.so": (["libhighs.so.1"], [str(highs)]),
        },
    )
    monkeypatch.delenv("LD_LIBRARY_PATH", raising=False)
    parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert str(local_lib.resolve()) not in parts
    assert str(highs.resolve()) not in parts
    assert str(plugins.resolve()) in parts
    assert str(bin_dir.resolve()) in parts


def test_build_ld_library_path_drops_own_dir_that_shadows(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """A gtopt-tree dir holding a soname a plugin resolves elsewhere is left out.

    Old-layout installs put gtopt in ``~/.local/bin``, so ``bin/../lib`` is
    ``~/.local/lib``, where a stale ``libhighs.so.1`` link may live.
    """
    prefix = tmp_path / "dotlocal"
    bin_dir = prefix / "bin"
    lib = prefix / "lib"
    plugins = lib / "gtopt" / "plugins"
    _lib(bin_dir / "gtopt")
    _lib(plugins / "libgtopt_solver_highs.so")
    _lib(lib / "libhighs.so.1")  # stale
    highs = tmp_path / "highs-hipo" / "lib"
    _lib(highs / "libhighs.so.1")
    _fake_elf(
        monkeypatch,
        {"libgtopt_solver_highs.so": (["libhighs.so.1"], [str(highs)])},
    )
    monkeypatch.delenv("LD_LIBRARY_PATH", raising=False)
    parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert str(lib.resolve()) not in parts
    assert str(plugins.resolve()) in parts

    # The plugin resolving libhighs from that very dir keeps it in.
    _fake_elf(
        monkeypatch,
        {"libgtopt_solver_highs.so": (["libhighs.so.1"], [str(lib), str(highs)])},
    )
    parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert str(lib.resolve()) in parts


def _cbc_layout(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path, *, with_clp: bool = True
) -> tuple[Path, Path]:
    """CBC plugin whose RUNPATH holds libCbc; libCbc (no RUNPATH) needs libClp."""
    bin_dir = tmp_path / "bin"
    plugins = bin_dir / "plugins"
    _lib(plugins / "libgtopt_solver_cbc.so")
    coin = tmp_path / "coin" / "lib"
    _lib(coin / "libCbc.so.3")
    if with_clp:
        _lib(coin / "libClp.so.1")
    _fake_elf(
        monkeypatch,
        {
            "libgtopt_solver_cbc.so": (["libCbc.so.3", "libc.so.6"], [str(coin)]),
            "libCbc.so.3": (["libClp.so.1", "libc.so.6"], []),
            "libClp.so.1": (["libCoinUtils.so.3"], []),
        },
    )
    monkeypatch.setattr(_runner, "_system_sonames", lambda: {"libc.so.6"})
    monkeypatch.delenv("LD_LIBRARY_PATH", raising=False)
    return bin_dir, coin


def test_build_ld_library_path_exports_transitive_dependency_dir(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """libgtopt_solver_cbc -> libCbc (RUNPATH) -> libClp (no RUNPATH).

    The plugin's RUNPATH does not serve libCbc's own NEEDED: since the
    RUNPATHs are no longer exported (#1114), libClp's directory must be.
    """
    bin_dir, coin = _cbc_layout(monkeypatch, tmp_path)
    _lib(coin / "libCoinUtils.so.3")
    parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert parts.count(str(coin.resolve())) == 1


def test_build_ld_library_path_skips_loader_cache_dependency(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    bin_dir, coin = _cbc_layout(monkeypatch, tmp_path)
    monkeypatch.setattr(
        _runner,
        "_system_sonames",
        lambda: {"libc.so.6", "libClp.so.1", "libCoinUtils.so.3"},
    )
    parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert str(coin.resolve()) not in parts


def test_build_ld_library_path_reports_missing_transitive_dependency(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    caplog: pytest.LogCaptureFixture,
) -> None:
    bin_dir, coin = _cbc_layout(monkeypatch, tmp_path, with_clp=False)
    with caplog.at_level("WARNING", logger=_runner.log.name):
        parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert str(coin.resolve()) not in parts
    assert "libClp.so.1 (needed by libCbc.so.3) not found" in caplog.text


def test_build_ld_library_path_transitive_dir_never_shadows(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    caplog: pytest.LogCaptureFixture,
) -> None:
    """A dependency dir holding another plugin's soname stays out (#1114)."""
    bin_dir, coin = _cbc_layout(monkeypatch, tmp_path)
    _lib(coin / "libCoinUtils.so.3")
    _lib(coin / "libhighs.so.1")  # stale copy next to libClp
    highs = tmp_path / "highs" / "lib"
    _lib(highs / "libhighs.so.1")
    _lib(bin_dir / "plugins" / "libgtopt_solver_highs.so")
    table = {
        "libgtopt_solver_cbc.so": (["libCbc.so.3"], [str(coin)]),
        "libCbc.so.3": (["libClp.so.1"], []),
        "libgtopt_solver_highs.so": (["libhighs.so.1"], [str(highs)]),
    }
    _fake_elf(monkeypatch, table)
    with caplog.at_level("WARNING", logger=_runner.log.name):
        parts = _build_ld_library_path(str(bin_dir / "gtopt")).split(":")
    assert str(coin.resolve()) not in parts
    assert "would shadow another plugin's RUNPATH" in caplog.text


def test_readelf_dynamic_timeout(fake_sp: _FakeSubprocess, tmp_path: Path) -> None:
    import subprocess  # pylint: disable=import-outside-toplevel

    fake_sp.TimeoutExpired = subprocess.TimeoutExpired  # type: ignore[attr-defined]

    def _hang(cmd: list[str]) -> None:
        raise subprocess.TimeoutExpired(cmd, _runner.READELF_TIMEOUT_S)

    fake_sp.on_run = _hang
    assert _readelf_dynamic(tmp_path / "x.so") == ([], [])
    assert fake_sp.calls[-1][1]["timeout"] == _runner.READELF_TIMEOUT_S


# ---------------------------------------------------------------------------
# Case JSON / log-dir resolution
# ---------------------------------------------------------------------------


def test_find_case_json_variants(tmp_path: Path) -> None:
    txt = tmp_path / "a.txt"
    txt.write_text("", encoding="utf-8")
    assert _find_case_json(txt) is None
    assert _find_case_json(tmp_path / "missing") is None
    js = tmp_path / "plan.json"
    js.write_text("{}", encoding="utf-8")
    assert _find_case_json(js) == js
    assert _find_case_json(tmp_path) == js
    empty = tmp_path / "empty"
    empty.mkdir()
    assert _find_case_json(empty) is None


def test_resolve_log_dir_candidates_bad_json_and_file_input(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.chdir(tmp_path)
    case = tmp_path / "c"
    case.mkdir()
    bad = case / "c.json"
    bad.write_text("{oops", encoding="utf-8")
    cands = _resolve_log_dir_candidates(bad)
    assert cands[0] == (case / "output" / "logs").resolve()
    assert (tmp_path / "results" / "logs").resolve() in cands
    assert _resolve_log_dir(bad) == cands[0]


def test_resolve_log_dir_candidates_skips_uncreatable(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.chdir(tmp_path)
    case = tmp_path / "c"
    case.mkdir()
    (case / "c.json").write_text(
        json.dumps({"options": {"log_directory": "blocker/logs"}}), encoding="utf-8"
    )
    (case / "blocker").write_text("file, not dir", encoding="utf-8")
    cands = _resolve_log_dir_candidates(case)
    assert (case / "blocker" / "logs").resolve() not in cands
    assert cands  # the remaining fallbacks survive


def test_resolve_log_dir_candidates_resolve_error(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.chdir(tmp_path)

    def _boom(self: Path, strict: bool = False) -> Path:
        raise RuntimeError(f"loop {self} {strict}")

    monkeypatch.setattr(Path, "resolve", _boom)
    assert not _resolve_log_dir_candidates(tmp_path)
    monkeypatch.undo()


def test_resolve_log_dir_none_when_no_candidates(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setattr(_runner, "_resolve_log_dir_candidates", lambda _c, _o=None: [])
    assert _resolve_log_dir(tmp_path) is None


# ---------------------------------------------------------------------------
# Snapshot / wait / tail
# ---------------------------------------------------------------------------


class _BadDir:
    """Path-like whose glob raises OSError."""

    def glob(self, _pat: str) -> Any:
        raise OSError("gone")


def test_snapshot_gtopt_logs(tmp_path: Path) -> None:
    (tmp_path / "gtopt_1.log").write_text("", encoding="utf-8")
    (tmp_path / "other.log").write_text("", encoding="utf-8")
    assert _snapshot_gtopt_logs(tmp_path) == {tmp_path / "gtopt_1.log"}
    assert _snapshot_gtopt_logs(_BadDir()) == set()  # type: ignore[arg-type]


def test_wait_for_new_log_returns_newest(tmp_path: Path) -> None:
    old = tmp_path / "gtopt_1.log"
    old.write_text("", encoding="utf-8")
    new = tmp_path / "gtopt_2.log"
    new.write_text("", encoding="utf-8")
    stop = threading.Event()
    assert _wait_for_new_log(tmp_path, {old}, stop, poll_interval=0.0) == new


def test_wait_for_new_log_stops(monkeypatch: pytest.MonkeyPatch) -> None:
    stop = threading.Event()
    monkeypatch.setattr(_runner.time, "sleep", lambda _s: stop.set())
    assert _wait_for_new_log(_BadDir(), set(), stop) is None  # type: ignore[arg-type]
    stop.clear()
    assert (
        _wait_for_new_log_multi([_BadDir()], {}, stop) is None  # type: ignore[list-item]
    )


def test_tail_log_to_reads_and_drains(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    log = tmp_path / "gtopt_1.log"
    log.write_text("a\nb\n", encoding="utf-8")
    stop = threading.Event()
    lines: list[str] = []

    def _sleep(_s: float) -> None:
        # Writer appends a late line, then signals stop -> drained.
        with open(log, "a", encoding="utf-8") as fh:
            fh.write("late\n")
        stop.set()

    monkeypatch.setattr(_runner.time, "sleep", _sleep)
    _tail_log_to(log, lines.append, stop)
    assert lines == ["a\n", "b\n", "late\n"]


def test_tail_log_to_missing_file(tmp_path: Path) -> None:
    lines: list[str] = []
    _tail_log_to(tmp_path / "missing.log", lines.append, threading.Event())
    assert not lines


def test_watch_and_tail_variants(tmp_path: Path) -> None:
    stop = threading.Event()
    stop.set()
    lines: list[str] = []
    # Stop already set -> nothing waited for, nothing tailed.
    _watch_and_tail(tmp_path, set(), lines.append, stop)
    _watch_and_tail_multi([tmp_path], {}, lines.append, stop)
    assert not lines

    log = tmp_path / "gtopt_5.log"
    log.write_text("x\n", encoding="utf-8")
    go = threading.Event()
    calls = {"n": 0}

    def _consume(line: str) -> None:
        lines.append(line)
        calls["n"] += 1
        go.set()

    # Tail a fresh file, then exit once stop is set after the first line.
    t = threading.Thread(
        target=_watch_and_tail, args=(tmp_path, set(), _consume, go), daemon=True
    )
    go.clear()
    t.start()
    t.join(timeout=10)
    assert lines == ["x\n"]

    lines.clear()
    go.clear()
    t = threading.Thread(
        target=_watch_and_tail_multi,
        args=([tmp_path], {tmp_path: set()}, _consume, go),
        daemon=True,
    )
    t.start()
    t.join(timeout=10)
    assert lines == ["x\n"]


# ---------------------------------------------------------------------------
# _run_batch
# ---------------------------------------------------------------------------


class _Recorder(io.StringIO):
    """stdout replacement that records writes (thread-safe enough here)."""


def _fake_gtopt(tmp_path: Path, body: str) -> str:
    """Write an executable stand-in for gtopt running *body* (sh)."""
    script = tmp_path / "fake_gtopt"
    script.write_text("#!/bin/sh\n" + body + "\n", encoding="utf-8")
    script.chmod(0o755)
    return str(script)


def test_run_batch_tails_new_log(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.chdir(tmp_path)
    case = tmp_path / "case"
    case.mkdir()
    out = _Recorder()
    err = _Recorder()
    monkeypatch.setattr(_runner.sys, "stdout", out)
    monkeypatch.setattr(_runner.sys, "stderr", err)
    logs = case / "output" / "logs"
    gtopt = _fake_gtopt(
        tmp_path,
        f"sleep 0.3; echo 'solving...' > {logs}/gtopt_1.log; sleep 0.3;"
        " echo 'gtopt: [error] boom' >&2; exit 3",
    )
    rc = _run_batch([gtopt, str(case)], {}, case, case / "output")
    assert rc == 3
    assert "solving...\n" in out.getvalue()
    text = err.getvalue()
    assert "gtopt: [error] boom" in text  # echoed live
    assert "run_gtopt: [XX] Failed" in text
    assert "gtopt exit code 3" in text
    assert "Solver stdout/stderr:" in text
    assert f"gtopt log: {logs.resolve()}/gtopt_1.log" in text
    captured = sorted(logs.glob("run_gtopt_stderr_*.log"))
    assert captured and "boom" in captured[0].read_text(encoding="utf-8")


def test_run_batch_without_log_dirs(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setattr(_runner, "_resolve_log_dir_candidates", lambda _c, _o=None: [])
    err = _Recorder()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    gtopt = _fake_gtopt(tmp_path, "exit 0")
    assert _run_batch([gtopt], {"A": "1"}, tmp_path) == 0
    assert err.getvalue().startswith("run_gtopt: [??] Finished")


def test_run_batch_signal_maps_to_shell_code(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setattr(_runner, "_resolve_log_dir_candidates", lambda _c, _o=None: [])
    err = _Recorder()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    gtopt = _fake_gtopt(tmp_path, "kill -ABRT $$")
    assert _run_batch([gtopt], {}, tmp_path) == 128 + signal.SIGABRT
    assert "killed by SIGABRT" in err.getvalue()
    assert "printed nothing" in err.getvalue()


# ---------------------------------------------------------------------------
# _run_interactive
# ---------------------------------------------------------------------------


class _FakeDisplay:
    instances: list[_FakeDisplay] = []

    def __init__(self, **kwargs: Any) -> None:
        self.kwargs = kwargs
        self.quit_requested = threading.Event()
        self.lines: list[str] = []
        self.events: list[Any] = []
        _FakeDisplay.instances.append(self)

    def add_log_line(self, line: str) -> None:
        self.lines.append(line)

    def start(self) -> None:
        self.events.append("start")

    def stop(self) -> None:
        self.events.append("stop")

    def set_log_path(self, path: Path) -> None:
        self.events.append(("log_path", path))

    def request_stop(self) -> bool:
        self.events.append("request_stop")
        return True

    def set_shutdown_state(self, msg: str) -> None:
        self.events.append(("shutdown", msg))

    def pause(self) -> None:
        self.events.append("pause")

    def resume(self) -> None:
        self.events.append("resume")

    def print_final(self, rc: Any) -> None:
        self.events.append(("final", rc))


@pytest.fixture(name="fake_display")
def _fake_display(monkeypatch: pytest.MonkeyPatch) -> type[_FakeDisplay]:
    _FakeDisplay.instances.clear()
    monkeypatch.setattr(_tui, "SolverDisplay", _FakeDisplay)
    monkeypatch.setattr(_runner.time, "sleep", lambda _s: None)
    return _FakeDisplay


def test_run_interactive_normal_exit(
    fake_display: type[_FakeDisplay],
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
) -> None:
    monkeypatch.chdir(tmp_path)
    case = tmp_path / "mycase"
    case.mkdir()
    logs = case / "output" / "logs"
    gtopt = _fake_gtopt(
        tmp_path,
        f"echo hello-from-gtopt; sleep 0.3; echo '[info] solved' > {logs}/gtopt_1.log;"
        " sleep 0.3; exit 0",
    )
    rc = _run_interactive([gtopt, str(case), "--solver", "highs"], {}, case)
    assert rc == 0
    disp = fake_display.instances[-1]
    assert disp.kwargs["case_name"] == "mycase"
    assert disp.kwargs["solver_hint"] == "highs"
    assert disp.events[:2] == ["start", ("log_path", (logs / "gtopt_1.log").resolve())]
    assert disp.events[2] == "stop"
    final = disp.events[3][1]
    assert final.returncode == 0
    assert final.tail == ["hello-from-gtopt"]
    assert "hello-from-gtopt" in disp.lines  # shown live in the log panel
    assert "[info] solved\n" in disp.lines  # tailed from gtopt_N.log
    assert final.log_path == (logs / "gtopt_1.log").resolve()


def test_run_interactive_failure_carries_errors(
    fake_display: type[_FakeDisplay],
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
) -> None:
    monkeypatch.chdir(tmp_path)
    case = tmp_path / "ieee9"
    case.mkdir()
    out = tmp_path / "out"
    gtopt = _fake_gtopt(
        tmp_path,
        "echo \"gtopt: [critical] Directory 'ieee9' given but neither exist\" >&2;"
        " exit 3",
    )
    rc = _run_interactive([gtopt, str(case)], {}, case, out)
    assert rc == 3
    final = fake_display.instances[-1].events[-1][1]
    assert final.returncode == 3
    assert final.errors == [
        "gtopt: [critical] Directory 'ieee9' given but neither exist"
    ]
    assert final.capture_path is not None
    assert final.capture_path.parent == out / "logs"
    assert final.output_dir == out


def test_run_interactive_quit_terminates(
    fake_display: type[_FakeDisplay],
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
) -> None:
    monkeypatch.setattr(_runner, "_resolve_log_dir_candidates", lambda _c, _o=None: [])
    plan = tmp_path / "plan.json"
    plan.write_text("{}", encoding="utf-8")
    gtopt = _fake_gtopt(tmp_path, "exec sleep 30")

    def _start(self: _FakeDisplay) -> None:
        self.events.append("start")
        self.quit_requested.set()

    monkeypatch.setattr(_FakeDisplay, "start", _start)
    rc = _run_interactive([gtopt, str(plan), "--solver"], {}, plan)
    assert rc == 128 + signal.SIGTERM
    disp = fake_display.instances[-1]
    assert disp.kwargs["case_name"] == "plan"
    assert disp.kwargs["solver_hint"] == ""
    # q is one stop request: a single (graceful) SIGTERM, never a kill.
    assert disp.events[-1][1].forced is None
    assert disp.events[-1][1].stop_requested is True
    assert not disp.quit_requested.is_set()
    assert any(e[0] == "shutdown" for e in disp.events if isinstance(e, tuple))


# ---------------------------------------------------------------------------
# run_gtopt dispatcher
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("interactive", [True, False])
def test_run_gtopt_dispatch(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path, interactive: bool
) -> None:
    seen: dict[str, Any] = {}

    def _runner_fn(name: str):
        def _fn(
            cmd: list[str],
            env: dict[str, str],
            case: Path,
            out: Path | None,
            *_rest: Any,
        ) -> int:
            seen.update(name=name, cmd=cmd, env=env, case=case, out=out)
            return 9

        return _fn

    monkeypatch.setattr(_tui, "is_interactive", lambda: interactive)
    monkeypatch.setattr(_runner, "_run_interactive", _runner_fn("interactive"))
    monkeypatch.setattr(_runner, "_run_batch", _runner_fn("batch"))
    monkeypatch.setattr(_runner, "_build_ld_library_path", lambda _b: "/lib")
    monkeypatch.delenv("MALLOC_CONF", raising=False)
    assert run_gtopt("gtopt", tmp_path, extra_args=["-v"]) == 9
    assert seen["name"] == ("interactive" if interactive else "batch")
    assert seen["cmd"] == ["gtopt", str(tmp_path), "-v"]
    assert seen["env"]["LD_LIBRARY_PATH"] == "/lib"
    assert seen["env"]["MALLOC_CONF"] == "background_thread:true"


# ---------------------------------------------------------------------------
# run_check_lp / check_solution edge cases
# ---------------------------------------------------------------------------


def test_run_check_lp_invokes_checker(
    fake_sp: _FakeSubprocess,
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    monkeypatch.setattr(_runner, "find_gtopt_tool", lambda _n: "/bin/gtopt_check_lp")
    fake_sp.stdout = "row 1 infeasible\n"
    fake_sp.stderr = "warn\n"
    lps = [tmp_path / "error_1.lp", tmp_path / "error_2.lp"]
    run_check_lp(lps)
    out = capsys.readouterr().out
    assert "Analysing first error LP: error_1.lp" in out
    assert "  row 1 infeasible" in out
    assert "  warn" in out
    assert "(and 1 more)" in out
    assert fake_sp.calls[0][0][-3:] == ["--quiet", "--no-ai", "--no-neos"]


def test_check_solution_parquet_and_errors(tmp_path: Path) -> None:
    import pyarrow as pa  # pylint: disable=import-outside-toplevel
    import pyarrow.parquet as pq  # pylint: disable=import-outside-toplevel

    pq.write_table(
        pa.table({"status": [0], "obj_value": [5.0], "scale_objective": [1.0]}),
        tmp_path / "solution.parquet",
    )
    sol = check_solution(tmp_path)
    assert sol["status"] == 0
    assert sol["objective"] == pytest.approx(5.0)

    empty = tmp_path / "e"
    empty.mkdir()
    pq.write_table(
        pa.table({"status": pa.array([], pa.int64())}), empty / "solution.parquet"
    )
    assert not check_solution(empty)

    noobj = tmp_path / "n"
    noobj.mkdir()
    (noobj / "solution.csv").write_text("status\n0\n", encoding="utf-8")
    assert check_solution(noobj) == {"status": 0}


def test_check_solution_corrupt_parquet(tmp_path: Path) -> None:
    (tmp_path / "solution.parquet").write_bytes(b"not a parquet file")
    assert not check_solution(tmp_path)


def test_read_result_table_corrupt_parquet(tmp_path: Path) -> None:
    from run_gtopt._runner import _read_result_table  # pylint: disable=import-outside-toplevel

    (tmp_path / "x.parquet").write_bytes(b"garbage")
    assert _read_result_table(tmp_path, "x") is None


def test_resolve_log_dir_candidates_dedupes_cwd(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.chdir(tmp_path)
    cands = _resolve_log_dir_candidates(tmp_path)
    assert cands == [
        (tmp_path / "output" / "logs").resolve(),
        (tmp_path / "results" / "logs").resolve(),
    ]


def test_tail_log_to_drains_after_stop(tmp_path: Path) -> None:
    log = tmp_path / "gtopt_1.log"
    log.write_text("first\n", encoding="utf-8")

    class _StopAfterWrite:
        """is_set() appends a final line then reports stop (race window)."""

        def is_set(self) -> bool:
            with open(log, "a", encoding="utf-8") as fh:
                fh.write("final\n")
            return True

    lines: list[str] = []
    _tail_log_to(log, lines.append, _StopAfterWrite())  # type: ignore[arg-type]
    assert lines == ["first\n", "final\n"]


def test_run_batch_reports_converged_outcome(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    """The batch banner is driven by this run's solver_status.json."""
    monkeypatch.chdir(tmp_path)
    case = tmp_path / "case"
    case.mkdir()
    out_dir = case / "output"
    out_dir.mkdir()
    stale = out_dir / "solver_status.json"
    stale.write_text('{"status": "converged"}', encoding="utf-8")
    import os  # noqa: PLC0415

    os.utime(stale, (1.0, 1.0))  # older than the run -> ignored
    err = _Recorder()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    monkeypatch.setattr(_runner.sys, "stdout", _Recorder())
    gtopt = _fake_gtopt(tmp_path, "exit 0")
    assert _run_batch([gtopt], {}, case, out_dir) == 0
    assert "[??] Finished" in err.getvalue()

    err.truncate(0)
    gtopt = _fake_gtopt(
        tmp_path,
        'echo \'{"status": "converged", "iteration": 3, "gap": 0.0}\''
        f" > {out_dir}/solver_status.json",
    )
    assert _run_batch([gtopt], {}, case, out_dir) == 0
    assert "run_gtopt: [OK] Converged" in err.getvalue()
    assert "iteration 3, gap 0%" in err.getvalue()
