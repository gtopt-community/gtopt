# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Case credentials: writer, verify / certify / inspect, converter
round trip and gtopt end to end."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_fingerprint import _case
from gtopt_check_fingerprint._cli import main as fp_main
from gtopt_cuts.signing import generate_keypair, write_keypair
from gtopt_shared import case_credential as cc
from gtopt_shared.json_planning import write_planning

CASE: dict[str, Any] = {
    "options": {
        "output_compression": "uncompressed",
        "input_format": "csv",
        "input_directory": "input",
    },
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
        "scenario_array": [{"uid": 1}],
    },
    "system": {
        "name": "cred_case",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
        ],
        "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax"}],
    },
}


@pytest.fixture(autouse=True)
def _reset() -> Any:
    cc.reset_settings()
    yield
    cc.reset_settings()


def _make_case(tmp_path: Path, **settings: Any) -> Path:
    table = tmp_path / "input" / "Demand" / "lmax.csv"
    table.parent.mkdir(parents=True)
    table.write_text("stage,block,uid,value\n1,1,1,50\n", encoding="utf-8")
    (tmp_path / "solvers").mkdir()
    (tmp_path / "solvers" / "highs.prm").write_text("threads=1\n", encoding="utf-8")
    cc.configure(None, tool="unit", version="9.9", author="tester", **settings)
    return write_planning(CASE, tmp_path / "case.json")


def _keys(tmp_path: Path) -> tuple[Path, Path]:
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    secret = tmp_path / "k.key"
    write_keypair(key, secret, trust / "k.pub")
    # gtopt trusts a key file only when it and its directory are owned by
    # the user and not group/world-writable: never inherit a 002 umask
    trust.chmod(0o755)
    (trust / "k.pub").chmod(0o644)
    return secret, trust


# ─── writer ──────────────────────────────────────────────────────────────


def test_write_planning_emits_credential(tmp_path: Path) -> None:
    js = _make_case(tmp_path)
    stmt = json.loads((tmp_path / cc.CREDENTIAL_FILE_NAME).read_text(encoding="utf-8"))
    assert stmt["_type"] == cc.STATEMENT_TYPE
    assert stmt["predicateType"] == cc.CREDENTIAL_PREDICATE_TYPE
    cred = stmt["predicate"]
    assert cred["format"] == cc.CREDENTIAL_FORMAT
    assert cred["status"] == "uncertified"
    assert cred["producer"]["tool"] == "unit"
    assert cred["producer"]["author"] == "tester"
    roles = {e["path"]: e["role"] for e in cred["inputs"]}
    assert roles == {
        "case.json": "planning_json",
        "input/Demand/lmax.csv": "input_table",
        "solvers/highs.prm": "solver_param_file",
    }
    assert cred["inputs_digest"] == cc.inputs_digest(stmt["subject"])
    for e in stmt["subject"]:
        assert e["digest"]["sha256"] == cc.sha256_file(tmp_path / e["name"])
    assert not (tmp_path / (cc.CREDENTIAL_FILE_NAME + ".minisig")).exists()
    # SHA256SUMS: GNU format, its SHA-256 is the inputs_digest
    sums = (tmp_path / cc.SUMS_FILE_NAME).read_bytes()
    assert hashlib.sha256(sums).hexdigest() == cred["inputs_digest"]
    assert b"  case.json\n" in sums
    assert js.name == "case.json"


def test_digest_order_independent() -> None:
    a = [
        {"name": "x", "digest": {"sha256": "1"}},
        {"name": "y", "digest": {"sha256": "2"}},
    ]
    assert cc.inputs_digest(a) == cc.inputs_digest(list(reversed(a)))
    assert cc.inputs_digest(a) != cc.inputs_digest(
        [{"name": "x", "digest": {"sha256": "3"}}, a[1]]
    )
    assert cc.sums_text([("b", "2"), ("a", "1")]) == "1  a\n2  b\n"
    assert cc.sums_safe_path("a/b.csv")
    for bad in ("", "/abs", "../x", "a//b", "a\\b", "a\nb"):
        assert not cc.sums_safe_path(bad)


