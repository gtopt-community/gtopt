# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent run-manifest verifier (``gtopt_check_fingerprint manifest``)."""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_check_fingerprint._cli import main
from gtopt_check_fingerprint._manifest import (
    CUT_CHAIN_KEY,
    METADATA_KEY,
    ManifestError,
    cut_chain,
    diff_manifests,
    inputs_digest,
    load_manifest,
    sha256_file,
    verify_manifest,
)
from gtopt_shared.gtopt_binary import find_gtopt_binary


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _entry(role: str, path: Path, variant: str = "") -> dict[str, Any]:
    return {
        "role": role,
        "path": str(path),
        "abs_path": str(path.resolve()),
        "variant": variant,
        "size": path.stat().st_size,
        "sha256": sha256_file(path),
    }


def _make_manifest(tmp_path: Path) -> Path:
    """A self-consistent manifest over three files written here."""
    case = tmp_path / "case"
    case.mkdir()
    (case / "case.json").write_text('{"system": {}}', encoding="utf-8")
    (case / "lmax.csv").write_text("stage,block,uid:1\n1,1,10\n", encoding="utf-8")
    out = tmp_path / "out"
    out.mkdir()
    state = out / "gtopt_state.json"
    options = {"output_format": "parquet"}
    state.write_text(json.dumps({"options": options}), encoding="utf-8")
    plugin = tmp_path / "libgtopt_solver_fake.so"
    plugin.write_bytes(b"\x7fELF fake plugin")

    inputs = [
        _entry("planning_json", case / "case.json"),
        _entry("input_table", case / "lmax.csv", "csv"),
    ]
    manifest = {
        "format": "gtopt-run-manifest",
        "version": 1,
        "manifest_id": "0123456789abcdef0123456789abcdef",
        "status": "optimal",
        "gtopt": {"version": "1.2.0", "revision": "v1.2.0", "build_tag": "x"},
        "solver": {"name": "highs", "version": "1.16.0"},
        "model_input": {"path": str(state.resolve()), "sha256": sha256_file(state)},
        "model_input_hash": sha256_file(state),
        "inputs_digest": inputs_digest(inputs),
        "options_sha256": _sha(json.dumps(options).encode()),
        "options": options,
        "inputs": inputs,
        "process_inputs": [_entry("solver_plugin", plugin)],
    }
    path = out / "gtopt_manifest.json"
    path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    return path


def _rewrite(path: Path, fn) -> None:
    data = json.loads(path.read_text(encoding="utf-8"))
    fn(data)
    path.write_text(json.dumps(data), encoding="utf-8")


def test_sha256_file_matches_hashlib(tmp_path: Path) -> None:
    f = tmp_path / "x.bin"
    payload = os.urandom(3 * (1 << 20) + 5)
    f.write_bytes(payload)
    assert sha256_file(f) == _sha(payload)


def test_inputs_digest_is_order_independent() -> None:
    a = {"role": "input_table", "abs_path": "/c/a", "sha256": "1"}
    b = {"role": "input_table", "abs_path": "/c/b", "sha256": "2"}
    c = {"role": "config_file", "abs_path": "/z", "sha256": "3"}
    assert inputs_digest([a, b, c]) == inputs_digest([c, b, a])
    assert inputs_digest([a, b]) != inputs_digest([a, dict(b, sha256="9")])
    expected = hashlib.sha256(
        b"config_file\0/z\x003\ninput_table\0/c/a\x001\ninput_table\0/c/b\x002\n"
    ).hexdigest()
    assert inputs_digest([a, b, c]) == expected


def test_verify_clean_manifest_passes(tmp_path: Path) -> None:
    report = verify_manifest(_make_manifest(tmp_path))
    assert report.ok, report.problems()
    roles = {f.role for f in report.findings}
    assert {"planning_json", "input_table", "solver_plugin"} <= roles
    assert {"inputs_digest", "model_input", "options"} <= roles


