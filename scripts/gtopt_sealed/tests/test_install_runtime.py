# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the installer, the launcher runtime and gtopt-verify-install.

The installer runs with a fake command runner (no network, no uv): it
lays out a minimal tree -- a fake tool package plus the real
``gtopt_sealed`` and ``gtopt_check_fingerprint._minisign`` modules -- so
the generated launchers really start, verify the tree and run, and the
tamper tests modify a real sealed install.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Sequence

import pytest

from gtopt_sealed import _cli, _install, _runtime
from gtopt_sealed import _manifest as m
from gtopt_sealed.tests.conftest import MiniKey

SCRIPTS = Path(__file__).resolve().parents[2]
FAKE_MAIN = """\
import os, sys
def main():
    print("FAKE OK", sys.flags.isolated, sys.flags.no_site, os.environ.get("GTOPT_BIN", ""))
    return 0
"""
ENTRY_POINTS = """\
[console_scripts]
fake-tool = fakepkg.main:main
gtopt-verify-install = gtopt_sealed._cli:verify_main
"""


class FakeRunner:
    """Stands in for uv / minisign; runs the real compileall."""

    def __init__(self, key: MiniKey | None = None) -> None:
        self.calls: list[list[str]] = []
        self.key = key

    def __call__(self, cmd: Sequence[str], env: dict[str, str] | None = None) -> None:
        cmd = list(cmd)
        self.calls.append(cmd)
        if cmd[1:4] == ["build", "--quiet", "--wheel"]:
            out = Path(cmd[cmd.index("--out-dir") + 1])
            out.mkdir(parents=True, exist_ok=True)
            (out / "gtopt_scripts-1.3.0-py3-none-any.whl").write_bytes(b"wheel")
            assert env is not None and env["SOURCE_DATE_EPOCH"].isdigit()
        elif cmd[1:3] == ["pip", "install"]:
            assert "--require-hashes" in cmd and "--no-deps" in cmd
            assert cmd[cmd.index("--only-binary") + 1] == ":all:"
            lib = Path(cmd[cmd.index("--target") + 1])
            req = Path(cmd[cmd.index("-r") + 1])
            if req.name == "gtopt-scripts.req":
                assert "--hash=sha256:" in req.read_text(encoding="utf-8")
                self._gtopt(lib)
            else:
                (lib / "dep").mkdir(parents=True, exist_ok=True)
                (lib / "dep" / "__init__.py").write_text("V = 1\n")
                (lib / "bin").mkdir(exist_ok=True)
                (lib / "bin" / "unisolated").write_text("#!/usr/bin/python3\n")
        elif "compileall" in cmd:
            subprocess.run(cmd, check=True, capture_output=True)
        elif cmd[1] == "-S":
            target = Path(cmd[cmd.index("-m") + 1])
            assert self.key is not None
            Path(str(target) + ".minisig").write_text(
                self.key.sign(target.read_bytes()), encoding="utf-8"
            )
        else:
            raise AssertionError(cmd)

    @staticmethod
    def _gtopt(lib: Path) -> None:
        dist = lib / "gtopt_scripts-1.3.0.dist-info"
        dist.mkdir(parents=True)
        (dist / "entry_points.txt").write_text(ENTRY_POINTS)
        (lib / "fakepkg").mkdir()
        (lib / "fakepkg" / "__init__.py").write_text("")
        (lib / "fakepkg" / "main.py").write_text(FAKE_MAIN)
        shutil.copytree(
            SCRIPTS / "gtopt_sealed",
            lib / "gtopt_sealed",
            ignore=shutil.ignore_patterns("tests", "__pycache__"),
        )
        (lib / "gtopt_check_fingerprint").mkdir()
        (lib / "gtopt_check_fingerprint" / "__init__.py").write_text("")
        shutil.copy(
            SCRIPTS / "gtopt_check_fingerprint" / "_minisign.py",
            lib / "gtopt_check_fingerprint" / "_minisign.py",
        )