def test_no_case_credential(tmp_path: Path) -> None:
    parser = argparse.ArgumentParser()
    cc.add_case_credential_arguments(parser)
    args = parser.parse_args(["--no-case-credential", "--author", "Ana"])
    cc.configure(args)
    assert cc.settings().author == "Ana"
    _make_case(tmp_path)
    assert not (tmp_path / cc.CREDENTIAL_FILE_NAME).exists()
    with pytest.raises(TypeError):
        cc.configure(None, bogus=1)


def test_write_planning_credential_false(tmp_path: Path) -> None:
    write_planning(CASE, tmp_path / "c.json", credential=False)
    assert not (tmp_path / cc.CREDENTIAL_FILE_NAME).exists()


def test_signed_by_converter(tmp_path: Path) -> None:
    secret, trust = _keys(tmp_path)
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    _make_case(case_dir, sign_key=str(secret))
    cred_path = case_dir / cc.CREDENTIAL_FILE_NAME
    doc = json.loads(cred_path.read_text(encoding="utf-8"))["predicate"]
    assert doc["status"] == "certified"
    assert doc["certification"]["level"] == "converter"
    r = _case.verify_credential(cred_path, _case.load_trust_dir(trust))
    assert r.trusted, r.all_problems
    assert r.signature_state == "verified"
    assert r.files_verified == 3
    # SHA256SUMS signed with the same key
    sums = case_dir / cc.SUMS_FILE_NAME
    sig = _case.check_signature(
        sums.read_bytes(),
        Path(str(sums) + ".minisig"),
        _case.load_trust_dir(trust),
    )
    assert sig.ok


def test_referenced_files_and_cuts(tmp_path: Path) -> None:
    (tmp_path / "uc.pampl").write_text("constraint x: 1 <= 2;\n", encoding="utf-8")
    cuts = tmp_path / "input" / "cuts.csv"
    cuts.parent.mkdir(parents=True)
    cuts.write_text("scene,rhs\n1,0\n", encoding="utf-8")
    (tmp_path / "input" / "cuts.csv.manifest.json").write_bytes(
        json.dumps({"payload": {"canonical_sha256": "a" * 64}}).encode()
    )
    planning = json.loads(json.dumps(CASE))
    planning["system"]["user_constraint_file"] = "uc.pampl"
    planning["system"]["future_cost_array"] = [{"uid": 1, "cuts_file": "cuts.csv"}]
    js = tmp_path / "case.json"
    js.write_text(json.dumps(planning), encoding="utf-8")
    cred = cc.build_credential(js, tool="t", version="v", author="a")["predicate"]
    roles = {e["path"]: e["role"] for e in cred["inputs"]}
    assert roles["uc.pampl"] == "pampl"
    assert roles["input/cuts.csv"] == "boundary_cuts"
    assert roles["input/cuts.csv.manifest.json"] == "system_file"
    assert cred["cuts"] == [
        {
            "cut_manifest_id": cc.sha256_file(
                tmp_path / "input" / "cuts.csv.manifest.json"
            ),
            "payload_sha256": "a" * 64,
            "path": "input/cuts.csv",
        }
    ]


def test_source_hash_and_defaults(tmp_path: Path) -> None:
    a = tmp_path / "a.dat"
    a.write_text("1", encoding="utf-8")
    b = tmp_path / "b.dat"
    b.write_text("2", encoding="utf-8")
    assert cc.source_hash([a, b]) == cc.source_hash([b, a])
    assert cc.source_hash([a], tmp_path) == cc.source_hash([a])
    author = cc.default_author()
    assert author and "@" not in author
    assert cc.tool_version("1.0").startswith("1.0")
    assert cc.tool_version()


# ─── verify / inspect / certify ─────────────────────────────────────────