def test_verify_detects_changed_and_missing_inputs(tmp_path: Path) -> None:
    manifest = _make_manifest(tmp_path)
    (tmp_path / "case" / "lmax.csv").write_text(
        "stage,block,uid:1\n1,1,99\n", encoding="utf-8"
    )
    (tmp_path / "case" / "case.json").unlink()
    report = verify_manifest(manifest)
    status = {f.role: f.status for f in report.problems()}
    assert status == {"input_table": "changed", "planning_json": "missing"}


def test_verify_detects_tampered_digest_and_unhashed(tmp_path: Path) -> None:
    manifest = _make_manifest(tmp_path)

    def tamper(d: dict[str, Any]) -> None:
        d["inputs"][1]["sha256"] = ""

    _rewrite(manifest, tamper)
    report = verify_manifest(manifest)
    status = {f.role: f.status for f in report.problems()}
    assert status == {"input_table": "unhashed", "inputs_digest": "mismatch"}


def test_verify_detects_model_input_and_options_drift(tmp_path: Path) -> None:
    manifest = _make_manifest(tmp_path)
    state = tmp_path / "out" / "gtopt_state.json"
    state.write_text(json.dumps({"options": {"lp_only": True}}), encoding="utf-8")
    status = {f.role: f.status for f in verify_manifest(manifest).problems()}
    assert status == {"model_input": "changed", "options": "mismatch"}


def test_verify_plugin_change_and_inputs_only(tmp_path: Path) -> None:
    manifest = _make_manifest(tmp_path)
    (tmp_path / "libgtopt_solver_fake.so").write_bytes(b"\x7fELF swapped")
    assert [f.role for f in verify_manifest(manifest).problems()] == ["solver_plugin"]
    assert verify_manifest(manifest, check_process=False).ok


def test_verify_rebase_relocated_case(tmp_path: Path) -> None:
    manifest = _make_manifest(tmp_path)
    moved = tmp_path / "moved"
    shutil.copytree(tmp_path / "case", moved)
    shutil.rmtree(tmp_path / "case")
    assert not verify_manifest(manifest).ok
    old = str((tmp_path / "case").resolve())
    assert verify_manifest(manifest, rebase=[(old, str(moved))]).ok


def test_check_outputs_metadata_and_audit(tmp_path: Path) -> None:
    manifest = _make_manifest(tmp_path)
    out = manifest.parent
    mid = load_manifest(manifest)["manifest_id"]
    table = pa.table({"value": [1.0]})
    tagged = table.replace_schema_metadata({METADATA_KEY: mid})
    (out / "Generator").mkdir()
    pq.write_table(tagged, out / "Generator" / "generation_sol.parquet")
    (out / "solver_status.json").write_text(
        json.dumps({"audit": {"manifest_id": mid}}), encoding="utf-8"
    )
    assert verify_manifest(manifest, check_outputs=True).ok

    pq.write_table(table, out / "Generator" / "untagged.parquet")
    problems = verify_manifest(manifest, check_outputs=True).problems()
    assert [(f.role, f.status) for f in problems] == [("output", "mismatch")]


def test_load_manifest_rejects_foreign_files(tmp_path: Path) -> None:
    bad = tmp_path / "m.json"
    bad.write_text("{not json", encoding="utf-8")
    with pytest.raises(ManifestError, match="not valid JSON"):
        load_manifest(bad)
    bad.write_text(json.dumps({"format": "other"}), encoding="utf-8")
    with pytest.raises(ManifestError, match="not a gtopt run manifest"):
        load_manifest(bad)
    bad.write_text(json.dumps({"format": "gtopt-run-manifest"}), encoding="utf-8")
    with pytest.raises(ManifestError, match="empty manifest_id"):
        load_manifest(bad)
    bad.write_text(
        json.dumps({"format": "gtopt-run-manifest", "manifest_id": "x", "inputs": 3}),
        encoding="utf-8",
    )
    with pytest.raises(ManifestError, match="not a list"):
        load_manifest(bad)


