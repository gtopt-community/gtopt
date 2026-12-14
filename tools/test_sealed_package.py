# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/sealed_package.py (policy of the sealed gtopt package)."""

from __future__ import annotations

import importlib.util
import io
import json
import sys
from pathlib import Path

import pytest

_PATH = Path(__file__).resolve().parent / "sealed_package.py"
_SPEC = importlib.util.spec_from_file_location("sealed_package", _PATH)
assert _SPEC is not None and _SPEC.loader is not None
sp = importlib.util.module_from_spec(_SPEC)
sys.modules["sealed_package"] = sp
_SPEC.loader.exec_module(sp)

LDD_HIGHS = """\
\tlinux-vdso.so.1 (0x00007ffd1c3f2000)
\tlibhighs.so.1 => /opt/highs/lib/libhighs.so.1 (0x00007f0a1c000000)
\tlibstdc++.so.6 => /lib/x86_64-linux-gnu/libstdc++.so.6 (0x00007f0a1b800000)
\tlibm.so.6 => /lib/x86_64-linux-gnu/libm.so.6 (0x00007f0a1b700000)
\tlibgcc_s.so.1 => /lib/x86_64-linux-gnu/libgcc_s.so.1 (0x00007f0a1b600000)
\tlibc.so.6 => /lib/x86_64-linux-gnu/libc.so.6 (0x00007f0a1b400000)
\t/lib64/ld-linux-x86-64.so.2 (0x00007f0a1c400000)
"""
LDD_OSI = """\
\tlibCbc.so.3 => /usr/lib/x86_64-linux-gnu/libCbc.so.3 (0x00007f0a1d000000)
\tlibClp.so.1 => /usr/lib/x86_64-linux-gnu/libClp.so.1 (0x00007f0a1c900000)
\tlibhighs.so.1 => /opt/highs/lib/libhighs.so.1 (0x00007f0a1c000000)
\tlibc.so.6 => /lib/x86_64-linux-gnu/libc.so.6 (0x00007f0a1b400000)
"""


def _touch(p: Path, text: str = "x") -> Path:
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(text, encoding="utf-8")
    return p


def _tree(tmp_path: Path, plugins: list[str], libs: list[str]) -> Path:
    """A fake installed tree with a manifest listing every file."""
    prefix = tmp_path / "prefix"
    names = ["bin/gtopt"]
    _touch(prefix / "bin" / "gtopt")
    for name in plugins + libs:
        rel = f"lib/gtopt/plugins/{name}"
        _touch(prefix / rel)
        names.append(rel)
    for name in plugins:
        _touch(prefix / "lib" / "gtopt" / "plugins" / f"{name}.build-id", "id")
    manifest = {"subject": [{"name": n, "digest": {"sha256": "0" * 64}} for n in names]}
    _touch(prefix / "share" / "gtopt" / "install-manifest.json", json.dumps(manifest))
    return prefix


@pytest.mark.parametrize("count", [1, 2, 5])
def test_package_picks_up_every_built_plugin(tmp_path: Path, count: int) -> None:
    names = [
        "libgtopt_solver_highs.so",
        "libgtopt_solver_osi.so",
        "libgtopt_solver_cplex.so",
        "libgtopt_nlp_ipopt.so",
        "libgtopt_sparse_lu_klu.so",
    ][:count]
    for n in names:
        _touch(tmp_path / n)
        _touch(tmp_path / f"{n}.build-id")
    _touch(tmp_path / "libhighs.so.1")  # not a plugin
    _touch(tmp_path / "libgtopt_solver_x.txt")  # not a plugin
    found = sp.discover_plugins(tmp_path)
    assert [p.name for p in found] == sorted(names)
    assert {sp.target_of(p) for p in found} == {
        n.removeprefix("lib").removesuffix(".so") for n in names
    }


def test_discover_ignores_symlinks_and_missing_dir(tmp_path: Path) -> None:
    real = _touch(tmp_path / "libgtopt_solver_highs.so")
    (tmp_path / "libgtopt_solver_link.so").symlink_to(real)
    assert [p.name for p in sp.discover_plugins(tmp_path)] == [real.name]
    assert sp.discover_plugins(tmp_path / "missing") == []


def test_backend_of() -> None:
    assert sp.backend_of("libgtopt_solver_highs.so") == "highs"
    assert sp.backend_of("libgtopt_nlp_ipopt.so") == "ipopt"
    assert sp.backend_of("libgtopt_sparse_lu_superlu.so") == "superlu"
    assert sp.backend_of("libother.so") == "other"