def test_verify_detects_tampering(tmp_path: Path) -> None:
    _make_case(tmp_path)
    cred = tmp_path / cc.CREDENTIAL_FILE_NAME
    r = _case.verify_credential(cred, [])
    assert r.integrity_ok and not r.trusted
    assert r.signature_state == "unsigned"
    (tmp_path / "input" / "Demand" / "lmax.csv").write_text(
        "stage,block,uid,value\n1,1,1,51\n", encoding="utf-8"
    )
    r = _case.verify_credential(cred, [])
    assert not r.integrity_ok
    assert any("lmax.csv was modified" in p for p in r.problems)
    light = _case.verify_credential(cred, [], light=True)
    assert light.integrity_ok
    assert light.tables_skipped == 1
    (tmp_path / "input" / "Demand" / "lmax.csv").unlink()
    assert any("missing" in p for p in _case.verify_credential(cred, []).problems)


def test_verify_expired_digest_and_format(tmp_path: Path) -> None:
    _make_case(tmp_path, expires_at="2000-01-01T00:00:00Z")
    cred = tmp_path / cc.CREDENTIAL_FILE_NAME
    r = _case.verify_credential(cred, [])
    assert any("expired" in p for p in r.problems)
    doc = json.loads(cred.read_text(encoding="utf-8"))
    doc["predicate"]["inputs_digest"] = "0" * 64
    cred.write_text(json.dumps(doc), encoding="utf-8")
    assert any("inputs_digest" in p for p in _case.verify_credential(cred, []).problems)
    cred.write_text("{not json", encoding="utf-8")
    with pytest.raises(_case.CredentialError):
        _case.load_credential(cred)
    cred.write_text(json.dumps({"format": "x"}), encoding="utf-8")
    with pytest.raises(_case.CredentialError):
        _case.load_credential(cred)
    doc["predicate"]["format_version"] = 9
    cred.write_text(json.dumps(doc), encoding="utf-8")
    with pytest.raises(_case.CredentialError):
        _case.load_credential(cred)
    doc["predicate"]["format_version"] = 1
    doc["subject"] = {}
    cred.write_text(json.dumps(doc), encoding="utf-8")
    with pytest.raises(_case.CredentialError):
        _case.load_credential(cred)
    with pytest.raises(_case.CredentialError):
        _case.load_credential(tmp_path / "missing.json")


def test_unknown_key_and_tampered_credential(tmp_path: Path) -> None:
    secret, trust = _keys(tmp_path)
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    _make_case(case_dir, sign_key=str(secret))
    cred = case_dir / cc.CREDENTIAL_FILE_NAME
    other_trust = tmp_path / "other"
    other_trust.mkdir()
    write_keypair(generate_keypair(), tmp_path / "o.key", other_trust / "o.pub")
    r = _case.verify_credential(cred, _case.load_trust_dir(other_trust))
    assert not r.signature_ok
    assert r.integrity_ok
    assert not r.trusted
    assert r.signature_state == "untrusted"
    r = _case.verify_credential(cred, [])
    assert "not in the trust dir" in r.sig.problem
    # revoked key
    (trust / "revoked.list").write_text(
        f"# test\n{r.key_id} 2026-01-01 lost\n", encoding="utf-8"
    )
    r = _case.verify_credential(cred, _case.load_trust_dir(trust))
    assert not r.trusted and r.integrity_ok
    assert "revoked" in r.sig.problem
    (trust / "revoked.list").unlink()
    cred.write_text(
        cred.read_text(encoding="utf-8").replace("tester", "forger"), encoding="utf-8"
    )
    r = _case.verify_credential(cred, _case.load_trust_dir(trust))
    assert r.signature_state == "invalid"
    assert not r.integrity_ok
    # unparsable signature
    Path(str(cred) + ".minisig").write_text("garbage\n", encoding="utf-8")
    assert _case.verify_credential(cred, []).sig.broken
    # unreadable trusted key
    (trust / "bad.pub").write_text("not a key\n", encoding="utf-8")
    with pytest.raises(_case.CredentialError):
        _case.load_trust_dir(trust)