def _opts(tmp: Path, **kw) -> _install.Options:
    lock = tmp / "sealed-lock.txt"
    lock.write_text("dep==1.0 --hash=sha256:" + "1" * 64 + "\n")
    base = {
        "prefix": tmp / "sealed",
        "python": Path(sys.executable),
        "lock": lock,
        "source": SCRIPTS,
        "epoch": 1_700_000_000,
        "minisign": "/bin/sh",
    }
    base.update(kw)
    return _install.Options(**base)


@pytest.fixture
def sealed(tmp_path: Path) -> Path:
    """An unsigned sealed install with a GTOPT_BIN pin."""
    gbin = tmp_path / "gtopt"
    gbin.write_text("#!/bin/sh\n")
    opts = _opts(tmp_path, gtopt_bin=gbin)
    summary = _install.install(opts, FakeRunner())
    assert summary["tools"] == ["fake-tool", "gtopt-verify-install"]
    return opts.prefix


def _launch(prefix: Path, tool: str, *args: str, env: dict[str, str] | None = None):
    base = {k: v for k, v in os.environ.items() if not k.startswith("LD_")}
    base.pop("GTOPT_BIN", None)
    base.update(env or {})
    return subprocess.run(
        [str(prefix / "bin" / tool), *args],
        capture_output=True,
        text=True,
        env=base,
        check=False,
    )


def test_install_layout(sealed: Path) -> None:
    assert not (sealed / "lib" / "bin").exists()
    launcher = (sealed / "bin" / "fake-tool").read_text()
    assert launcher.startswith("#!") and launcher.splitlines()[0].endswith(" -IBS")
    assert "check=False" in (sealed / "bin" / "gtopt-verify-install").read_text()
    assert list((sealed / "lib" / "fakepkg" / "__pycache__").glob("main.*.pyc"))
    cfg = json.loads((sealed / m.STATE_DIR / m.CONFIG_NAME).read_text())
    assert cfg["format"] == _runtime.CONFIG_FORMAT
    assert cfg["python"]["realpath"] == os.path.realpath(sys.executable)
    assert cfg["gtopt_bin"].endswith("/gtopt")
    assert oct((sealed / "bin" / "fake-tool").stat().st_mode & 0o777) == "0o755"
    assert (
        oct((sealed / "lib" / "dep" / "__init__.py").stat().st_mode & 0o777) == "0o644"
    )
    doc = json.loads(m.manifest_path(sealed).read_text())
    assert doc["predicate"]["runDetails"]["metadata"]["finishedOn"] == (
        "2023-11-14T22:13:20Z"
    )
    assert m.verify_tree(sealed).ok


def test_launcher_runs_isolated_and_pins_gtopt_bin(sealed: Path) -> None:
    r = _launch(sealed, "fake-tool", env={"PYTHONPATH": "/nonexistent"})
    assert r.returncode == 0, r.stderr
    assert r.stdout.startswith("FAKE OK 1 1 ") and r.stdout.strip().endswith("/gtopt")


@pytest.mark.parametrize(
    "tamper",
    [
        lambda p: (p / "lib/fakepkg/main.py").write_text(
            FAKE_MAIN.replace("FAKE OK", "EVIL")
        ),
        lambda p: next((p / "lib/fakepkg/__pycache__").glob("main.*.pyc")).write_bytes(
            b"evil"
        ),
        lambda p: (p / "lib/dep/sitecustomize.py").write_text("print('x')\n"),
        lambda p: (p / "lib/fakepkg/main.py").unlink(),
    ],
    ids=["edit-py", "edit-pyc", "add-file", "remove-file"],
)
def test_launcher_refuses_tampered_tree(sealed: Path, tamper) -> None:
    tamper(sealed)
    r = _launch(sealed, "fake-tool")
    assert r.returncode == _runtime.EXIT_REFUSED, (r.returncode, r.stdout, r.stderr)
    assert "REFUSING TO RUN fake-tool" in r.stderr
    assert "EVIL" not in r.stdout and "FAKE OK" not in r.stdout