def test_dependency_libs_skip_the_runtime() -> None:
    deps = sp.dependency_libs([LDD_HIGHS, LDD_OSI])
    assert deps == [
        ("libCbc.so.3", "/usr/lib/x86_64-linux-gnu/libCbc.so.3"),
        ("libClp.so.1", "/usr/lib/x86_64-linux-gnu/libClp.so.1"),
        ("libhighs.so.1", "/opt/highs/lib/libhighs.so.1"),
    ]


def test_companion_libs_add_highs_extras_and_openblas(tmp_path: Path) -> None:
    lib = tmp_path / "lib"
    _touch(lib / "libhighs.so.1.16.1")
    (lib / "libhighs.so.1").symlink_to("libhighs.so.1.16.1")
    _touch(lib / "libhighs_extras.so")
    _touch(lib / "libopenblas.so.0")
    ldd_extras = (
        f"\tlibopenblas.so.0 => {lib}/libopenblas.so.0 (0x00007f0000000000)\n"
        "\tlibstdc++.so.6 => /usr/lib/libstdc++.so.6 (0x00007f0000000000)\n"
    )
    calls: list[str] = []

    def fake_ldd(path: str) -> str:
        calls.append(path)
        return ldd_extras

    libs = [("libhighs.so.1", str(lib / "libhighs.so.1"))]
    got = sp.companion_libs(libs, fake_ldd)
    assert got == [
        ("libhighs.so.1", str(lib / "libhighs.so.1")),
        ("libhighs_extras.so", str(lib / "libhighs_extras.so")),
        ("libopenblas.so.0", f"{lib}/libopenblas.so.0"),
    ]
    assert calls == [str(lib / "libhighs_extras.so")]


def _fake_hipo_prefix(tmp_path: Path) -> tuple[Path, Path]:
    """A HiGHS lib dir with HiPO, and a symlinked view of its prefix."""
    real = tmp_path / "home" / "user" / "opt" / "highs-1.16.1"
    lib = real / "lib"
    _touch(lib / "libhighs.so.1.16.1")
    (lib / "libhighs.so.1").symlink_to("libhighs.so.1.16.1")
    _touch(lib / "libhighs_extras.so")
    _touch(lib / "libopenblas.so.0.3")
    (lib / "libopenblas.so.0").symlink_to("libopenblas.so.0.3")
    link = tmp_path / "opt"  # ~/opt as a symlink to another directory
    link.symlink_to(real.parent)
    return lib, link / "highs-1.16.1" / "lib"


def test_hipo_stage_libs_through_a_symlinked_prefix(tmp_path: Path) -> None:
    lib, via_link = _fake_hipo_prefix(tmp_path)

    def fake_ldd(path: str) -> str:
        # ldd prints the REAL path, not the symlinked prefix.
        return (
            f"\tlibopenblas.so.0 => {lib}/libopenblas.so.0 (0x00007f0000000000)\n"
            "\tlibstdc++.so.6 => /usr/lib/libstdc++.so.6 (0x00007f0000000000)\n"
        )

    real = lib.resolve()
    want = [
        ("libhighs.so.1", str(real / "libhighs.so.1.16.1")),
        ("libhighs_extras.so", str(real / "libhighs_extras.so")),
        ("libopenblas.so.0", str(real / "libopenblas.so.0.3")),
    ]
    assert sp.hipo_stage_libs(via_link, fake_ldd) == want
    assert sp.hipo_stage_libs(lib, fake_ldd) == want


def test_hipo_stage_libs_ldd_via_symlink_view(tmp_path: Path) -> None:
    lib, via_link = _fake_hipo_prefix(tmp_path)

    def ldd_symlinked(path: str) -> str:  # the other way round
        return f"\tlibopenblas.so.0 => {via_link}/libopenblas.so.0 (0x1)\n"

    got = sp.hipo_stage_libs(lib, ldd_symlinked)
    assert ("libopenblas.so.0", str(lib.resolve() / "libopenblas.so.0.3")) in got


def test_hipo_stage_libs_refuse_missing_extras_or_openblas(tmp_path: Path) -> None:
    lib, via_link = _fake_hipo_prefix(tmp_path)
    with pytest.raises(ValueError, match="links no OpenBLAS"):
        sp.hipo_stage_libs(via_link, lambda _p: "")
    (lib / "libhighs_extras.so").unlink()
    with pytest.raises(ValueError, match="without HiPO"):
        sp.hipo_stage_libs(via_link, lambda _p: "")