def test_cli_verify_exit_codes(tmp_path: Path, capsys: Any) -> None:
    secret, trust = _keys(tmp_path)
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    js = _make_case(case_dir)
    # unsigned: integrity ok -> 0, strict -> 1
    assert _case.main(["verify", str(js), "--trust-dir", str(trust)]) == 0
    assert _case.main(["verify", str(js), "--trust-dir", str(trust), "--strict"]) == 1
    assert _case.main(["certify", str(js), "--key", str(secret)]) == 0
    assert (
        _case.main(["verify", str(case_dir), "--trust-dir", str(trust), "--strict"])
        == 0
    )
    # the gtopt_check_fingerprint twin
    assert (
        fp_main(["case", "verify", str(js), "--trust-dir", str(trust), "--strict"]) == 0
    )
    (case_dir / "input" / "Demand" / "lmax.csv").write_text("x\n", encoding="utf-8")
    assert _case.main(["verify", str(js), "--trust-dir", str(trust)]) == 1
    assert (
        _case.main(
            ["verify", str(js), "--trust-dir", str(trust), "--light", "--strict"]
        )
        == 0
    )
    assert _case.main(["verify", str(tmp_path / "nope")]) == 2
    assert _case.main(["verify", str(tmp_path / "nope"), "--json"]) == 2
    out = capsys.readouterr().out
    assert "OK:" in out and "FAIL:" in out and "hint:" in out
    assert _case.main(["verify", str(js), "--json", "--trust-dir", str(trust)]) == 1
    rep = json.loads(capsys.readouterr().out)
    assert rep["verdict"] == "FAIL" and rep["kind"] == "case"


def test_certify_update_round_trip(tmp_path: Path, capsys: Any) -> None:
    secret, trust = _keys(tmp_path)
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    js = _make_case(case_dir)
    table = case_dir / "input" / "Demand" / "lmax.csv"
    table.write_text("stage,block,uid,value\n1,1,1,52\n", encoding="utf-8")
    # refuses to sign a case that no longer matches
    assert _case.main(["certify", str(js), "--key", str(secret)]) == 1
    assert "refusing to certify" in capsys.readouterr().out
    assert (
        _case.main(
            [
                "certify",
                str(js),
                "--key",
                str(secret),
                "--update",
                "--author",
                "Reviewer",
                "--expires-at",
                "2999-01-01T00:00:00Z",
            ]
        )
        == 0
    )
    cred = case_dir / cc.CREDENTIAL_FILE_NAME
    doc = json.loads(cred.read_text(encoding="utf-8"))["predicate"]
    assert doc["producer"]["tool"] == "unit"  # kept
    assert doc["producer"]["author"] == "tester"  # kept
    assert doc["producer"]["edited_by"] == "Reviewer"
    assert doc["producer"]["edited_at"]
    assert doc["expires_at"] == "2999-01-01T00:00:00Z"
    assert doc["certification"]["level"] == "reviewed"
    r = _case.verify_credential(cred, _case.load_trust_dir(trust))
    assert r.trusted, r.problems
    assert _case.main(["inspect", str(cred)]) == 0
    out = capsys.readouterr().out
    assert "edited" in out and "Reviewer" in out
    assert _case.main(["inspect", str(cred), "--json"]) == 0
    assert (
        json.loads(capsys.readouterr().out)["predicate"]["format"]
        == cc.CREDENTIAL_FORMAT
    )
    assert _case.main(["inspect", str(tmp_path / "none")]) == 2


def test_certify_without_credential(tmp_path: Path) -> None:
    js = tmp_path / "case.json"
    js.write_text(json.dumps(CASE), encoding="utf-8")
    path = _case.certify(js, None, author="me")
    doc = json.loads(path.read_text(encoding="utf-8"))["predicate"]
    assert doc["producer"]["tool"] == "gtopt-case"
    assert doc["status"] == "uncertified"
    with pytest.raises(_case.CredentialError):
        _case.certify(tmp_path / "empty_dir_cred.cred.json", None)
    assert _case.main(["certify", str(tmp_path / "x.cred.json")]) == 1


