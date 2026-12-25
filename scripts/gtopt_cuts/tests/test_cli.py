# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt-cuts CLI: keygen, certify, verify, inspect, transform; emit/verify."""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

import pytest

from gtopt_cuts import _cli
from gtopt_cuts.canonical import read_cut_csv
from gtopt_cuts.emit import write_cut_file
from gtopt_cuts.manifest import (
    ManifestError,
    load_manifest,
    manifest_path_for,
    new_manifest,
    parse_manifest,
    sha256_file,
    signature_path_for,
    state_entry,
)
from gtopt_cuts.signing import generate_keypair, public_key_text
from gtopt_cuts.validate import validate_cuts
from gtopt_cuts.verify import verify_cut_file


@pytest.fixture(name="work")
def work_dir(tmp_path, fixtures):
    for name in ("splice_source.csv", "splice_source.csv.manifest.json"):
        shutil.copy(fixtures / name, tmp_path / name)
    shutil.copy(fixtures / "splice_target.json", tmp_path / "target.json")
    (tmp_path / "trust").mkdir()
    assert (
        _cli.main(
            [
                "keygen",
                "--secret",
                str(tmp_path / "k.key"),
                "--public",
                str(tmp_path / "trust" / "k.pub"),
            ]
        )
        == 0
    )
    assert (
        _cli.main(
            [
                "keygen",
                "--secret",
                str(tmp_path / "k.key"),
                "--public",
                str(tmp_path / "k2.pub"),
            ]
        )
        == 2
    )  # never overwrite
    return tmp_path


def test_certify_verify_tamper(work, capsys):
    cuts = work / "splice_source.csv"
    assert _cli.main(["verify", str(cuts), "--trust-dir", str(work / "trust")]) == 0
    assert (
        _cli.main(["verify", str(cuts), "--trust-dir", str(work / "trust"), "--strict"])
        == 1
    )
    assert (
        _cli.main(
            [
                "certify",
                str(cuts),
                "--key",
                str(work / "k.key"),
                "--case",
                str(work / "target.json"),
            ]
        )
        == 1
    )  # old_name missing
    assert (
        _cli.main(
            [
                "certify",
                str(cuts),
                "--key",
                str(work / "k.key"),
                "--case",
                str(work / "target.json"),
                "--allow-missing",
            ]
        )
        == 0
    )
    m = parse_manifest(manifest_path_for(cuts).read_text(encoding="utf-8"))
    assert m["status"] == "imported"
    assert m["certification"]["level"] == "imported"
    assert (
        _cli.main(["verify", str(cuts), "--trust-dir", str(work / "trust"), "--strict"])
        == 0
    )
    assert "verified" in capsys.readouterr().out
    # tampered coefficient -> payload mismatch -> strict refuses
    text = cuts.read_text(encoding="utf-8").replace("-2.5", "-2.6")
    cuts.write_text(text, encoding="utf-8")
    assert (
        _cli.main(["verify", str(cuts), "--trust-dir", str(work / "trust"), "--strict"])
        == 1
    )
    assert _cli.main(["certify", str(cuts), "--key", str(work / "k.key")]) == 1
    out = capsys.readouterr().out
    assert "MISMATCH" in out


def test_certify_without_manifest_and_validate_args(work):
    bare = work / "bare.csv"
    bare.write_text("iteration,scene,rhs,rsv1\n1,1,5,-1\n", encoding="utf-8")
    assert (
        _cli.main(
            ["certify", str(bare), "--key", str(work / "k.key"), "--origin", "plp"]
        )
        == 0
    )
    assert (
        parse_manifest(manifest_path_for(bare).read_text(encoding="utf-8"))["origin"]
        == "plp"
    )
    assert (
        _cli.main(["certify", str(bare), "--key", str(work / "k.key"), "--validate"])
        == 2
    )


