# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Run-policy rules for the case credential and the cut-file unit check.

* ``integrity.min_input_verify`` and ``case_signing_keys``: format,
  rules, manifest facts, draft, CLI (twin of
  ``test/source/test_run_policy_case_keys.cpp``);
* ``predicate.state_variables``: writer, ``certify``, and the cut-file
  state-unit check (twin of ``test/source/test_case_credential_units.cpp``).

Every key is generated per test; no real key is involved.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
from pathlib import Path
from typing import Any

import pytest
from nacl.signing import SigningKey

from gtopt_check_fingerprint import _case
from gtopt_check_fingerprint._cli import main as fp_main
from gtopt_check_fingerprint._minisign import parse_public_keys
from gtopt_check_fingerprint._policy import (
    PolicyError,
    RunFacts,
    check_run,
    draft_policy,
    evaluate,
    facts_from_manifest,
    key_line,
    parse_policy,
)
from gtopt_shared import case_credential as cc


class _Key:
    """A throw-away minisign-format key pair (test only)."""

    def __init__(self) -> None:
        self.sk = SigningKey.generate()
        self.key_id = os.urandom(8)

    @property
    def key_id_hex(self) -> str:
        return self.key_id[::-1].hex().upper()

    @property
    def line(self) -> str:
        raw = b"Ed" + self.key_id + bytes(self.sk.verify_key)
        return base64.b64encode(raw).decode()

    def public_text(self) -> str:
        return (
            f"untrusted comment: minisign public key {self.key_id_hex}\n{self.line}\n"
        )

    def sign(self, message: bytes, comment: str = "test") -> str:
        sig = self.sk.sign(hashlib.blake2b(message, digest_size=64).digest()).signature
        glob = self.sk.sign(sig + comment.encode()).signature
        return (
            "untrusted comment: signature from minisign secret key\n"
            + base64.b64encode(b"ED" + self.key_id + sig).decode()
            + f"\ntrusted comment: {comment}\n"
            + base64.b64encode(glob).decode()
            + "\n"
        )


def _doc(**extra: Any) -> dict[str, Any]:
    doc: dict[str, Any] = {"format": "gtopt-policy", "version": 1, "policy_id": "p"}
    doc.update(extra)
    return doc


def _cred(key: _Key | None, state: str = "verified") -> dict[str, Any]:
    return {
        "path": "/case/gtopt_case.cred.json",
        "signature": state,
        "key_id": key.key_id_hex if key else "",
        "signer_public_key": key.line if key and state == "verified" else "",
    }


# ── policy format ────────────────────────────────────────────────────────


def test_parse_round_trip_of_the_new_members() -> None:
    a, b = _Key(), _Key()
    p = parse_policy(json.dumps(_doc()))
    assert p.min_input_verify is None and not p.case_signing_keys
    doc = _doc(
        integrity={"min_input_verify": "strict"},
        case_signing_keys=[a.line, b.line],
    )
    p = parse_policy(json.dumps(doc))
    assert p.min_input_verify == "strict"
    assert p.case_signing_keys == [a.line, b.line]
    # canonical form survives a second round
    again = parse_policy(json.dumps(_doc(case_signing_keys=p.case_signing_keys)))
    assert again.case_signing_keys == p.case_signing_keys
    assert key_line(parse_public_keys(a.public_text())[0]) == a.line


@pytest.mark.parametrize(
    ("extra", "msg"),
    [
        ({"integrity": {"min_input_verify": "hard"}}, "min_input_verify must be"),
        ({"integrity": {"min_input_verify": 2}}, "must be a string"),
        ({"case_signing_keys": "RWQ"}, "array of minisign public keys"),
        ({"case_signing_keys": []}, "at least one key"),
        ({"case_signing_keys": ["not-a-key"]}, "is not a minisign public key"),
        ({"case_signing_keys": [1]}, "must be a string"),
        ({"case_signing_keys": ["untrusted comment: x"]}, "key line"),
        ({"case_signing_key": []}, "unknown member 'case_signing_key'"),
    ],
)
def test_parse_is_strict(extra: dict[str, Any], msg: str) -> None:
    with pytest.raises(PolicyError, match=msg):
        parse_policy(json.dumps(_doc(**extra)))