def test_certify_pins_manifest_and_cuts(tmp_path: Path) -> None:
    js = _make_case(tmp_path)
    manifest = tmp_path / "gtopt_manifest.json"
    manifest.write_text(
        json.dumps(
            {
                "options": {
                    "demand_fail_cost": 1000,
                    "scale_objective": 1.5,
                    "output_directory": "/somewhere/out",
                    "solver_options": {"threads": 8},
                    "integrity_options": {"output_cert": "on"},
                },
                "fingerprints": [
                    {
                        "scene_uid": 1,
                        "phase_uid": 1,
                        "hashes": {
                            "level": 2,
                            "structural": "s" * 64,
                            "values_exact": "e" * 64,
                        },
                    }
                ],
            }
        ),
        encoding="utf-8",
    )
    cuts = tmp_path / "bc.csv"
    cuts.write_text("scene,rhs\n1,1\n", encoding="utf-8")
    path = _case.certify(js, None, from_manifest=manifest, allow_cuts=[str(cuts)])
    doc = json.loads(path.read_text(encoding="utf-8"))["predicate"]
    assert (
        doc["case"]["model_options_sha256"]
        == hashlib.sha256(
            b'{"demand_fail_cost":1000,"scale_objective":1.5,"solver_options":{}}'
        ).hexdigest()
    )
    assert doc["lp_fingerprint"]["level"] == 2
    assert doc["lp_fingerprint"]["cells"][0]["values_exact"] == "e" * 64
    assert len(doc["cuts"]) == 1
    assert len(doc["cuts"][0]["payload_sha256"]) == 64


def test_resolve_credential_path(tmp_path: Path) -> None:
    assert _case.resolve_credential_path(tmp_path) == tmp_path / "gtopt_case.cred.json"
    assert _case.resolve_credential_path(tmp_path / "a.json") == (
        tmp_path / "gtopt_case.cred.json"
    )
    assert _case.resolve_credential_path(tmp_path / "x.cred.json") == (
        tmp_path / "x.cred.json"
    )


def test_fingerprint_cell(tmp_path: Path) -> None:
    f = tmp_path / "lp_fingerprint_scene_1_phase_1.json"
    f.write_text(
        json.dumps(
            {
                "scene_uid": 1,
                "phase_uid": 1,
                "structural": {"hash": "s"},
                "values": {
                    "exact": "e",
                    "rounded": "r",
                    "classes": [{"class": "Generator", "exact": "g"}],
                },
            }
        ),
        encoding="utf-8",
    )
    cell = _case.fingerprint_cell(f)
    assert cell["classes"] == {"Generator": "g"}
    assert cell["values_exact"] == "e"


# ─── gtopt end to end ───────────────────────────────────────────────────


@pytest.fixture(name="gtopt_bin")
def _gtopt_bin() -> str:
    """The compiled gtopt (``GTOPT_BIN``, else the in-tree build)."""
    env_bin = os.environ.get("GTOPT_BIN")
    cand = Path(__file__).resolve().parents[3] / "build" / "standalone" / "gtopt"
    found = env_bin if env_bin and Path(env_bin).exists() else None
    if found is None and cand.exists():
        found = str(cand)
    if found is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    return str(found)


def _gtopt(gtopt_bin: str, *args: str, env: dict[str, str] | None = None) -> Any:
    return subprocess.run(
        [gtopt_bin, *args],
        capture_output=True,
        text=True,
        check=False,
        env={**os.environ, **(env or {})},
    )


@pytest.mark.integration
def test_e2e_gtopt_strict(tmp_path: Path, gtopt_bin: str) -> None:
    secret, trust = _keys(tmp_path)
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    js = _make_case(case_dir, sign_key=str(secret))
    env = {"GTOPT_CASE_TRUST_DIR": str(trust), "GTOPT_SECURITY_CHECKS": "full"}
    out = tmp_path / "out"
    ok = _gtopt(
        gtopt_bin,
        str(js),
        "--input-verify",
        "strict",
        "--set",
        f"output_directory={out}",
        env=env,
    )
    assert ok.returncode == 0, ok.stdout + ok.stderr
    (case_dir / "input" / "Demand" / "lmax.csv").write_text(
        "stage,block,uid,value\n1,1,1,60\n", encoding="utf-8"
    )
    bad = _gtopt(
        gtopt_bin,
        str(js),
        "--input-verify",
        "strict",
        "--set",
        f"output_directory={out}",
        env=env,
    )
    assert bad.returncode == 2
    assert "lmax.csv was modified" in bad.stdout + bad.stderr