def test_rewritten_verifier_is_caught_from_outside(sealed: Path) -> None:
    """The in-process check cannot defend against a rewritten verifier.

    That is why the tree must be read-only and the manifest is also checked
    by an independent verifier (``sha256sum -c`` of the sums file, IMA):
    the edit is detected from outside the tree.
    """
    (sealed / "lib/gtopt_sealed/_runtime.py").write_text("raise SystemExit(0)\n")
    r = _launch(sealed, "fake-tool")
    assert "FAKE OK" not in r.stdout
    rep = m.verify_tree(sealed)
    assert any("_runtime.py: modified" in p for p in rep.problems)
    out = subprocess.run(
        ["sha256sum", "-c", "--quiet", f"{m.STATE_DIR}/{m.SUMS_NAME}"],
        cwd=sealed,
        capture_output=True,
        text=True,
        check=False,
    )
    assert out.returncode != 0 and "_runtime.py" in out.stdout


def test_launcher_refuses_loader_injection(sealed: Path) -> None:
    r = _launch(sealed, "fake-tool", env={"LD_AUDIT": "/tmp/x.so"})
    assert r.returncode == _runtime.EXIT_REFUSED
    assert "LD_AUDIT" in r.stderr


def test_launcher_refuses_other_gtopt_bin(sealed: Path) -> None:
    r = _launch(sealed, "fake-tool", env={"GTOPT_BIN": "/usr/bin/true"})
    assert r.returncode == _runtime.EXIT_REFUSED
    assert "pinned" in r.stderr


def test_verify_tool_reports(sealed: Path) -> None:
    r = _launch(sealed, "gtopt-verify-install")
    assert r.returncode == 0, r.stdout + r.stderr
    assert "OK:" in r.stdout and "signature: unverified" in r.stdout
    (sealed / "lib/dep/__init__.py").write_text("V = 2\n")
    r = _launch(sealed, "gtopt-verify-install", "--json")
    assert r.returncode == 1
    rep = json.loads(r.stdout)
    assert not rep["ok"] and any(
        "dep/__init__.py: modified" in p for p in rep["problems"]
    )
    r = _launch(sealed, "gtopt-verify-install", env={"LD_PRELOAD": "x"})
    assert r.returncode == _runtime.EXIT_REFUSED