# ── rules ────────────────────────────────────────────────────────────────


def test_min_input_verify_rule() -> None:
    strict = parse_policy(json.dumps(_doc(integrity={"min_input_verify": "strict"})))
    warn = parse_policy(json.dumps(_doc(integrity={"min_input_verify": "warn"})))
    assert not evaluate(strict, RunFacts(input_verify="strict"))
    out = evaluate(strict, RunFacts(input_verify="warn"))
    assert len(out) == 1
    assert out[0].startswith(
        "integrity.min_input_verify: run policy requires input_verify=strict, got warn"
    )
    assert not evaluate(warn, RunFacts(input_verify="warn"))
    assert not evaluate(warn, RunFacts(input_verify="strict"))
    assert "or stricter, got off" in evaluate(warn, RunFacts(input_verify="off"))[0]
    assert evaluate(warn, RunFacts(input_verify="paranoid"))
    assert not evaluate(strict, RunFacts())  # unknown: skipped


def test_case_signing_keys_rule() -> None:
    pinned, other = _Key(), _Key()
    policy = parse_policy(json.dumps(_doc(case_signing_keys=[pinned.line])))

    def run(*creds: dict[str, Any], mode: str = "warn") -> list[str]:
        return evaluate(
            policy, RunFacts(input_verify=mode, case_credentials=list(creds))
        )

    assert not run(_cred(pinned))
    out = run(_cred(pinned), _cred(other))
    assert len(out) == 1 and "does not pin" in out[0] and other.key_id_hex in out[0]
    same_id = dict(_cred(pinned), signer_public_key=other.line)
    assert "does not pin" in run(same_id)[0]
    assert "is unsigned" in run(_cred(None, "unsigned"))[0]
    assert "is invalid (key" in run(_cred(pinned, "invalid"))[0]
    assert "no case credential" in run(_cred(None, "no-credential"))[0]
    assert "input_verify=off" in run(mode="off")[0]
    assert not evaluate(policy, RunFacts())
    assert not evaluate(
        parse_policy(json.dumps(_doc())), RunFacts(case_credentials=[_cred(other)])
    )


# ── manifest facts, check, draft, CLI ────────────────────────────────────


def _manifest(tmp: Path, creds: list[dict[str, Any]] | None, mode: str | None) -> Path:
    integrity: dict[str, Any] = {"fingerprint_level": 0}
    if mode is not None:
        integrity["input_verify"] = mode
    data: dict[str, Any] = {
        "format": "gtopt-run-manifest",
        "version": 1,
        "manifest_id": "m1",
        "status": "optimal",
        "written_at": "2029-01-01T00:00:00Z",
        "options": {"integrity_options": integrity},
        "inputs": [],
        "process_inputs": [],
    }
    if creds is not None:
        data["case_credential"] = {"mode": mode or "warn", "credentials": creds}
    path = tmp / "gtopt_manifest.json"
    path.write_text(json.dumps(data), encoding="utf-8")
    return path


def test_facts_from_manifest(tmp_path: Path) -> None:
    key = _Key()
    facts = facts_from_manifest(json.loads(_manifest(tmp_path, None, None).read_text()))
    assert facts.input_verify == "warn"  # gtopt's default
    assert facts.case_credentials is None
    data = json.loads(_manifest(tmp_path, [_cred(key), "junk"], "strict").read_text())  # type: ignore[list-item]
    facts = facts_from_manifest(data)
    assert facts.input_verify == "strict"
    assert facts.case_credentials == [_cred(key)]