def test_diff_manifests(tmp_path: Path) -> None:
    a = _make_manifest(tmp_path)
    b = tmp_path / "b.json"
    shutil.copy(a, b)
    assert not diff_manifests(a, b)

    def edit(d: dict[str, Any]) -> None:
        d["inputs"][1]["sha256"] = "f" * 64
        d["inputs"].pop(0)
        d["inputs"].append(
            {"role": "pampl", "path": "uc.pampl", "abs_path": "/uc", "sha256": "e"}
        )
        d["solver"]["version"] = "1.15.0"
        d["gtopt"]["revision"] = "v1.2.0-3-gabc"
        d["model_input_hash"] = "0" * 64

    _rewrite(b, edit)
    got = {(f.status, f.role) for f in diff_manifests(a, b)}
    assert got == {
        ("changed", "input_table"),
        ("removed", "planning_json"),
        ("added", "pampl"),
        ("changed", "solver"),
        ("changed", "gtopt_revision"),
        ("changed", "model_input_hash"),
    }


def test_cli_manifest_commands(tmp_path: Path, capsys) -> None:
    manifest = _make_manifest(tmp_path)
    assert main(["manifest", "verify", str(manifest)]) == 0
    assert "PASS" in capsys.readouterr().out
    assert main(["manifest", "verify", "-v", str(manifest)]) == 0
    assert "OK" in capsys.readouterr().out
    assert main(["manifest", "show", str(manifest)]) == 0
    shown = capsys.readouterr().out
    assert "highs 1.16.0" in shown
    assert "input_table" in shown
    assert main(["manifest", "diff", str(manifest), str(manifest)]) == 0
    assert "SAME" in capsys.readouterr().out

    (tmp_path / "case" / "lmax.csv").write_text("x\n", encoding="utf-8")
    assert main(["manifest", "verify", str(manifest)]) == 1
    out = capsys.readouterr().out
    assert "FAIL" in out
    assert "CHANGED" in out

    other = tmp_path / "other.json"
    shutil.copy(manifest, other)
    _rewrite(other, lambda d: d["solver"].update(version="9"))
    assert main(["manifest", "diff", str(manifest), str(other)]) == 1
    assert "DIFF" in capsys.readouterr().out

    assert main(["manifest", "verify", str(tmp_path / "nope.json")]) == 2
    assert main(["manifest", "verify", "--rebase", "nonsense", str(manifest)]) == 2
    assert "OLD=NEW" in capsys.readouterr().err


_REPO = Path(__file__).resolve().parents[3]
_C0 = _REPO / "cases" / "c0"


def _run_gtopt(binary: str, case_json: Path, cwd: Path, *sets: str) -> None:
    cmd = ["bash", "-c", 'ulimit -c unlimited; exec "$@"', "gtopt", binary]
    cmd.append(str(case_json))
    for s in sets:
        cmd += ["--set", s]
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=False)
    assert proc.returncode == 0, (proc.stdout + proc.stderr)[-3000:]


@pytest.mark.skipif(
    find_gtopt_binary() is None or not (_C0 / "system_c0.json").is_file(),
    reason="gtopt binary or the c0 case not available",
)
def test_gtopt_run_manifest_verifies_end_to_end(tmp_path: Path) -> None:
    """A real run's manifest verifies (inputs, outputs, audit); editing an
    input table afterwards is reported as ``changed``."""
    binary = find_gtopt_binary()
    assert binary is not None
    case = tmp_path / "c0"
    shutil.copytree(_C0, case, ignore=shutil.ignore_patterns("output", "*.xlsx"))
    out = tmp_path / "out"
    _run_gtopt(
        binary,
        case / "system_c0.json",
        tmp_path,
        f"output_directory={out}",
        "output_format=parquet",
        "integrity_options.manifest=true",
    )
    manifest = out / "gtopt_manifest.json"
    data = load_manifest(manifest)
    assert data["status"] == "optimal"
    roles = {e["role"] for e in data["inputs"]}
    assert {"planning_json", "input_table"} <= roles
    tables = [e for e in data["inputs"] if e["role"] == "input_table"]
    assert any(e["variant"] == "parquet" for e in tables)
    assert {e["role"] for e in data["process_inputs"]} >= {"binary", "solver_plugin"}

    report = verify_manifest(manifest, check_outputs=True)
    assert report.ok, report.problems()

    lmax = case / "system_c0" / "Demand" / "lmax.parquet"
    # Same values, other bytes: a codec the fixture does not use.  The
    # fixture is gzip, and a gzip rewrite by the same pyarrow version is
    # byte-identical (no edit at all).
    before = hashlib.sha256(lmax.read_bytes()).hexdigest()
    pq.write_table(pq.read_table(lmax), lmax, compression="zstd")
    assert hashlib.sha256(lmax.read_bytes()).hexdigest() != before
    problems = verify_manifest(manifest).problems()
    assert [(f.role, f.status) for f in problems] == [("input_table", "changed")]

    # A second run of the same (now edited) case: diff names the table.
    out2 = tmp_path / "out2"
    _run_gtopt(
        binary,
        case / "system_c0.json",
        tmp_path,
        f"output_directory={out2}",
        "integrity_options.manifest=true",
    )
    diffs = diff_manifests(manifest, out2 / "gtopt_manifest.json")
    assert ("changed", "input_table") in {(f.status, f.role) for f in diffs}