def test_signed_install_and_verify_cli(
    tmp_path: Path, key: MiniKey, trust: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    keyfile = tmp_path / "release.key"
    keyfile.write_text("secret")
    opts = _opts(tmp_path, sign_key=keyfile, tools=["fake-tool"])
    summary = _install.install(opts, FakeRunner(key))
    assert summary["signed"]
    prefix = opts.prefix
    assert (prefix / m.STATE_DIR / (m.MANIFEST_NAME + m.SIG_SUFFIX)).is_file()
    assert _cli.verify_main(["--prefix", str(prefix), "--trust-dir", str(trust)]) == 0
    assert "signature: verified" in capsys.readouterr().out
    # The signature binds the manifest: a re-sealed tree with an edit fails.
    (prefix / "lib/dep/__init__.py").write_text("V = 3\n")
    os.chmod(prefix / m.STATE_DIR, 0o755)
    m.write_manifest(prefix, {}, "2026-01-01T00:00:00Z")
    (prefix / m.STATE_DIR / (m.MANIFEST_NAME + m.SIG_SUFFIX)).write_text(
        MiniKey().sign(m.manifest_path(prefix).read_bytes())
    )
    os.chmod(prefix / m.STATE_DIR / (m.MANIFEST_NAME + m.SIG_SUFFIX), 0o644)
    assert _cli.verify_main(["--prefix", str(prefix), "--trust-dir", str(trust)]) == 1
    assert "signature: invalid" in capsys.readouterr().out
    # The runtime check refuses it too.
    flags = SimpleNamespace(isolated=1, no_site=1)
    with pytest.raises(_runtime.Refused, match="signature invalid"):
        _runtime.check_install(prefix, {}, flags, sys.executable, trust_dir=trust)


def test_verify_cli_errors(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit):
        _cli.verify_main([])
    assert _cli.verify_main(["--prefix", str(tmp_path)]) == 2
    (tmp_path / m.STATE_DIR).mkdir(parents=True)
    m.manifest_path(tmp_path).write_text("{")
    assert _cli.verify_main(["--prefix", str(tmp_path)]) == 2
    assert "not JSON" in capsys.readouterr().err


def test_check_install_units(sealed: Path, tmp_path: Path) -> None:
    flags = SimpleNamespace(isolated=1, no_site=1)
    env = {"GTOPT_PLUGIN_DIR": "/tmp/planted"}
    cfg = _runtime.check_install(sealed, env, flags, sys.executable)
    assert cfg["_signature"] == "unverified"
    assert "GTOPT_PLUGIN_DIR" not in env  # never handed to gtopt
    with pytest.raises(_runtime.Refused, match="isolated"):
        _runtime.check_install(sealed, {}, SimpleNamespace(isolated=1), sys.executable)
    with pytest.raises(_runtime.Refused, match="is not the recorded"):
        _runtime.check_install(sealed, {}, flags, "/bin/sh")
    # require_signature with no trusted key: refused.
    cfgfile = sealed / m.STATE_DIR / m.CONFIG_NAME
    data = json.loads(cfgfile.read_text())
    data["require_signature"] = True
    cfgfile.write_text(json.dumps(data))
    m.write_manifest(sealed, {}, "2026-01-01T00:00:00Z")
    with pytest.raises(_runtime.Refused, match="unverifiable"):
        _runtime.check_install(sealed, {}, flags, sys.executable, trust_dir=tmp_path)


def test_runtime_helpers(tmp_path: Path) -> None:
    assert _runtime.loader_injection({"LD_PRELOAD": "", "LD_LIBRARY_PATH": "/x"}) == [
        "LD_LIBRARY_PATH is set ('/x'): a sealed install refuses dynamic-loader "
        "injection"
    ]
    assert _runtime.system_trust_dir({}) is None
    assert _runtime.system_trust_dir({"GTOPT_RELEASE_TRUST_DIR": str(tmp_path)}) is None
    assert (
        _runtime.system_trust_dir({"GTOPT_RELEASE_TRUST_DIR": "/nonexistent"}) is None
    )
    assert _runtime.system_trust_dir({"GTOPT_RELEASE_TRUST_DIR": "/"}) == Path("/")
    with pytest.raises(_runtime.Refused, match="unreadable sealed configuration"):
        _runtime.load_config(tmp_path)
    (tmp_path / m.STATE_DIR).mkdir(parents=True)
    (tmp_path / m.STATE_DIR / m.CONFIG_NAME).write_text("[]")
    with pytest.raises(_runtime.Refused, match="not a gtopt-sealed-python-config"):
        _runtime.load_config(tmp_path)
    real = os.path.realpath(sys.executable)
    cfg = {"python": {"realpath": real, "sha256": "0" * 64}}
    assert "changed since the install" in _runtime.interpreter_problem(cfg, real)
    cfg = {"python": {"sha256": "0" * 64, "realpath": ""}}
    assert "unreadable" in _runtime.interpreter_problem(cfg, str(tmp_path / "nope"))
    env: dict[str, str] = {}
    assert _runtime.pin_gtopt_binary({}, env) == "" and not env
    assert _runtime.pin_gtopt_binary({"gtopt_bin": "/bin/sh"}, env) == ""
    assert env["GTOPT_BIN"] == "/bin/sh"
    assert _runtime.resolve("os.path", "join") is os.path.join
    assert _runtime.resolve("os", "path.join") is os.path.join


def test_clear_plugin_dir() -> None:
    env = {"GTOPT_PLUGIN_DIR": "/tmp/planted", "OTHER": "1"}
    assert _runtime.clear_plugin_dir(env) == "/tmp/planted"
    assert "GTOPT_PLUGIN_DIR" not in env and env["OTHER"] == "1"
    assert _runtime.clear_plugin_dir(env) == ""


def test_refuse_lists_and_exits(capsys: pytest.CaptureFixture[str]) -> None:
    why = "\n".join(f"p{i}" for i in range(30))
    with pytest.raises(SystemExit) as exc:
        _runtime.refuse("tool", Path("/opt/x"), why)
    assert exc.value.code == _runtime.EXIT_REFUSED
    err = capsys.readouterr().err
    assert "REFUSING TO RUN tool" in err and "and 5 more" in err


def test_run_in_process(sealed: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sys, "argv", ["fake"])
    real_flags_check = _runtime.interpreter_flags_problem
    # sys.flags cannot be replaced (the import system reads it): accept the
    # test interpreter's flags instead.
    monkeypatch.setattr(_runtime, "interpreter_flags_problem", lambda flags: "")
    monkeypatch.syspath_prepend(str(sealed / "lib"))
    # _runtime.run() pins GTOPT_BIN in os.environ.  setenv first, so the
    # monkeypatch records the variable and restores it (or its absence)
    # afterwards: a bare delenv of an unset variable records nothing, and
    # the fake sealed binary then leaked into later tests of the same
    # xdist worker (plexos2gtopt e2e solve ran it: PermissionError).
    for k in ("LD_PRELOAD", "LD_AUDIT", "LD_LIBRARY_PATH", "GTOPT_BIN"):
        monkeypatch.setenv(k, "")
        monkeypatch.delenv(k)
    with pytest.raises(SystemExit) as exc:
        _runtime.run("fakepkg.main", "main", str(sealed))
    assert exc.value.code == 0
    with pytest.raises(SystemExit) as exc:
        _runtime.run("fakepkg.main", "main", str(sealed), check=False)
    assert exc.value.code == 0
    monkeypatch.setattr(_runtime, "interpreter_flags_problem", real_flags_check)
    with pytest.raises(SystemExit) as exc:
        _runtime.run("fakepkg.main", "main", str(sealed), check=False)
    assert exc.value.code == _runtime.EXIT_REFUSED
    monkeypatch.setattr(_runtime, "CURRENT_PREFIX", None)


def test_installer_errors(tmp_path: Path) -> None:
    opts = _opts(tmp_path)
    opts.prefix.mkdir()
    (opts.prefix / "x").write_text("")
    with pytest.raises(_install.InstallError, match="not empty"):
        _install.install(opts, FakeRunner())
    with pytest.raises(_install.InstallError, match="absolute"):
        _install.check_target(Path("relative/prefix"))
    with pytest.raises(_install.InstallError, match="cannot run the interpreter"):
        _install.python_info(tmp_path / "nopython")
    opts = _opts(tmp_path, prefix=tmp_path / "p2", source=None)
    with pytest.raises(_install.InstallError, match="--wheel FILE or --source"):
        _install.install(opts, FakeRunner())
    main_lock = tmp_path / "main.txt"
    main_lock.write_text("other==1 --hash=sha256:" + "2" * 64 + "\n")
    opts = _opts(tmp_path, prefix=tmp_path / "p3", main_lock=main_lock)
    with pytest.raises(_install.InstallError, match="does not match the main lock"):
        _install.install(opts, FakeRunner())
    opts = _opts(tmp_path, prefix=tmp_path / "p4", tools=["nope"])
    with pytest.raises(_install.InstallError, match="unknown tools"):
        _install.install(opts, FakeRunner())
    opts = _opts(tmp_path, prefix=tmp_path / "p5", sign_key=tmp_path / "k")
    opts.minisign = "no-such-minisign-binary"
    with pytest.raises(_install.InstallError, match="is not installed"):
        _install.install(opts, FakeRunner())


def test_installer_helpers(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    with pytest.raises(_install.InstallError, match="command failed"):
        _install.default_runner(["false"])
    _install.default_runner(["true"])
    with pytest.raises(_install.InstallError, match="no single"):
        _install.console_scripts(tmp_path)
    old = tmp_path / "old"
    old.write_text("#!/bin/sh\necho 3.8\n")
    old.chmod(0o755)
    fake_py = tmp_path / "py"
    fake_py.write_text('#!/bin/sh\necho "[3, 8, 0]"\n')
    fake_py.chmod(0o755)
    with pytest.raises(_install.InstallError, match=">= 3.11"):
        _install.python_info(fake_py)
    monkeypatch.setenv("SOURCE_DATE_EPOCH", "42")
    assert _install.source_date_epoch(_opts(tmp_path, epoch=None)) == 42
    monkeypatch.setenv("SOURCE_DATE_EPOCH", "x")
    assert _install.source_date_epoch(_opts(tmp_path, epoch=None)) > 1_700_000_000
    out = tmp_path / "dist"

    def no_wheel(cmd: Sequence[str], env: dict[str, str] | None = None) -> None:
        out.mkdir(exist_ok=True)

    with pytest.raises(_install.InstallError, match="expected one"):
        _install.build_wheel(SCRIPTS, out, _opts(tmp_path), no_wheel)

    def failing(cmd: Sequence[str], env: dict[str, str] | None = None) -> None:
        raise _install.InstallError("boom")

    _install.compile_bytecode(_opts(tmp_path), tmp_path, failing)  # warns only
    dist = tmp_path / "lib" / "gtopt_scripts-1.dist-info"
    dist.mkdir(parents=True)
    (dist / "entry_points.txt").write_text("[gui_scripts]\nx = a:b\n")
    assert not _install.console_scripts(tmp_path / "lib")


def test_wheelhouse_and_given_wheel(tmp_path: Path) -> None:
    wheel = tmp_path / "gtopt_scripts-1.3.0-py3-none-any.whl"
    wheel.write_bytes(b"prebuilt")
    runner = FakeRunner()
    opts = _opts(tmp_path, wheel=wheel, source=None, wheelhouse=tmp_path / "wh")
    _install.install(opts, runner)
    installs = [c for c in runner.calls if c[1:3] == ["pip", "install"]]
    assert installs and all("--no-index" in c for c in installs)
    assert not [c for c in runner.calls if c[1:2] == ["build"]]


def test_install_refuses_unsealable_tree(tmp_path: Path) -> None:
    class LinkRunner(FakeRunner):
        def __call__(
            self, cmd: Sequence[str], env: dict[str, str] | None = None
        ) -> None:
            super().__call__(cmd, env)
            if "compileall" in cmd:
                os.symlink("/etc/passwd", Path(cmd[-1]) / "link")

    with pytest.raises(_install.InstallError, match="cannot seal"):
        _install.install(_opts(tmp_path), LinkRunner())


def test_install_main(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys) -> None:
    seen: dict[str, _install.Options] = {}

    def fake_install(opts: _install.Options) -> dict[str, object]:
        seen["opts"] = opts
        return {"prefix": str(opts.prefix), "files": 3, "tools": ["a"], "signed": False}

    monkeypatch.setattr(_install, "install", fake_install)
    assert _install.main(["--prefix", str(tmp_path / "p"), "--main-lock", "none"]) == 0
    assert seen["opts"].main_lock is None and seen["opts"].source == SCRIPTS
    assert "UNSIGNED" in capsys.readouterr().out

    def broken(opts: _install.Options) -> dict[str, object]:
        raise _install.InstallError("nope")

    monkeypatch.setattr(_install, "install", broken)
    assert _install.main(["--prefix", str(tmp_path / "p")]) == 1
    assert "nope" in capsys.readouterr().err


def test_verify_cli_in_process(
    sealed: Path, capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    empty = sealed.parent / "notrust"
    empty.mkdir()
    os.chmod(empty, 0o755)
    args = ["--prefix", str(sealed), "--trust-dir", str(empty)]
    assert _cli.verify_main(args) == 0
    (sealed / "lib/dep/__init__.py").write_text("V = 9\n")
    assert _cli.verify_main(args) == 1
    assert "DIFF lib/dep/__init__.py: modified" in capsys.readouterr().out
    assert _cli.verify_main([*args, "--json", "--no-modes"]) == 1
    assert json.loads(capsys.readouterr().out)["signature"] == "unverified"
    # python -m gtopt_sealed is the same command.
    monkeypatch.setattr(sys, "argv", ["gtopt_sealed", *args])
    import runpy  # pylint: disable=import-outside-toplevel

    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_sealed", run_name="__main__")
    assert exc.value.code == 1