@pytest.mark.integration
def test_e2e_certify_lp_only(tmp_path: Path, gtopt_bin: str) -> None:
    secret, trust = _keys(tmp_path)
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    js = _make_case(case_dir)
    rc = _case.main(
        ["certify", str(js), "--key", str(secret), "--lp-only", "--gtopt", gtopt_bin]
    )
    assert rc == 0
    doc = json.loads((case_dir / cc.CREDENTIAL_FILE_NAME).read_text(encoding="utf-8"))
    cells = doc["predicate"]["lp_fingerprint"]["cells"]
    assert cells and cells[0]["classes"] and cells[0]["reference"]
    env = {"GTOPT_CASE_TRUST_DIR": str(trust), "GTOPT_SECURITY_CHECKS": "light"}
    out = tmp_path / "out"
    ok = _gtopt(
        gtopt_bin,
        str(js),
        "--input-verify",
        "strict",
        "--set",
        f"output_directory={out}",
        env=env,
    )
    assert ok.returncode == 0, ok.stdout + ok.stderr
    (case_dir / "input" / "Demand" / "lmax.csv").write_text(
        "stage,block,uid,value\n1,1,1,55\n", encoding="utf-8"
    )
    bad = _gtopt(
        gtopt_bin,
        str(js),
        "--input-verify",
        "strict",
        "--set",
        f"output_directory={out}",
        env=env,
    )
    assert bad.returncode != 0
    assert "Demand uid=1" in bad.stdout + bad.stderr


# ─── output certificate ─────────────────────────────────────────────────