def test_cut_chain_detects_edited_cut(tmp_path: Path) -> None:
    manifest = _make_manifest(tmp_path)
    out = manifest.parent
    mid = load_manifest(manifest)["manifest_id"]
    rows = [
        {
            "type": 0,
            "phase": 2,
            "scene": 1,
            "iteration": 1,
            "extra": -1,
            "rhs": 12.5,
            "coeffs": [
                {"cls": "Reservoir", "var": "efin", "uid": 1, "val": -0.25},
            ],
        },
        {
            "type": 0,
            "phase": 2,
            "scene": 1,
            "iteration": 2,
            "extra": -1,
            "rhs": 13.0,
            "coeffs": [],
        },
    ]
    head = cut_chain(rows, mid)
    assert head != cut_chain(rows[:1], mid)  # prefix differs from full chain
    assert head != cut_chain(rows, "another-run")
    cuts = out / "cuts"
    cuts.mkdir()
    table = pa.Table.from_pylist(rows).replace_schema_metadata(
        {METADATA_KEY: mid, CUT_CHAIN_KEY: head}
    )
    pq.write_table(table, cuts / "scene_1.parquet")
    assert verify_manifest(manifest, check_outputs=True).ok

    rows[0]["rhs"] = 12.75
    edited = pa.Table.from_pylist(rows).replace_schema_metadata(
        {METADATA_KEY: mid, CUT_CHAIN_KEY: head}
    )
    pq.write_table(edited, cuts / "scene_1.parquet")
    problems = verify_manifest(manifest, check_outputs=True).problems()
    assert [(f.role, f.status) for f in problems] == [("cut_chain", "mismatch")]


_SDDP = _REPO / "cases" / "sddp_hydro_3phase" / "sddp_hydro_3phase.json"


@pytest.mark.skipif(
    find_gtopt_binary() is None or not _SDDP.is_file(),
    reason="gtopt binary or the sddp_hydro_3phase case not available",
)
def test_gtopt_sddp_cut_chain_matches_python(tmp_path: Path) -> None:
    """The C++ cut chain in the cut Parquet files equals the chain the
    Python verifier recomputes from the rows."""
    binary = find_gtopt_binary()
    assert binary is not None
    out = tmp_path / "out"
    cmd = ["bash", "-c", 'ulimit -c unlimited; exec "$@"', "gtopt", binary]
    cmd += [str(_SDDP), "--manifest", "--sddp-max-iterations", "3"]
    cmd += ["--set", f"output_directory={out}", "--set", "output_format=parquet"]
    proc = subprocess.run(
        cmd, cwd=tmp_path, capture_output=True, text=True, check=False
    )
    assert proc.returncode in (0, 1), (proc.stdout + proc.stderr)[-3000:]
    report = verify_manifest(out / "gtopt_manifest.json", check_outputs=True)
    chains = [f for f in report.findings if f.role == "cut_chain"]
    assert chains, sorted(str(p.relative_to(out)) for p in out.rglob("*.parquet"))
    assert report.ok, report.problems()
