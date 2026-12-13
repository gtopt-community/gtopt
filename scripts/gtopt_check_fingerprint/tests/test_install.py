# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Install manifest: the CMake writer, the verifier, run_gtopt."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_fingerprint import _case, _install
from gtopt_check_fingerprint._cli import main as fp_main
from gtopt_cuts.signing import generate_keypair, sign, write_keypair
from gtopt_shared.case_credential import sums_text
from run_gtopt.main import _verify_binary

_ROOT = Path(__file__).resolve().parents[3]
_WRITER = _ROOT / "cmake_local" / "WriteInstallManifest.cmake"


def _layout(tmp_path: Path) -> Path:
    prefix = tmp_path / "prefix"
    (prefix / "bin").mkdir(parents=True)
    plugins = prefix / "lib" / "gtopt" / "plugins"
    plugins.mkdir(parents=True)
    (prefix / "bin" / "gtopt").write_bytes(b"\x7fELF gtopt")
    (prefix / "bin" / "gtopt").chmod(0o755)
    (plugins / "libgtopt_solver_highs.so").write_bytes(b"\x7fELF highs")
    (plugins / "libgtopt_solver_highs.so.build-id").write_text(
        "0123abcd\n", encoding="utf-8"
    )
    (plugins / "libgtopt_solver_osi.so").write_bytes(b"\x7fELF osi")
    return prefix


def _py_manifest(prefix: Path) -> Path:
    """The manifest WriteInstallManifest.cmake writes, built in Python."""
    rels = ["bin/gtopt"] + sorted(
        str(p.relative_to(prefix))
        for p in (prefix / "lib" / "gtopt" / "plugins").glob("libgtopt_*.so")
    )
    pairs = [(r, hashlib.sha256((prefix / r).read_bytes()).hexdigest()) for r in rels]
    doc = {
        "_type": "https://in-toto.io/Statement/v1",
        "subject": [{"name": n, "digest": {"sha256": s}} for n, s in pairs],
        "predicateType": _install.PREDICATE_TYPE,
        "predicate": {
            "buildDefinition": {
                "buildType": "x#install-v1",
                "externalParameters": {"version": "9.9.9"},
                "internalParameters": {
                    "format": _install.FORMAT,
                    "format_version": 1,
                    "prefix_relpath": "../..",
                    "binary": "bin/gtopt",
                    "sums_file": _install.SUMS_NAME,
                    "build_ids": {},
                },
                "resolvedDependencies": [],
            },
            "runDetails": {"builder": {"id": "x"}, "metadata": {}},
        },
    }
    out = prefix / "share" / "gtopt"
    out.mkdir(parents=True, exist_ok=True)
    (out / _install.MANIFEST_NAME).write_text(json.dumps(doc), encoding="utf-8")
    (out / _install.SUMS_NAME).write_text(sums_text(pairs), encoding="utf-8")
    return out / _install.MANIFEST_NAME


def _no_trust(tmp_path: Path) -> _case.TrustStore:
    return _install.load_release_trust_dir(tmp_path / "no-trust")


def test_verify_install_python_manifest(tmp_path: Path) -> None:
    prefix = _layout(tmp_path)
    manifest = _py_manifest(prefix)
    store = _no_trust(tmp_path)
    for target in (prefix, manifest, prefix / "bin" / "gtopt"):
        r = _install.verify_install(target, store)
        assert r.integrity_ok, r.problems
        assert not r.trusted
        assert r.files_verified == 3
        assert r.version == "9.9.9"
    assert "3 file(s) verified, unsigned" in _install.install_verdict(r)
    # The running binary must be the installed one.
    other = tmp_path / "gtopt"
    other.write_bytes(b"\x7fELF gtopt")
    r = _install.verify_install(prefix, store, binary=other)
    assert any("is not the installed" in p for p in r.problems)
    # Tampered plugin; then a missing one.
    plugin = prefix / "lib" / "gtopt" / "plugins" / "libgtopt_solver_osi.so"
    plugin.write_bytes(b"\x7fELF osi patched")
    r = _install.verify_install(prefix, store)
    assert not r.integrity_ok
    assert any("libgtopt_solver_osi.so: SHA-256" in p for p in r.problems)
    plugin.unlink()
    r = _install.verify_install(prefix, store)
    assert any("missing" in p for p in r.problems)