def _vectors() -> Any:
    """The published test-vector generator (tools/make_certification_vectors.py)."""
    import importlib.util  # pylint: disable=import-outside-toplevel

    path = (
        Path(__file__).resolve().parents[3] / "tools" / "make_certification_vectors.py"
    )
    spec = importlib.util.spec_from_file_location("make_certification_vectors", path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_verify_output(tmp_path: Path, capsys: Any) -> None:
    gen = _vectors()
    gen.generate(tmp_path / "v")
    trust = tmp_path / "v" / "trust"
    out = tmp_path / "v" / "vectors" / "output_signed" / "output"
    r = _case.verify_output(out, _case.load_output_trust_dir(trust))
    assert r.trusted, r.problems + r.signature_problems
    assert r.files_verified == 2 and r.files_skipped == 1
    assert r.credential_checked
    assert _case.main(["verify", str(out), "--trust-dir", str(trust), "--strict"]) == 0
    assert "outputs signed by key" in capsys.readouterr().out
    # run key: integrity only
    run = tmp_path / "v" / "vectors" / "output_run_key" / "output"
    r = _case.verify_output(run, _case.load_output_trust_dir(trust))
    assert r.integrity_ok and not r.trusted and r.sig.self_signed
    assert r.sig.state == "run-key"
    assert _case.main(["verify", str(run), "--trust-dir", str(trust)]) == 0
    assert _case.main(["verify", str(run), "--trust-dir", str(trust), "--strict"]) == 1
    assert "integrity only" in capsys.readouterr().out
    # tampered output / certificate / options / credential link
    for name, needle in (
        ("output_tampered_output", "was modified"),
        ("output_tampered_cert", "signature"),
        ("output_options_mismatch", "options_sha256"),
        ("output_credential_changed", "changed since the run"),
    ):
        d = tmp_path / "v" / "vectors" / name / "output"
        r = _case.verify_output(d, _case.load_output_trust_dir(trust))
        assert not r.integrity_ok, name
        assert any(needle in p for p in r.problems + r.signature_problems), name
    # missing output, SHA256SUMS mismatch, digest mismatch, unsigned
    out2 = tmp_path / "v" / "vectors" / "output_unsigned" / "output"
    r = _case.verify_output(out2, _case.TrustStore())
    assert r.integrity_ok and r.sig.state == "unsigned"
    (out2 / cc.SUMS_FILE_NAME).write_text("x\n", encoding="utf-8")
    assert any("SHA256SUMS" in p for p in _case.verify_output(out2, []).problems)
    (out2 / "solution.csv").unlink()
    assert any("missing" in p for p in _case.verify_output(out2, []).problems)
    cert = out2 / _case.CERT_FILE_NAME
    doc = json.loads(cert.read_text(encoding="utf-8"))
    doc["predicate"]["outputs"]["outputs_digest"] = "0"
    doc["subject"].append({"name": "../escape", "digest": {"sha256": "0"}})
    cert.write_text(json.dumps(doc), encoding="utf-8")
    probs = _case.verify_output(cert, []).problems
    assert any("outputs_digest" in p for p in probs)
    assert any("escapes" in p for p in probs)
    assert _case.main(["inspect", str(out)]) == 0
    assert "gtopt" in capsys.readouterr().out
    cert.write_text("{}", encoding="utf-8")
    assert _case.main(["verify", str(out2)]) == 2
    assert _case.main(["inspect", str(out2)]) == 2
    capsys.readouterr()


def test_detect_kind_and_keygen(tmp_path: Path, capsys: Any, monkeypatch: Any) -> None:
    assert _case.detect_kind(tmp_path) == "unknown"
    assert _case.detect_kind(tmp_path / "x.cert.json") == "output"
    assert _case.detect_kind(tmp_path / "x.cred.json") == "case"
    assert _case.detect_kind(tmp_path / "c.json") == "case"
    assert _case.detect_kind(tmp_path / "c.txt") == "unknown"
    (tmp_path / "cuts.csv").write_text("x\n", encoding="utf-8")
    (tmp_path / "cuts.csv.manifest.json").write_text("{}", encoding="utf-8")
    assert _case.detect_kind(tmp_path / "cuts.csv") == "cut"
    assert _case.detect_kind(tmp_path / "cuts.csv.manifest.json") == "cut"
    assert _case.main(["verify", str(tmp_path / "cuts.csv")]) == 1
    assert "cut file" in capsys.readouterr().out
    assert _case.main(["verify", str(tmp_path / "c.txt")]) == 2
    monkeypatch.setenv("GTOPT_KEY_DIR", str(tmp_path / "keys"))
    assert _case.main(["keygen", "mine"]) == 0
    out = capsys.readouterr().out
    assert "mine.key" in out and "mine.pub" in out
    assert (tmp_path / "keys" / "mine.key").is_file()
    assert _case.main(["keygen", "mine"]) == 1
    capsys.readouterr()
    monkeypatch.delenv("GTOPT_KEY_DIR")
    assert _case.default_key_dir().name == "keys"


@pytest.mark.integration
def test_e2e_output_cert(tmp_path: Path, gtopt_bin: str) -> None:
    secret, trust = _keys(tmp_path)
    case_dir = tmp_path / "case"
    case_dir.mkdir()
    js = _make_case(case_dir, sign_key=str(secret))
    out = tmp_path / "out"
    res = _gtopt(
        gtopt_bin,
        str(js),
        "--input-verify",
        "strict",
        "--output-cert",
        "on",
        "--set",
        f"output_directory={out}",
        "--set",
        f"integrity_options.output_sign_key={secret}",
        env={"GTOPT_CASE_TRUST_DIR": str(trust), "GTOPT_SECURITY_CHECKS": "full"},
    )
    assert res.returncode == 0, res.stdout + res.stderr
    r = _case.verify_output(out, _case.load_output_trust_dir(trust))
    assert r.trusted, r.problems + r.signature_problems
    creds = r.doc["predicate"]["inputs"]["case_credentials"]
    assert creds and creds[0]["signature"] == "verified"
    target = next(
        p
        for p in out.rglob("*")
        if p.is_file() and p.suffix in (".parquet", ".csv") and p.name != "solution.csv"
    )
    target.write_bytes(target.read_bytes() + b"x")
    assert _case.main(["verify", str(out), "--trust-dir", str(trust), "--strict"]) == 1
