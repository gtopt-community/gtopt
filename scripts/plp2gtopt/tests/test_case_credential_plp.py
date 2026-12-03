# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt writes the case credential gtopt_case.cred.json."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

from gtopt_check_fingerprint import _case
from gtopt_cuts.signing import generate_keypair, write_keypair
from gtopt_shared import case_credential as cc
from plp2gtopt.main import main as plp_main
from plp2gtopt.plp2gtopt import convert_plp_case

_CASES = Path(__file__).resolve().parents[2] / "cases"


def _opts(tmp_path: Path, **extra: Any) -> dict[str, Any]:
    out_dir = tmp_path / "plp_min_hydro"
    out_dir.mkdir(parents=True, exist_ok=True)
    opts: dict[str, Any] = {
        "input_dir": _CASES / "plp_min_hydro",
        "output_dir": out_dir,
        "output_file": out_dir / "plp_min_hydro.json",
        "hydrologies": "1",
        "last_stage": -1,
        "last_time": -1,
        "compression": "snappy",
        "probability_factors": None,
        "discount_rate": 0.0,
        "management_factor": 0.0,
    }
    opts.update(extra)
    return opts


def test_plp_credential_written_and_valid(tmp_path: Path) -> None:
    opts = _opts(tmp_path, author="PLP Tester")
    convert_plp_case(opts)
    cred_path = opts["output_dir"] / cc.CREDENTIAL_FILE_NAME
    doc = json.loads(cred_path.read_text(encoding="utf-8"))["predicate"]
    assert doc["producer"]["tool"] == "plp2gtopt"
    assert doc["producer"]["author"] == "PLP Tester"
    assert doc["producer"]["version"]
    assert doc["source"]["description"] == "PLP case plp_min_hydro"
    assert len(doc["source"]["source_hash"]) == 64
    roles = {e["role"] for e in doc["inputs"]}
    assert "planning_json" in roles
    assert "input_table" in roles
    r = _case.verify_credential(cred_path, [])
    assert r.integrity_ok, r.all_problems
    assert r.signature_state == "unsigned"


def test_plp_credential_signed_and_tamper_detected(tmp_path: Path) -> None:
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, tmp_path / "k.key", trust / "k.pub")
    opts = _opts(tmp_path, case_sign_key=str(tmp_path / "k.key"))
    convert_plp_case(opts)
    cred_path = opts["output_dir"] / cc.CREDENTIAL_FILE_NAME
    r = _case.verify_credential(cred_path, _case.load_trust_dir(trust))
    assert r.trusted, r.all_problems
    table = next(opts["output_dir"].rglob("*.parquet"))
    table.write_bytes(table.read_bytes() + b"x")
    r = _case.verify_credential(cred_path, _case.load_trust_dir(trust))
    assert not r.trusted
    assert any("was modified" in p for p in r.problems)


def test_plp_no_case_credential(tmp_path: Path) -> None:
    opts = _opts(tmp_path, case_credential=False)
    convert_plp_case(opts)
    assert not (opts["output_dir"] / cc.CREDENTIAL_FILE_NAME).exists()


def test_plp_cli_flags(tmp_path: Path) -> None:
    out = tmp_path / "o"
    plp_main(
        [
            str(_CASES / "plp_min_hydro"),
            "-o",
            str(out),
            "--author",
            "CLI Author",
        ]
    )
    doc = json.loads(
        next(tmp_path.rglob(cc.CREDENTIAL_FILE_NAME)).read_text(encoding="utf-8")
    )
    assert doc["predicate"]["producer"]["author"] == "CLI Author"