def test_inspect_and_lineage(work, capsys):
    cuts = work / "splice_source.csv"
    out = work / "spliced.csv"
    assert _cli.main(["transform", str(cuts), "-o", str(out), "--auto"]) == 2
    assert (
        _cli.main(
            [
                "-v",
                "transform",
                str(cuts),
                "-o",
                str(out),
                "--auto",
                "--target",
                str(work / "target.json"),
                "--target-currency",
                "USD",
            ]
        )
        == 0
    )
    m = parse_manifest(manifest_path_for(out).read_text(encoding="utf-8"))
    assert m["origin"] == "transform" and m["status"] == "uncertified"
    assert m["transform"]["operations"][0] == {"op": "select_phase", "phase": 2}
    # the folded source (p = 0.5) was divided out: unit probability now
    shift = next(o for o in m["transform"]["operations"] if o["op"] == "discount_shift")
    assert shift["scene_factor"] == {"1": 2, "2": 2}
    assert m["discount"]["probability_folded"] is False
    assert not signature_path_for(out).exists()
    # a second automatic splice must not divide the probability again
    again = work / "spliced2.csv"
    assert (
        _cli.main(
            [
                "transform",
                str(out),
                "-o",
                str(again),
                "--auto",
                "--target",
                str(work / "target.json"),
                "--target-currency",
                "USD",
            ]
        )
        == 0
    )
    m2 = parse_manifest(manifest_path_for(again).read_text(encoding="utf-8"))
    assert all(not o.get("scene_factor") for o in m2["transform"]["operations"])
    assert _cli.main(["inspect", str(out)]) == 0
    text = capsys.readouterr().out
    assert "LP name" in text and "splice_source.csv" in text
    assert _cli.main(["inspect", str(out), "--json"]) == 0
    bare = work / "bare.csv"
    bare.write_text("scene,rhs,A\n1,2,3\n", encoding="utf-8")
    assert _cli.main(["inspect", str(bare)]) == 0
    assert "unaudited" in capsys.readouterr().out
    # manual transform of a file without manifest
    assert (
        _cli.main(["transform", str(bare), "-o", str(work / "b2.csv"), "--scale", "2"])
        == 0
    )
    assert read_cut_csv(work / "b2.csv").rows[0].rhs == 4.0
    # lineage entry pointing to a missing file
    m["lineage"].append({"role": "boundary", "path": "", "manifest_sha256": "ab"})
    manifest_path_for(out).write_text(json.dumps(m), encoding="utf-8")
    assert _cli.main(["inspect", str(out)]) == 0
    assert "not on disk" in capsys.readouterr().out


def test_cli_errors(tmp_path, capsys):
    assert _cli.main(["inspect", str(tmp_path / "nope.csv")]) == 2
    bad = tmp_path / "bad.csv"
    bad.write_text("scene,rhs,A\n1,2,3\n", encoding="utf-8")
    manifest_path_for(bad).write_text("{}", encoding="utf-8")
    assert _cli.main(["verify", str(bad)]) == 1  # malformed manifest = problem
    assert "problem" in capsys.readouterr().out
    with pytest.raises(ManifestError):
        load_manifest(bad)


def test_emit_unsigned_warns_and_signed_verifies(tmp_path, caplog):
    table = read_cut_csv(
        Path(__file__).resolve().parents[3] / "test/fixtures/cuts/basic.csv"
    )
    m = new_manifest(
        origin="plp",
        status="imported",
        states=[state_entry("Reservoir:rsv1", "Reservoir", "rsv1", uid=1)],
    )
    with caplog.at_level("WARNING"):
        write_cut_file(table, m, tmp_path / "c.csv")
    assert "UNSIGNED" in caplog.text
    assert m["status"] == "uncertified"
    key = generate_keypair()
    (tmp_path / "t").mkdir()
    (tmp_path / "t" / "k.pub").write_text(public_key_text(key), encoding="utf-8")
    signature_path_for(tmp_path / "c.csv").write_text("stale", encoding="utf-8")
    write_cut_file(table, m, tmp_path / "c2.csv", sign_key=key)
    write_cut_file(table, new_manifest(), tmp_path / "c.csv", quiet_unsigned=True)
    assert not signature_path_for(tmp_path / "c.csv").exists()
    from gtopt_cuts.signing import load_trusted_keys  # pylint: disable=import-outside-toplevel

    r = verify_cut_file(tmp_path / "c2.csv", load_trusted_keys(tmp_path / "t"))
    assert r.trusted and r.signature_state == "verified"
    r2 = verify_cut_file(tmp_path / "c2.csv", [])
    assert not r2.trusted
    r3 = verify_cut_file(tmp_path / "c2.csv", load_trusted_keys(tmp_path / "t"), "zz")
    assert not r3.notes  # no case hash in the manifest
    assert len(sha256_file(tmp_path / "c2.csv")) == 64


def test_validate_with_fake_solver(tmp_path, monkeypatch):
    case = tmp_path / "tail.json"
    case.write_text(
        json.dumps(
            {"system": {"reservoir_array": [{"name": "rsv1", "emin": 0, "emax": 100}]}}
        )
    )
    table = read_cut_csv(
        Path(__file__).resolve().parents[3] / "test/fixtures/cuts/basic.csv"
    )
    table.states = ["Reservoir:rsv1", "Battery:bat1", "rsv0"]

    def fake_run(cmd, **_kw):
        doc = json.loads(Path(cmd[1]).read_text(encoding="utf-8"))
        out = Path(doc["options"]["output_directory"])
        out.mkdir(parents=True)
        q = 1000.0 - doc["system"]["reservoir_array"][0]["eini"]
        (out / "solution.csv").write_text(
            f"scene,phase,obj_value\n1,1,{q}\n2,1,{q}\n", encoding="utf-8"
        )
        return subprocess.CompletedProcess(cmd, 0)

    monkeypatch.setattr(subprocess, "run", fake_run)
    res = validate_cuts(table, case, "gtopt", samples=2)
    assert res.samples == 2
    # rows 2 (1e16 rhs) and 3 (1.2e8 rhs) exceed Q; row 1 (-5000) does not
    assert not res.ok
    assert len(res.violations) == 4
    table.rows = table.rows[:1]
    assert validate_cuts(table, case, "gtopt", samples=1).ok