def test_verify_install_self_contained_prefix(tmp_path: Path) -> None:
    """install.sh's extra files in GTOPT_HOME do not upset the verifier.

    The default install puts the env scripts, the Python tools venv
    (share/gtopt/venv), their launchers (bin) and the prefix marker next
    to the manifest-listed files.
    """
    prefix = _layout(tmp_path)
    _py_manifest(prefix)
    for name in ("env", "env.csh", "env.fish", ".gtopt-install"):
        (prefix / name).write_text("# gtopt\n", encoding="utf-8")
    venv_bin = prefix / "share" / "gtopt" / "venv" / "bin"
    venv_bin.mkdir(parents=True)
    (venv_bin / "plp2gtopt").write_text("#!/bin/sh\n", encoding="utf-8")
    (prefix / "bin" / "plp2gtopt").write_text(
        "#!/bin/sh\n# gtopt launcher (install.sh)\n", encoding="utf-8"
    )
    (prefix / "bin" / "gtopt-env").write_text("#!/bin/sh\n", encoding="utf-8")
    r = _install.verify_install(prefix, _no_trust(tmp_path))
    assert r.integrity_ok, r.problems
    assert r.files_verified == 3


def test_verify_install_rejects(tmp_path: Path) -> None:
    prefix = _layout(tmp_path)
    with pytest.raises(_case.CredentialError, match="no install-manifest"):
        _install.verify_install(prefix)
    manifest = _py_manifest(prefix)
    doc = json.loads(manifest.read_text(encoding="utf-8"))
    params = doc["predicate"]["buildDefinition"]["internalParameters"]

    params["format_version"] = 2
    manifest.write_text(json.dumps(doc), encoding="utf-8")
    with pytest.raises(_case.CredentialError, match="unsupported format_version"):
        _install.verify_install(prefix)
    params["format_version"] = 1
    params["format"] = "other"
    manifest.write_text(json.dumps(doc), encoding="utf-8")
    with pytest.raises(_case.CredentialError, match="not a gtopt install"):
        _install.verify_install(prefix)
    params["format"] = _install.FORMAT
    doc["subject"] = []
    manifest.write_text(json.dumps(doc), encoding="utf-8")
    with pytest.raises(_case.CredentialError, match="no subject"):
        _install.verify_install(prefix)
    manifest.write_text("{", encoding="utf-8")
    with pytest.raises(_case.CredentialError, match="malformed JSON"):
        _install.verify_install(manifest)

    # Unsafe / duplicate subjects, a binary that is not a subject, and a
    # SHA256SUMS that does not match.
    manifest = _py_manifest(prefix)
    doc = json.loads(manifest.read_text(encoding="utf-8"))
    doc["subject"].append({"name": "../x", "digest": {"sha256": "0" * 64}})
    doc["subject"].append(dict(doc["subject"][0]))
    doc["predicate"]["buildDefinition"]["internalParameters"]["binary"] = "bin/nope"
    manifest.write_text(json.dumps(doc), encoding="utf-8")
    (manifest.parent / _install.SUMS_NAME).write_text("x\n", encoding="utf-8")
    r = _install.verify_install(prefix, _no_trust(tmp_path))
    text = "\n".join(r.problems)
    assert "malformed or duplicate subject '../x'" in text
    assert "malformed or duplicate subject 'bin/gtopt'" in text
    assert "binary is not a subject" in text
    assert "install-SHA256SUMS does not match" in text


def test_verify_install_signed(tmp_path: Path) -> None:
    prefix = _layout(tmp_path)
    manifest = _py_manifest(prefix)
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, tmp_path / "release.key", trust / "release.pub")
    sig = Path(str(manifest) + ".minisig")
    sig.write_text(
        sign(manifest.read_bytes(), key, file_name=manifest.name), encoding="ascii"
    )
    r = _install.verify_install(prefix, _install.load_release_trust_dir(trust))
    assert r.trusted
    assert "signed by release key" in _install.install_verdict(r)
    r = _install.verify_install(prefix, _no_trust(tmp_path))
    assert r.integrity_ok and not r.trusted
    assert "UNTRUSTED" in _install.install_verdict(r)
    # A manifest rewritten after signing to cover a swapped binary.
    (prefix / "bin" / "gtopt").write_bytes(b"swapped")
    _py_manifest(prefix)
    r = _install.verify_install(prefix, _install.load_release_trust_dir(trust))
    assert r.sig.broken and not r.integrity_ok