def test_companion_libs_symlinked_prefix(tmp_path: Path) -> None:
    lib, via_link = _fake_hipo_prefix(tmp_path)
    libs = [("libhighs.so.1", str(via_link / "libhighs.so.1"))]
    got = dict(
        sp.companion_libs(
            libs, lambda _p: f"\tlibopenblas.so.0 => {lib}/libopenblas.so.0 (0x1)\n"
        )
    )
    assert got["libhighs_extras.so"] == str(lib.resolve() / "libhighs_extras.so")
    assert got["libopenblas.so.0"] == f"{lib}/libopenblas.so.0"


def test_companion_libs_without_extras_unchanged(tmp_path: Path) -> None:
    _touch(tmp_path / "libhighs.so.1")
    libs = [
        ("libClp.so.1", "/usr/lib/libClp.so.1"),
        ("libhighs.so.1", str(tmp_path / "libhighs.so.1")),
    ]

    def no_ldd(path: str) -> str:
        raise AssertionError(path)

    assert sp.companion_libs(libs, no_ldd) == libs


def test_dependency_libs_refuse_unresolved() -> None:
    with pytest.raises(ValueError, match="libcplex2212.so"):
        sp.dependency_libs(["\tlibcplex2212.so => not found\n"])


def test_publish_gate_refuses_proprietary_and_scip() -> None:
    assert not sp.publish_problems(
        ["libgtopt_solver_highs.so", "libgtopt_solver_osi.so"],
        ["libhighs.so.1", "libCbc.so.3"],
    )
    for plugin in ("cplex", "gurobi", "mindopt", "cuopt", "scip"):
        problems = sp.publish_problems([f"libgtopt_solver_{plugin}.so"], [])
        assert problems and plugin in problems[0]
    assert sp.publish_problems([], ["libcplex2212.so"])


def test_publish_check_cli_with_fake_proprietary_plugin(tmp_path: Path) -> None:
    ok = _tree(tmp_path / "ok", ["libgtopt_solver_highs.so"], ["libhighs.so.1"])
    assert sp.main(["publish-check", str(ok)]) == 0
    bad = _tree(
        tmp_path / "bad",
        ["libgtopt_solver_highs.so", "libgtopt_solver_cplex.so"],
        ["libhighs.so.1", "libcplex2212.so"],
    )
    assert sp.main(["publish-check", str(bad)]) == 1


def test_site_tree_with_proprietary_plugin_is_complete(tmp_path: Path) -> None:
    # PUBLISH=OFF (site build): proprietary plugins are packaged; the
    # manifest check still applies.
    site = _tree(
        tmp_path,
        ["libgtopt_solver_cplex.so", "libgtopt_solver_highs.so"],
        ["libcplex2212.so", "libhighs.so.1"],
    )
    assert sp.unlisted_files(site) == []
    assert sp.main(["unlisted", str(site)]) == 0


def test_unlisted_extra_file_fails(tmp_path: Path) -> None:
    prefix = _tree(tmp_path, ["libgtopt_solver_highs.so"], ["libhighs.so.1"])
    _touch(prefix / "lib" / "gtopt" / "plugins" / "libextra.so")
    _touch(prefix / "bin" / "helper")
    (prefix / "lib" / "libalias.so").symlink_to(prefix / "bin" / "gtopt")
    extra = sp.unlisted_files(prefix)
    assert "lib/gtopt/plugins/libextra.so" in extra
    assert "bin/helper" in extra
    assert "lib/libalias.so (symbolic link)" in extra
    assert sp.main(["unlisted", str(prefix)]) == 1


def test_available_solvers_parses_the_block() -> None:
    text = (
        "Available LP solvers:\n  cbc\n  clp\n  highs\n\nPlugin details:\n"
        "  highs: /opt/gtopt/lib/gtopt/plugins/libgtopt_solver_highs.so\n"
    )
    assert sp.available_solvers(text) == ["cbc", "clp", "highs"]
    assert sp.available_solvers("No LP solver plugins found.\n") == []


