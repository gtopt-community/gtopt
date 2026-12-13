# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`gtopt_shared.gtopt_binary` (closed by default, #798)."""

from __future__ import annotations

import logging
import sys
from pathlib import Path

import pytest

from gtopt_shared import gtopt_binary
from gtopt_shared.gtopt_binary import (
    ALLOW_PATH_ENV,
    BINDIR_MARKER,
    _standard_build_paths,
    find_gtopt_binary,
    find_gtopt_tool,
    find_plexos2gtopt,
    find_plp2gtopt,
    interpreter_bin_dirs,
    marker_bin_dir,
    not_found_hint,
    path_lookup_allowed,
    require_gtopt_binary,
    resolve_gtopt_arg,
)


def _exe(path: Path, mode: int = 0o755) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("#!/bin/sh\n", encoding="utf-8")
    path.chmod(mode)
    return path


@pytest.fixture(name="closed")
def fixture_closed(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> Path:
    """No GTOPT_BIN, no opt-in, an empty venv prefix, no build tree.

    ``shutil.which`` finds a gtopt / tool on PATH, which must be ignored.
    """
    monkeypatch.delenv("GTOPT_BIN", raising=False)
    monkeypatch.delenv(ALLOW_PATH_ENV, raising=False)
    prefix = tmp_path / "venv"
    prefix.mkdir()
    monkeypatch.setattr(sys, "prefix", str(prefix))
    monkeypatch.setattr(gtopt_binary, "_standard_build_paths", list)
    monkeypatch.setattr(gtopt_binary, "interpreter_bin_dirs", list)
    monkeypatch.setattr(gtopt_binary.shutil, "which", lambda n: f"/on/path/{n}")
    return prefix


def test_standard_build_paths_are_the_checkout_build_tree() -> None:
    paths = _standard_build_paths()
    repo = Path(gtopt_binary.__file__).resolve().parent.parent.parent
    # These tests run from a checkout: the build tree is searched.
    assert (repo / "include" / "gtopt").is_dir()
    assert len(paths) == 2
    assert paths[0] == repo / "build" / "standalone" / "gtopt"
    assert paths[1].parts[-2:] == ("standalone", "gtopt")
    # The downloaded CI artifact is never searched implicitly.
    assert gtopt_binary.ci_bin_dir() / "gtopt" not in paths


def test_standard_build_paths_empty_when_installed(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setattr(gtopt_binary, "_repo_root", lambda: tmp_path)
    assert not _standard_build_paths()


def test_ci_bin_dir_honours_xdg_cache_home(tmp_path: Path) -> None:
    env = {"XDG_CACHE_HOME": str(tmp_path)}
    assert gtopt_binary.ci_bin_dir(env) == tmp_path / "gtopt" / "ci-bin"
    assert gtopt_binary.ci_bin_dir({}) == Path.home() / ".cache" / "gtopt" / "ci-bin"


def test_env_var_takes_precedence(closed: Path, monkeypatch, tmp_path: Path) -> None:
    del closed
    fake = _exe(tmp_path / "gtopt")
    monkeypatch.setenv("GTOPT_BIN", str(fake))
    assert find_gtopt_binary() == str(fake)


def test_path_is_closed_by_default(closed: Path, monkeypatch) -> None:
    del closed
    monkeypatch.setenv("GTOPT_BIN", "/no/such/gtopt")
    assert find_gtopt_binary() is None
    assert find_plp2gtopt() is None
    assert find_plexos2gtopt() is None
    assert find_gtopt_tool("gtopt_check_lp") is None


@pytest.mark.parametrize("value", ["", "0"])
def test_path_opt_in_off_values(closed: Path, monkeypatch, value: str) -> None:
    del closed
    monkeypatch.setenv(ALLOW_PATH_ENV, value)
    assert not path_lookup_allowed()
    assert find_gtopt_binary() is None


def test_path_opt_in_warns(
    closed: Path, monkeypatch, caplog: pytest.LogCaptureFixture
) -> None:
    del closed
    monkeypatch.setenv(ALLOW_PATH_ENV, "1")
    assert path_lookup_allowed()
    with caplog.at_level(logging.WARNING, logger=gtopt_binary.__name__):
        assert find_gtopt_binary() == "/on/path/gtopt"
        assert find_plp2gtopt() == "/on/path/plp2gtopt"
    assert caplog.text.count(ALLOW_PATH_ENV) == 2


def test_path_opt_in_nothing_on_path(closed: Path, monkeypatch) -> None:
    del closed
    monkeypatch.setenv(ALLOW_PATH_ENV, "1")
    monkeypatch.setattr(gtopt_binary.shutil, "which", lambda _n: None)
    assert find_gtopt_binary() is None


def test_install_marker_bindir(closed: Path, tmp_path: Path) -> None:
    bindir = tmp_path / "prefix" / "bin"
    gtopt = _exe(bindir / "gtopt")
    plp = _exe(bindir / "plp2gtopt")
    (closed / BINDIR_MARKER).write_text(f"{bindir}\n", encoding="utf-8")
    assert marker_bin_dir() == bindir
    assert find_gtopt_binary() == str(gtopt)
    assert find_plp2gtopt() == str(plp)


def test_gtopt_home_is_not_a_search_path(
    closed: Path, monkeypatch, tmp_path: Path
) -> None:
    """GTOPT_HOME (exported by install.sh's env scripts) opens nothing.

    It names the install for people and scripts; the tools still find
    gtopt only through the install they belong to (#798).
    """
    del closed
    home = tmp_path / "opt" / "gtopt"
    _exe(home / "bin" / "gtopt")
    _exe(home / "bin" / "plp2gtopt")
    monkeypatch.setenv("GTOPT_HOME", str(home))
    assert find_gtopt_binary() is None
    assert find_plp2gtopt() is None
    assert find_gtopt_tool("gtopt_check_lp") is None


def test_install_marker_self_contained_layout(closed: Path, tmp_path: Path) -> None:
    """install.sh default: venv in GTOPT_HOME/share/gtopt/venv, marker -> GTOPT_HOME/bin."""
    home = tmp_path / "opt" / "gtopt"
    gtopt = _exe(home / "bin" / "gtopt")
    tool = _exe(home / "bin" / "gtopt_check_lp")
    (closed / BINDIR_MARKER).write_text(f"{home / 'bin'}\n", encoding="utf-8")
    assert find_gtopt_binary() == str(gtopt)
    assert find_gtopt_tool("gtopt_check_lp") == str(tool)


def test_install_marker_empty_or_missing(closed: Path) -> None:
    assert marker_bin_dir() is None
    (closed / BINDIR_MARKER).write_text("  \n", encoding="utf-8")
    assert marker_bin_dir() is None


def test_marker_wins_over_build_tree(closed: Path, monkeypatch, tmp_path) -> None:
    bindir = tmp_path / "prefix" / "bin"
    gtopt = _exe(bindir / "gtopt")
    build = _exe(tmp_path / "build" / "gtopt")
    (closed / BINDIR_MARKER).write_text(str(bindir), encoding="utf-8")
    monkeypatch.setattr(gtopt_binary, "_standard_build_paths", lambda: [build])
    assert find_gtopt_binary() == str(gtopt)


def test_build_dir_fallback_skips_missing_and_non_executable(
    closed: Path, monkeypatch, tmp_path: Path
) -> None:
    del closed
    not_exec = _exe(tmp_path / "a" / "gtopt", mode=0o644)
    exe = _exe(tmp_path / "b" / "gtopt")
    monkeypatch.setattr(
        gtopt_binary,
        "_standard_build_paths",
        lambda: [tmp_path / "missing", not_exec, exe],
    )
    assert find_gtopt_binary() == str(exe)


def test_interpreter_bin_dir_last(closed: Path, monkeypatch, tmp_path) -> None:
    del closed
    venv_bin = tmp_path / "venv" / "bin"
    exe = _exe(venv_bin / "gtopt")
    tool = _exe(venv_bin / "gtopt_check_json")
    monkeypatch.setattr(gtopt_binary, "interpreter_bin_dirs", lambda: [venv_bin])
    assert find_gtopt_binary() == str(exe)
    assert find_gtopt_tool("gtopt_check_json") == str(tool)


def test_interpreter_bin_dirs_venv(monkeypatch, tmp_path: Path) -> None:
    venv = tmp_path / "venv"
    monkeypatch.setattr(sys, "prefix", str(venv))
    monkeypatch.setattr(sys, "base_prefix", str(tmp_path / "base"))
    monkeypatch.setattr(sys, "executable", str(venv / "bin" / "python3"))
    dirs = interpreter_bin_dirs()
    assert dirs[0] == venv / "bin"
    assert len(dirs) == len(set(dirs))


def test_interpreter_bin_dirs_checkout_with_system_python(
    monkeypatch, tmp_path: Path
) -> None:
    """A checkout on PYTHONPATH with the system Python: no scripts dir.

    ``/usr/local/bin/gtopt`` is not part of a checkout run.
    """
    monkeypatch.setattr(sys, "base_prefix", sys.prefix)
    monkeypatch.setattr(
        gtopt_binary.sysconfig,
        "get_path",
        lambda name, *_a: str(tmp_path / name),
    )
    monkeypatch.setattr(
        gtopt_binary.site, "getusersitepackages", lambda: str(tmp_path / "user")
    )
    assert not interpreter_bin_dirs()


def test_interpreter_bin_dirs_installed_in_site(monkeypatch, tmp_path: Path) -> None:
    del tmp_path
    here = Path(gtopt_binary.__file__).resolve().parent.parent
    monkeypatch.setattr(sys, "base_prefix", sys.prefix)
    paths = {"purelib": str(here), "platlib": str(here), "scripts": "/sys/bin"}
    monkeypatch.setattr(
        gtopt_binary.sysconfig,
        "get_path",
        lambda name, *scheme: "/user/bin" if scheme else paths[name],
    )
    monkeypatch.setattr(gtopt_binary.site, "getusersitepackages", lambda: str(here))
    assert interpreter_bin_dirs() == [Path("/sys/bin"), Path("/user/bin")]


def test_resolve_gtopt_arg(closed: Path, monkeypatch, tmp_path: Path) -> None:
    del closed
    assert resolve_gtopt_arg("/opt/x/gtopt") == "/opt/x/gtopt"
    assert resolve_gtopt_arg(Path("/opt/y/gtopt")) == "/opt/y/gtopt"
    # The bare name meant "search PATH": now it resolves like no value.
    assert resolve_gtopt_arg("gtopt") is None
    assert resolve_gtopt_arg(None) is None
    exe = _exe(tmp_path / "gtopt")
    monkeypatch.setenv("GTOPT_BIN", str(exe))
    assert resolve_gtopt_arg("gtopt") == str(exe)
    assert resolve_gtopt_arg("") == str(exe)


def test_require_gtopt_binary(closed: Path) -> None:
    del closed
    assert require_gtopt_binary("/opt/x/gtopt") == "/opt/x/gtopt"
    with pytest.raises(SystemExit, match="GTOPT_ALLOW_PATH_TOOLS"):
        require_gtopt_binary(None)


def test_not_found_hint() -> None:
    assert "GTOPT_BIN" in not_found_hint()
    assert ALLOW_PATH_ENV in not_found_hint()
    hint = not_found_hint("plp2gtopt")
    assert "plp2gtopt not found in this gtopt install" in hint
    assert ALLOW_PATH_ENV in hint