def test_draft_and_check(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    pinned, other, approver = _Key(), _Key(), _Key()
    m = _manifest(tmp_path, [_cred(pinned)], "strict")
    doc = draft_policy(m, "d", min_input_verify="strict", pin_case_keys=True)
    assert doc["integrity"] == {
        "min_fingerprint_level": 0,
        "min_input_verify": "strict",
    }
    assert doc["case_signing_keys"] == [pinned.line]
    policy = parse_policy(json.dumps(doc))
    assert not evaluate(policy, facts_from_manifest(json.loads(m.read_text())))

    unsigned = _manifest(tmp_path, [_cred(None, "unsigned")], "warn")
    with pytest.raises(PolicyError, match="no signed case credential"):
        draft_policy(unsigned, "d", pin_case_keys=True)

    # check_run on a run signed by another (trusted) key: refused
    pol = tmp_path / "policy.json"
    data = (json.dumps(doc) + "\n").encode()
    pol.write_bytes(data)
    (tmp_path / "policy.json.minisig").write_text(approver.sign(data))
    keys = parse_public_keys(approver.public_text())
    other_run = _manifest(tmp_path, [_cred(other)], "warn")
    findings = check_run(pol, other_run, keys).findings
    assert any("does not pin" in f for f in findings)
    assert any("got warn" in f for f in findings)

    # CLI: policy init with the new flags
    out = tmp_path / "draft.json"
    m = _manifest(tmp_path, [_cred(pinned)], "strict")
    rc = fp_main(
        [
            "policy",
            "init",
            "--from-manifest",
            str(m),
            "--policy-id",
            "cli",
            "--min-input-verify",
            "strict",
            "--pin-case-keys",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    drafted = json.loads(out.read_text())
    assert drafted["case_signing_keys"] == [pinned.line]
    m = _manifest(tmp_path, [], "warn")
    assert (
        fp_main(
            [
                "policy",
                "init",
                "--from-manifest",
                str(m),
                "--policy-id",
                "x",
                "--pin-case-keys",
            ]
        )
        == 2
    )
    assert "no signed case credential" in capsys.readouterr().err


# ── credential state units ───────────────────────────────────────────────


PLANNING: dict[str, Any] = {
    "system": {
        "name": "units",
        "reservoir_array": [{"uid": 1, "name": "rsv1"}, {"uid": 2}],
        "volume_right_array": [{"uid": 3, "name": "vr"}],
        "battery_array": [{"uid": 4, "name": "bat1"}],
        "generator_array": [{"uid": 5, "name": "g"}],
    }
}


def test_state_variables_writer(tmp_path: Path) -> None:
    states = cc.state_variables(PLANNING)
    assert [(s["class"], s["name"], s["unit"]) for s in states] == [
        ("Reservoir", "rsv1", "hm3"),
        ("VolumeRight", "vr", "hm3"),
        ("Battery", "bat1", "MWh"),
    ]
    assert all(s["attribute"] == "efin" for s in states)
    assert not cc.state_variables({})
    assert not cc.state_variables({"system": []})
    js = tmp_path / "case.json"
    js.write_text(json.dumps(PLANNING), encoding="utf-8")
    pred = cc.build_credential(js, tool="t", version="v", author="a")["predicate"]
    assert pred["state_variables"] == states
    off = cc.build_credential(js, tool="t", version="v", author="a", state_units=False)
    assert "state_variables" not in off["predicate"]
    # a case without storage: no member (byte-identical to older writers)
    js.write_text(json.dumps({"system": {"name": "x"}}), encoding="utf-8")
    assert (
        "state_variables"
        not in cc.build_credential(js, tool="t", version="v", author="a")["predicate"]
    )


def test_certify_state_units(tmp_path: Path) -> None:
    js = tmp_path / "case.json"
    js.write_text(json.dumps(PLANNING), encoding="utf-8")
    path = _case.certify(js, None)
    doc, _ = _case.load_credential(path)
    assert len(doc["predicate"]["state_variables"]) == 3
    assert _case.main(["certify", str(js), "--no-state-units"]) == 0
    doc, _ = _case.load_credential(path)
    assert "state_variables" not in doc["predicate"]
    # --update without storage drops a stale list
    _case.certify(js, None)
    js.write_text(json.dumps({"system": {"name": "x"}}), encoding="utf-8")
    _case.certify(js, None, update=True)
    doc, _ = _case.load_credential(path)
    assert "state_variables" not in doc["predicate"]


def _st(cls: str, name: str, unit: str, attr: str = "efin") -> dict[str, Any]:
    return {
        "header": f"{cls}:{name}" if cls else name,
        "class": cls,
        "name": name,
        "attribute": attr,
        "state": {"unit": unit},
    }


def test_cut_unit_findings() -> None:
    pred = {"state_variables": cc.state_variables(PLANNING)}
    probs, notes = _case.cut_unit_findings(
        pred, [_st("Reservoir", "rsv1", "hm3"), _st("Battery", "bat1", "MWh")], "c"
    )
    assert not probs and not notes
    probs, _ = _case.cut_unit_findings(pred, [_st("Reservoir", "rsv1", "dam3")], "c")
    assert probs == [
        "cut file c: state Reservoir:rsv1 (efin) is in dam3, the case credential "
        "pins hm3"
    ]
    # a bare name matches; another class / attribute / name does not
    assert _case.cut_unit_findings(pred, [_st("", "rsv1", "dam3")], "c")[0]
    assert not _case.cut_unit_findings(
        pred,
        [
            _st("Battery", "rsv1", "dam3"),
            _st("Reservoir", "rsv1", "dam3", "vini"),
            _st("Reservoir", "rsv9", "dam3"),
        ],
        "c",
    )[0]
    # flat "unit" member accepted too
    flat = {"name": "rsv1", "class": "Reservoir", "unit": "Mm3"}
    assert "is in Mm3" in _case.cut_unit_findings(pred, [flat], "c")[0][0]
    probs, notes = _case.cut_unit_findings(
        pred, [_st("Reservoir", "rsv1", "unknown")], "c"
    )
    assert not probs and "declares no unit" in notes[0]
    probs, notes = _case.cut_unit_findings(pred, None, "c")
    assert not probs and "has no manifest" in notes[0]
    probs, notes = _case.cut_unit_findings({}, [_st("Reservoir", "rsv1", "dam3")], "c")
    assert not probs and "pins no state-variable units" in notes[0]
    unknown_pin = {"state_variables": [{"name": "rsv1", "unit": "unknown"}]}
    assert _case.cut_unit_findings(
        unknown_pin, [_st("Reservoir", "rsv1", "dam3")], "c"
    ) == ([], [])


def test_verify_cut_against_case(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    case = tmp_path / "case"
    case.mkdir()
    js = case / "case.json"
    js.write_text(json.dumps(PLANNING), encoding="utf-8")
    _case.certify(js, None)
    cut = tmp_path / "cuts.csv"
    cut.write_text("scene,phase,iteration,rhs,Reservoir:rsv1\n", encoding="utf-8")
    manifest = {
        "format": "gtopt-cuts-manifest",
        "format_version": 1,
        "states": [_st("Reservoir", "rsv1", "dam3")],
    }
    (tmp_path / "cuts.csv.manifest.json").write_text(
        json.dumps(manifest), encoding="utf-8"
    )
    rc = _case.main(["verify", str(cut), "--case", str(case), "--json"])
    report = json.loads(capsys.readouterr().out)
    assert rc == 1
    assert any("the case credential pins hm3" in p for p in report["problems"])
    assert report["integrity_ok"] is False
    # without --case the units are not compared
    _case.main(["verify", str(cut), "--json"])
    report = json.loads(capsys.readouterr().out)
    assert not any("pins hm3" in p for p in report["problems"])
    assert report["notes"] == []