def test_cli_plugins_targets_solvers(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    _touch(tmp_path / "libgtopt_solver_highs.so")
    assert sp.main(["targets", str(tmp_path)]) == 0
    assert capsys.readouterr().out.split() == ["gtopt_solver_highs"]
    assert sp.main(["plugins", str(tmp_path)]) == 0
    assert capsys.readouterr().out.strip().endswith("libgtopt_solver_highs.so")
    monkeypatch.setattr(sys, "stdin", io.StringIO("Available LP solvers:\n  highs\n"))
    assert sp.main(["solvers"]) == 0
    assert capsys.readouterr().out.split() == ["highs"]


def test_cli_deps(
    capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(sp, "_ldd", lambda path: LDD_HIGHS)
    assert sp.main(["deps", "/x/libgtopt_solver_highs.so"]) == 0
    assert capsys.readouterr().out == "libhighs.so.1\t/opt/highs/lib/libhighs.so.1\n"
    monkeypatch.setattr(sp, "_ldd", lambda path: "\tlibx.so => not found\n")
    assert sp.main(["deps", "/x/libgtopt_solver_x.so"]) == 1


LU_LISTING = """\
Sparse LU backends (ac_check_linear_solver):
  builtin  available  1.0       compiled in
           license: AGPL-3.0-or-later
  eigen    available  3.4.0     compiled in
           license: MPL-2.0
  klu      missing    -         libgtopt_sparse_lu_klu.so not found
           license: LGPL-2.1-or-later
  auto: see docs/planning-options.md (ac_check_linear_solver)
"""


def test_ensure_solver_keeps_an_existing_solver(tmp_path: Path) -> None:
    _touch(tmp_path / "plugins" / "libgtopt_solver_osi.so")
    calls: list[list[str]] = []
    ok, _ = sp.ensure_solver(
        tmp_path, tmp_path / "hp", run=lambda c: calls.append(list(c))
    )
    assert ok and calls == []  # no extra build when a solver exists


def test_ensure_solver_fails_without_solver_and_without_fetch(
    tmp_path: Path,
) -> None:
    # An NLP / LU plugin alone is not an LP solver.
    _touch(tmp_path / "plugins" / "libgtopt_nlp_ipopt.so")
    ok, msg = sp.ensure_solver(tmp_path, tmp_path / "hp", fetch=False)
    assert not ok and "at least one" in msg
    rc = sp.main(
        ["ensure-solver", str(tmp_path), "--highs-prefix", "x", "--no-fetch-highs"]
    )
    assert rc == 1


def test_ensure_solver_builds_pinned_highs_when_missing(tmp_path: Path) -> None:
    calls: list[list[str]] = []

    def fake_run(cmd: list[str]) -> None:
        calls.append(list(cmd))
        if cmd[0] == "ninja":  # the mocked build makes the plugin
            _touch(tmp_path / "plugins" / "libgtopt_solver_highs.so")

    hp = tmp_path / "highs-prefix"
    ok, msg = sp.ensure_solver(tmp_path, hp, run=fake_run)
    assert ok and "pinned HiGHS" in msg
    assert calls[0][1].endswith("build_sealed_deps.sh")
    assert "--highs-only" in calls[0] and str(hp) in calls[0]
    assert calls[1][0] == "cmake"
    assert calls[1][1] == f"-Dhighs_DIR={hp / 'lib' / 'cmake' / 'highs'}"
    assert calls[2] == ["ninja", "-C", str(tmp_path), "gtopt_solver_highs"]
    assert [p.name for p in sp.solver_plugins(tmp_path / "plugins")] == [
        "libgtopt_solver_highs.so"
    ]


def test_ensure_solver_reports_a_failed_or_empty_build(tmp_path: Path) -> None:
    def failing(cmd: list[str]) -> None:
        raise sp.subprocess.CalledProcessError(1, cmd)

    ok, msg = sp.ensure_solver(tmp_path, tmp_path / "hp", run=failing)
    assert not ok and "failed" in msg
    ok, msg = sp.ensure_solver(tmp_path, tmp_path / "hp", run=lambda c: None)
    assert not ok and "no solver plugin appeared" in msg


def test_ensure_solver_passes_offline_highs_source(tmp_path: Path) -> None:
    cmds = sp.highs_bootstrap_commands(tmp_path, tmp_path / "hp", tmp_path / "src")
    assert cmds[0][-2:] == ["--highs-src", str(tmp_path / "src")]


def test_lu_check_requires_builtin_and_expected(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    assert sp.linear_solver_status(LU_LISTING) == {
        "builtin": True,
        "eigen": True,
        "klu": False,
    }
    assert sp.lu_problems(LU_LISTING, ["eigen"]) == []
    assert sp.lu_problems(LU_LISTING, ["klu"]) == [
        "sparse LU backend 'klu' is not available"
    ]
    no_builtin = LU_LISTING.replace("builtin  available", "builtin  missing  ")
    assert sp.lu_problems(no_builtin) == [
        "sparse LU backend 'builtin' is not available"
    ]
    assert sp.lu_problems("") == ["sparse LU backend 'builtin' is not available"]
    monkeypatch.setattr(sys, "stdin", io.StringIO(LU_LISTING))
    assert sp.main(["lu-check", "--expect", "eigen"]) == 0
    monkeypatch.setattr(sys, "stdin", io.StringIO(LU_LISTING))
    assert sp.main(["lu-check", "--expect", "klu"]) == 1