def test_gtopt_case_verify_install(tmp_path: Path, capsys: Any) -> None:
    prefix = _layout(tmp_path)
    _py_manifest(prefix)
    nt = str(tmp_path / "no-trust")
    assert _case.detect_kind(prefix) == "install"
    assert fp_main(["case", "verify", str(prefix), "--trust-dir", nt]) == 0
    assert "OK: install" in capsys.readouterr().out
    assert fp_main(["case", "verify", str(prefix), "--trust-dir", nt, "--strict"]) == 1
    capsys.readouterr()
    (prefix / "bin" / "gtopt").write_bytes(b"patched")
    assert fp_main(["case", "verify", str(prefix), "--trust-dir", nt, "--json"]) == 1
    out = json.loads(capsys.readouterr().out)
    assert out["kind"] == "install" and out["verdict"] == "FAIL"


def test_run_gtopt_verify_binary(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: Any
) -> None:
    prefix = _layout(tmp_path)
    gtopt = str(prefix / "bin" / "gtopt")
    monkeypatch.delenv("GTOPT_SECURITY_CHECKS", raising=False)
    monkeypatch.setenv("GTOPT_RELEASE_TRUST_DIR", str(tmp_path / "no-trust"))
    on = argparse.Namespace(verify_binary=True)
    off = argparse.Namespace(verify_binary=False)
    _verify_binary(off, gtopt)  # not asked: nothing happens
    with pytest.raises(SystemExit) as exc:
        _verify_binary(on, gtopt)  # asked, no manifest
    assert exc.value.code == 2
    assert "reinstall" in capsys.readouterr().err
    monkeypatch.setenv("GTOPT_SECURITY_CHECKS", "full")
    _verify_binary(off, gtopt)  # full tier, build tree: only logged
    _py_manifest(prefix)
    _verify_binary(off, gtopt)
    _verify_binary(on, gtopt)
    (prefix / "lib" / "gtopt" / "plugins" / "libgtopt_solver_highs.so").write_bytes(
        b"patched"
    )
    with pytest.raises(SystemExit) as exc:
        _verify_binary(off, gtopt)
    assert exc.value.code == 2
    assert "does not match its install manifest" in capsys.readouterr().err


@pytest.mark.skipif(shutil.which("cmake") is None, reason="no cmake")
def test_cmake_writer_matches_verifier(tmp_path: Path) -> None:
    """The real install step writer, verified by gtopt-case and stock tools."""
    prefix = _layout(tmp_path)
    res = subprocess.run(
        [
            "cmake",
            f"-DGTOPT_IM_PREFIX={prefix}",
            "-DGTOPT_IM_VERSION=1.2.3-test",
            "-DGTOPT_IM_TIMESTAMP=2026-12-01T00:00:00Z",
            "-P",
            str(_WRITER),
        ],
        capture_output=True,
        text=True,
        check=False,
        env={k: v for k, v in os.environ.items() if k != "GTOPT_INSTALL_SIGN_KEY"},
    )
    assert res.returncode == 0, res.stdout + res.stderr
    manifest = prefix / "share" / "gtopt" / _install.MANIFEST_NAME
    doc = json.loads(manifest.read_text(encoding="utf-8"))
    params = doc["predicate"]["buildDefinition"]["internalParameters"]
    assert params["build_ids"] == {
        "lib/gtopt/plugins/libgtopt_solver_highs.so": "0123abcd"
    }
    assert [s["name"] for s in doc["subject"]] == [
        "bin/gtopt",
        "lib/gtopt/plugins/libgtopt_solver_highs.so",
        "lib/gtopt/plugins/libgtopt_solver_osi.so",
    ]
    r = _install.verify_install(prefix, _no_trust(tmp_path))
    assert r.integrity_ok, r.problems
    assert r.version == "1.2.3-test"
    if shutil.which("sha256sum"):
        ok = subprocess.run(
            ["sha256sum", "--quiet", "-c", "share/gtopt/install-SHA256SUMS"],
            cwd=prefix,
            check=False,
        )
        assert ok.returncode == 0
        (prefix / "bin" / "gtopt").write_bytes(b"patched")
        bad = subprocess.run(
            ["sha256sum", "--quiet", "-c", "share/gtopt/install-SHA256SUMS"],
            cwd=prefix,
            capture_output=True,
            check=False,
        )
        assert bad.returncode != 0


@pytest.mark.skipif(
    shutil.which("cmake") is None or shutil.which("minisign") is None,
    reason="no cmake or minisign",
)
def test_cmake_writer_signs_with_minisign(tmp_path: Path) -> None:
    prefix = _layout(tmp_path)
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, tmp_path / "release.key", trust / "release.pub")
    res = subprocess.run(
        [
            "cmake",
            f"-DGTOPT_IM_PREFIX={prefix}",
            f"-DGTOPT_INSTALL_SIGN_KEY={tmp_path / 'release.key'}",
            "-P",
            str(_WRITER),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr
    r = _install.verify_install(prefix, _install.load_release_trust_dir(trust))
    assert r.trusted, (r.problems, r.sig.problem)
    stock = subprocess.run(
        [
            "minisign",
            "-Vq",
            "-p",
            str(trust / "release.pub"),
            "-m",
            str(prefix / "share" / "gtopt" / "install-SHA256SUMS"),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert stock.returncode == 0, stock.stdout + stock.stderr


# ─── build provenance ─────────────────────────────────────────────

_PROVENANCE = _ROOT / "cmake_local" / "Provenance.cmake"


def _git(cwd: Path, *args: str) -> str:
    return subprocess.run(
        ["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        check=True,
    ).stdout.strip()


def _source_tree(tmp_path: Path, git: bool) -> Path:
    src = tmp_path / "src"
    (src / "source").mkdir(parents=True)
    (src / "include" / "gtopt").mkdir(parents=True)
    (src / "CMakeLists.txt").write_text("project(x)\n", encoding="utf-8")
    (src / "source" / "a.cpp").write_text("int a;\n", encoding="utf-8")
    (src / "source" / ".hidden").write_text("h\n", encoding="utf-8")
    (src / "include" / "gtopt" / "a.hpp").write_text("#pragma once\n", encoding="utf-8")
    (src / "docs").mkdir()  # not a root: not hashed
    (src / "docs" / "x.md").write_text("x\n", encoding="utf-8")
    if git:
        _git(src, "init", "-q")
        _git(src, "add", "-A")
        _git(src, "commit", "-q", "-m", "init")
        _git(src, "tag", "v0.1")
    (src / "source" / "link.cpp").symlink_to("a.cpp")  # skipped
    return src


def _write_manifest(prefix: Path, *defs: str) -> dict[str, Any]:
    res = subprocess.run(
        [
            "cmake",
            f"-DGTOPT_IM_PREFIX={prefix}",
            "-DGTOPT_IM_VERSION=1.2.3",
            "-DGTOPT_IM_TIMESTAMP=2026-12-01T00:00:00Z",
            *defs,
            "-P",
            str(_WRITER),
        ],
        capture_output=True,
        text=True,
        check=False,
        env={k: v for k, v in os.environ.items() if k != "GTOPT_INSTALL_SIGN_KEY"},
    )
    assert res.returncode == 0, res.stdout + res.stderr
    manifest = prefix / "share" / "gtopt" / _install.MANIFEST_NAME
    return json.loads(manifest.read_text(encoding="utf-8"))


def test_source_tree_digest_matches_find_sha256sum(tmp_path: Path) -> None:
    src = _source_tree(tmp_path, git=False)
    digest = _install.source_tree_digest(src)
    assert digest == _install.source_tree_digest(src, list(_install.SOURCE_ROOTS))
    if shutil.which("bash") and shutil.which("sha256sum"):
        roots = " ".join(r for r in _install.SOURCE_ROOTS if (src / r).exists())
        out = subprocess.run(
            [
                "bash",
                "-c",
                f"find {roots} -type f -print0 | LC_ALL=C sort -z | "
                "xargs -0 sha256sum | sha256sum",
            ],
            cwd=src,
            capture_output=True,
            text=True,
            check=True,
        ).stdout.split()[0]
        assert out == digest
    (src / "docs" / "x.md").write_text("changed\n", encoding="utf-8")
    assert _install.source_tree_digest(src) == digest
    (src / "source" / "a.cpp").write_text("int b;\n", encoding="utf-8")
    assert _install.source_tree_digest(src) != digest


@pytest.mark.skipif(
    shutil.which("cmake") is None or shutil.which("git") is None,
    reason="no cmake or git",
)
def test_cmake_writer_records_provenance(tmp_path: Path, capsys: Any) -> None:
    prefix = _layout(tmp_path)
    src = _source_tree(tmp_path, git=True)
    deps = tmp_path / "gtopt-provenance.cmake"
    commit = "a" * 40
    deps.write_text(
        f'set(GTOPT_IM_DEPS "arrow|24.0.0|;bad name|1|;short|x;spdlog|1.15.0|{commit};'
        'weird|1 @%|")\n',
        encoding="utf-8",
    )
    doc = _write_manifest(
        prefix,
        f"-DGTOPT_IM_SOURCE_DIR={src}",
        f"-DGTOPT_IM_PROVENANCE_FILE={deps}",
        "-DGTOPT_IM_COMPILER=GNU 15.1.0",
        "-DGTOPT_IM_BUILD_TYPE=Release",
        '-DGTOPT_IM_CXX_FLAGS=-O2 -DX="a\\b"',
        "-DGTOPT_IM_SYSTEM=Linux-x86_64",
    )
    bd = doc["predicate"]["buildDefinition"]
    build = bd["internalParameters"]["build"]
    assert build["compiler"] == "GNU 15.1.0"
    assert build["build_type"] == "Release"
    assert build["cxx_flags"] == '-O2 -DX="a\\b"'
    assert build["system"] == "Linux-x86_64"
    assert doc["predicate"]["runDetails"]["builder"]["version"]["cmake"]
    src_dep = bd["resolvedDependencies"][0]
    assert src_dep["name"] == "gtopt-source"
    assert src_dep["uri"] == "git+https://github.com/gtopt-community/gtopt"
    assert src_dep["digest"]["sha256"] == _install.source_tree_digest(src)
    assert src_dep["digest"]["gitCommit"] == _git(src, "rev-parse", "HEAD")
    assert src_dep["digest"]["gitTree"] == _git(src, "rev-parse", "HEAD^{tree}")
    notes = src_dep["annotations"]
    assert notes["git_describe"] == "v0.1"
    assert notes["git_dirty"] is False and notes["git_diff_sha256"] == ""
    assert notes["source_digest"] == "gtopt-source-tree-v1"
    assert notes["source_roots"] == ["CMakeLists.txt", "include", "source"]
    others = {d["name"]: d for d in bd["resolvedDependencies"][1:]}
    assert set(others) == {"arrow", "spdlog", "weird"}
    assert others["arrow"]["uri"] == "pkg:generic/arrow@24.0.0"
    assert "digest" not in others["arrow"]
    assert others["spdlog"]["digest"] == {"gitCommit": commit}
    assert others["weird"]["uri"] == "pkg:generic/weird@1%20%40%25"
    assert others["weird"]["annotations"]["version"] == "1 @%"

    r = _install.verify_install(prefix, _no_trust(tmp_path))
    assert r.integrity_ok, r.problems
    assert r.provenance["dependencies"] == {
        "arrow": "24.0.0",
        "spdlog": "1.15.0",
        "weird": "1 @%",
    }
    verdict = _install.install_verdict(r)
    assert verdict.endswith(
        f"built from v0.1 (commit {src_dep['digest']['gitCommit'][:12]})"
    )

    assert _case.main(["inspect", str(prefix)]) == 0
    out = capsys.readouterr().out
    assert "format     : gtopt-install-manifest/1" in out
    assert "git        : v0.1" in out and "(dirty)" not in out
    assert "compiler   : GNU 15.1.0 (Release)" in out
    assert "dependency : spdlog 1.15.0" in out
    assert _case.main(["verify", str(prefix), "--json"]) == 0
    rep = json.loads(capsys.readouterr().out)
    assert rep["provenance"]["source"]["git_describe"] == "v0.1"

    # A dirty tree: flag, diff digest, other tree digest.
    (src / "source" / "a.cpp").write_text("int changed;\n", encoding="utf-8")
    doc = _write_manifest(prefix, f"-DGTOPT_IM_SOURCE_DIR={src}")
    dep = doc["predicate"]["buildDefinition"]["resolvedDependencies"][0]
    assert dep["annotations"]["git_dirty"] is True
    assert len(dep["annotations"]["git_diff_sha256"]) == 64
    assert dep["annotations"]["git_describe"] == "v0.1-dirty"
    assert dep["digest"]["sha256"] == _install.source_tree_digest(src)
    assert not list((prefix / "share" / "gtopt").glob(".install-source.diff"))
    r = _install.verify_install(prefix, _no_trust(tmp_path))
    assert ", dirty)" in _install.install_verdict(r)
    assert _case.main(["inspect", str(prefix)]) == 0
    assert "(dirty)" in capsys.readouterr().out


@pytest.mark.skipif(shutil.which("cmake") is None, reason="no cmake")
def test_cmake_writer_provenance_without_git(tmp_path: Path, capsys: Any) -> None:
    prefix = _layout(tmp_path)
    src = _source_tree(tmp_path, git=False)
    doc = _write_manifest(prefix, f"-DGTOPT_IM_SOURCE_DIR={src}")
    deps = doc["predicate"]["buildDefinition"]["resolvedDependencies"]
    assert len(deps) == 1
    assert deps[0]["digest"] == {"sha256": _install.source_tree_digest(src)}
    assert "git_commit" not in deps[0]["annotations"]
    r = _install.verify_install(prefix, _no_trust(tmp_path))
    assert "built from source tree" in _install.install_verdict(r)
    assert _case.main(["inspect", str(prefix)]) == 0
    out = capsys.readouterr().out
    assert "tree sha256:" in out and "git        :" not in out


def test_provenance_of_old_manifest(tmp_path: Path, capsys: Any) -> None:
    prefix = _layout(tmp_path)
    _py_manifest(prefix)
    r = _install.verify_install(prefix, _no_trust(tmp_path))
    assert r.provenance == {"source": {}, "dependencies": {}, "build": {}}
    assert "built from" not in _install.install_verdict(r)
    assert _case.main(["inspect", str(prefix)]) == 0
    assert "not recorded" in capsys.readouterr().out
    odd = {"predicate": {"buildDefinition": {"resolvedDependencies": [1, {}]}}}
    assert not _install.provenance(odd)["dependencies"]
    odd["predicate"]["buildDefinition"]["internalParameters"] = {"build": []}
    assert not _install.provenance(odd)["build"]


@pytest.mark.skipif(
    shutil.which("cmake") is None or shutil.which("git") is None,
    reason="no cmake or git",
)
def test_provenance_cmake_collects_dependencies(tmp_path: Path) -> None:
    """Provenance.cmake in a language-less project (configure only)."""
    dep_src = tmp_path / "depsrc"
    dep_src.mkdir()
    (dep_src / "f").write_text("x\n", encoding="utf-8")
    _git(dep_src, "init", "-q")
    _git(dep_src, "add", "-A")
    _git(dep_src, "commit", "-q", "-m", "x")
    proj = tmp_path / "proj"
    (proj / "sub").mkdir(parents=True)
    (proj / "CMakeLists.txt").write_text(
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(p NONE)\n"
        f'include("{_PROVENANCE.as_posix()}")\n'
        f'include("{_PROVENANCE.as_posix()}")\n'  # include_guard
        "set(Y_VERSION 2.0)\n"
        "set(CPM_PACKAGE_cpm_VERSION 3.1)\n"
        "gtopt_provenance_dependency(foo VERSION 1.0)\n"
        "gtopt_provenance_dependency(bar VERSION_VARS X_VERSION Y_VERSION)\n"
        "gtopt_provenance_dependency(none VERSION_VARS NOPE)\n"
        "gtopt_provenance_dependency(cpm)\n"
        f'gtopt_provenance_dependency(gitdep SOURCE_DIR "{dep_src.as_posix()}")\n'
        'gtopt_provenance_dependency(q VERSION "a|b$c\\"d")\n'
        "add_subdirectory(sub)\n",
        encoding="utf-8",
    )
    (proj / "sub" / "CMakeLists.txt").write_text(
        "gtopt_provenance_dependency(late VERSION 9)\n", encoding="utf-8"
    )
    build = tmp_path / "build"
    res = subprocess.run(
        ["cmake", "-S", str(proj), "-B", str(build)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr
    text = (build / "gtopt-provenance.cmake").read_text(encoding="utf-8")
    commit = _git(dep_src, "rev-parse", "HEAD")
    want = sorted(
        [
            "bar|2.0|",
            "cpm|3.1|",
            "foo|1.0|",
            f"gitdep||{commit}",
            "late|9|",
            "q|a_b_c_d|",
        ]
    )
    assert text == f'set(GTOPT_IM_DEPS "{";".join(want)}")\n'


# ─── shared libraries resolve (run_gtopt --verify-binary) ────────────────


def _fake_ldd(
    monkeypatch: pytest.MonkeyPatch, missing: dict[str, list[str]]
) -> list[dict[str, str] | None]:
    """``ldd`` that reports *missing* sonames per file name."""
    envs: list[dict[str, str] | None] = []

    def _run(cmd: list[str], **kw: Any) -> Any:
        envs.append(kw.get("env"))
        name = Path(cmd[1]).name
        if name == "boom":
            raise subprocess.TimeoutExpired(cmd, 60)
        lines = ["\tlinux-vdso.so.1 (0x0000)", "\tlibc.so.6 => /lib/libc.so.6 (0x1)"]
        lines += [f"\t{s} => not found" for s in missing.get(name, [])]
        return subprocess.CompletedProcess(cmd, 0, "\n".join(lines) + "\n", "")

    monkeypatch.setattr(_install.shutil, "which", lambda _n: "/usr/bin/ldd")
    monkeypatch.setattr(_install.subprocess, "run", _run)
    return envs


def test_unresolved_libraries(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    a, b, boom = tmp_path / "a", tmp_path / "b", tmp_path / "boom"
    envs = _fake_ldd(monkeypatch, {"a": ["libparquet.so.2400", "libarrow.so.2400"]})
    got = _install.unresolved_libraries([a, b, boom], env={"X": "1"})
    assert got == {str(a): ["libarrow.so.2400", "libparquet.so.2400"]}
    assert envs == [{"X": "1"}] * 3
    monkeypatch.setattr(_install.shutil, "which", lambda _n: None)
    assert not _install.unresolved_libraries([a])


def test_unresolved_libraries_real_ldd(tmp_path: Path) -> None:
    if shutil.which("ldd") is None:
        pytest.skip("no ldd")
    prefix = _layout(tmp_path)  # fake ELF files: "not a dynamic executable"
    assert not _install.unresolved_libraries([prefix / "bin" / "gtopt"])


def test_run_gtopt_verify_binary_missing_libraries(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: Any, caplog: Any
) -> None:
    prefix = _layout(tmp_path)
    _py_manifest(prefix)
    gtopt = str(prefix / "bin" / "gtopt")
    monkeypatch.delenv("GTOPT_SECURITY_CHECKS", raising=False)
    monkeypatch.setenv("GTOPT_RELEASE_TRUST_DIR", str(tmp_path / "no-trust"))
    on = argparse.Namespace(verify_binary=True)

    # A plugin with a missing library: warned, the run goes on.
    _fake_ldd(monkeypatch, {"libgtopt_solver_highs.so": ["libhighs.so.1"]})
    with caplog.at_level("WARNING"):
        _verify_binary(on, gtopt)
    assert "libgtopt_solver_highs.so will not load" in caplog.text
    assert "libhighs.so.1" in caplog.text

    # The binary itself: exit 2 naming the soname.
    _fake_ldd(monkeypatch, {"gtopt": ["libparquet.so.2400"]})
    with pytest.raises(SystemExit) as exc:
        _verify_binary(on, gtopt)
    assert exc.value.code == 2
    err = capsys.readouterr().err
    assert "cannot start: shared libraries not found: libparquet.so.2400" in err
    assert "LD_LIBRARY_PATH" in err
