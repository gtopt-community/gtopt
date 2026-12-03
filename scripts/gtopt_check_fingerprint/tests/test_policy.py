# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Signed run policy: minisign reader, policy format, rules, run check, e2e.

Every key here is generated per test (PyNaCl, or ``minisign -G`` in a temp
dir) or is the committed TEST FIXTURE key of ``test/fixtures/minisign``
(secret half deleted).  No real key is involved.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest
from nacl.signing import SigningKey

from gtopt_check_fingerprint import _minisign
from gtopt_check_fingerprint._cli import main
from gtopt_check_fingerprint._minisign import (
    MinisignError,
    parse_public_keys,
    parse_signature,
    verify,
)
from gtopt_check_fingerprint._policy import (
    Policy,
    PolicyError,
    RunFacts,
    check_run,
    draft_policy,
    evaluate,
    facts_from_manifest,
    load_keys,
    parse_policy,
    verify_policy,
)
from gtopt_shared.gtopt_binary import find_gtopt_binary

_REPO = Path(__file__).resolve().parents[3]
_FIX = _REPO / "test" / "fixtures" / "minisign"
_FIX_KEY_ID = "BD74F9719C402B7E"
_C0 = _REPO / "cases" / "c0"
_HEX_A = "a" * 64
_HEX_B = "b" * 64


# ── TEST-ONLY signer (gtopt never signs) ─────────────────────────────────


class _TestKey:
    """A throw-away minisign-format key pair."""

    def __init__(self) -> None:
        self.sk = SigningKey.generate()
        self.key_id = os.urandom(8)

    @property
    def key_id_hex(self) -> str:
        return self.key_id[::-1].hex().upper()

    def public_text(self) -> str:
        raw = b"Ed" + self.key_id + bytes(self.sk.verify_key)
        return (
            f"untrusted comment: minisign public key {self.key_id_hex}\n"
            + base64.b64encode(raw).decode()
            + "\n"
        )

    def sign(self, message: bytes, comment: str = "test", legacy: bool = False) -> str:
        signed = (
            message if legacy else hashlib.blake2b(message, digest_size=64).digest()
        )
        sig = self.sk.sign(signed).signature
        alg = b"Ed" if legacy else b"ED"
        glob = self.sk.sign(sig + comment.encode()).signature
        return (
            "untrusted comment: signature from minisign secret key\n"
            + base64.b64encode(alg + self.key_id + sig).decode()
            + f"\ntrusted comment: {comment}\n"
            + base64.b64encode(glob).decode()
            + "\n"
        )


def _policy_doc(**extra: Any) -> dict[str, Any]:
    doc: dict[str, Any] = {"format": "gtopt-policy", "version": 1, "policy_id": "p"}
    doc.update(extra)
    return doc


def _write_signed(tmp: Path, key: _TestKey, doc: dict[str, Any]) -> Path:
    path = tmp / "policy.json"
    data = (json.dumps(doc, indent=2) + "\n").encode()
    path.write_bytes(data)
    (tmp / "policy.json.minisig").write_text(key.sign(data), encoding="utf-8")
    return path


# ── minisign ─────────────────────────────────────────────────────────────


def test_stock_minisign_fixtures_verify() -> None:
    message = (_FIX / "policy.json").read_bytes()
    keys = parse_public_keys((_FIX / "test.pub").read_text())
    assert [k.key_id_hex for k in keys] == [_FIX_KEY_ID]

    sig = parse_signature((_FIX / "policy.json.minisig").read_text())
    assert sig.prehashed
    ok = verify(message, sig, keys)
    assert (ok.key_id, ok.algorithm, ok.trusted_comment) == (
        _FIX_KEY_ID,
        "ED",
        "gtopt test fixture",
    )

    legacy = parse_signature((_FIX / "policy.json.legacy.minisig").read_text())
    assert not legacy.prehashed
    assert verify(message, legacy, keys).algorithm == "Ed"

    other = parse_public_keys((_FIX / "other.pub").read_text())
    with pytest.raises(MinisignError, match="not a trusted key"):
        verify(message, sig, other)
    with pytest.raises(MinisignError, match="verification failed"):
        verify(message + b" ", sig, keys)
    rotated = parse_public_keys(
        (_FIX / "other.pub").read_text() + (_FIX / "test.pub").read_text()
    )
    assert verify(message, sig, rotated).key_id == _FIX_KEY_ID

    text = (_FIX / "policy.json.minisig").read_text()
    tampered = parse_signature(text.replace("gtopt test", "GTOPT test"))
    with pytest.raises(MinisignError, match="trusted comment"):
        verify(message, tampered, keys)


def test_minisign_parse_errors() -> None:
    key = _TestKey()
    good = key.sign(b"m")
    lines = good.splitlines()
    assert verify(
        b"m",
        parse_signature(good.replace("\n", "\r\n")),
        [parse_public_keys(key.public_text())[0]],
    )
    cases = {
        "": "4 lines",
        "\n".join(["comment: x"] + lines[1:]): "line 1",
        "\n".join(lines[:2] + ["comment: x"] + lines[3:]): "line 3",
        "\n".join([lines[0], "AAAA"] + lines[2:]): "line 2",
        "\n".join([lines[0], "!!!"] + lines[2:]): "not base64",
        "\n".join(lines[:3] + ["AAAA"]): "line 4",
        "\n".join(
            [lines[0], base64.b64encode(b"Xd" + bytes(72)).decode()] + lines[2:]
        ): "algorithm",
    }
    for text, msg in cases.items():
        with pytest.raises(MinisignError, match=msg):
            parse_signature(text)

    with pytest.raises(MinisignError, match="no minisign public key"):
        parse_public_keys("untrusted comment: nothing\n\n")
    with pytest.raises(MinisignError, match="line 1"):
        parse_public_keys("RWQabc\n")
    bad_alg = base64.b64encode(b"XX" + bytes(40)).decode()
    with pytest.raises(MinisignError, match="algorithm"):
        parse_public_keys(bad_alg)
    with pytest.raises(MinisignError, match="trusted: none"):
        verify(b"m", parse_signature(good), [])

    forged = _TestKey()
    forged.key_id = key.key_id
    with pytest.raises(MinisignError, match="verification failed"):
        verify(
            b"m",
            parse_signature(forged.sign(b"m")),
            parse_public_keys(key.public_text()),
        )


def test_minisign_without_pynacl(monkeypatch: pytest.MonkeyPatch) -> None:
    key = _TestKey()
    monkeypatch.setitem(sys.modules, "nacl.signing", None)
    with pytest.raises(MinisignError, match="PyNaCl is required"):
        verify(
            b"m", parse_signature(key.sign(b"m")), parse_public_keys(key.public_text())
        )
    assert _minisign.key_id_hex(bytes(range(8))) == "0706050403020100"


# ── policy format ────────────────────────────────────────────────────────


def test_parse_policy_fixture_and_every_member() -> None:
    p = parse_policy((_FIX / "policy.json").read_bytes())
    assert p.policy_id == "test-fixture-policy"
    assert p.solvers == ["highs", "clp"]
    assert p.allow_test_hooks
    full = parse_policy(
        json.dumps(
            _policy_doc(
                description="d",
                expires_at="2030-01-01T00:00:00Z",
                integrity={"min_fingerprint_level": 3, "deterministic": True},
                solvers=["highs"],
                plugin_sha256=[_HEX_A],
                binary_sha256=[_HEX_B.upper()],
                input_sha256=[_HEX_A, _HEX_B],
                model_input_hash=[_HEX_B],
                options={"method": "sddp", "scale_objective": 1000, "x": False},
                limits={"max_input_files": 7, "max_input_bytes": 1e9},
                allow_test_hooks=False,
            )
        )
    )
    assert full.binary_sha256 == [_HEX_B]
    assert full.options == {"method": "sddp", "scale_objective": 1000.0, "x": False}
    assert full.min_fingerprint_level == 3 and full.require_deterministic
    assert full.max_input_files == 7 and full.max_input_bytes == 1e9


@pytest.mark.parametrize(
    ("doc", "msg"),
    [
        (_policy_doc(input_sha=[]), "unknown member 'input_sha'"),
        (_policy_doc(format="other"), "format must be"),
        (_policy_doc(version=2), "unsupported policy version"),
        ({"format": "gtopt-policy", "version": 1}, "policy_id"),
        (_policy_doc(policy_id=""), "policy_id"),
        (_policy_doc(input_sha256=["abc"]), "not a SHA-256"),
        (_policy_doc(solvers="highs"), "array"),
        (_policy_doc(solvers=[1]), "string"),
        (_policy_doc(expires_at="2030-01-01"), "expires_at"),
        (_policy_doc(integrity={"level": 1}), "integrity.level"),
        (_policy_doc(integrity={"min_fingerprint_level": 4}), "0..3"),
        (_policy_doc(integrity={"deterministic": 1}), "true or false"),
        (_policy_doc(integrity=[]), "JSON object"),
        (_policy_doc(limits={"max_input_files": -1}), "non-negative integer"),
        (_policy_doc(limits={"max_input_files": 1.5}), "non-negative integer"),
        (_policy_doc(limits={"max_input_bytes": -1}), ">= 0"),
        (_policy_doc(limits={"max_input_bytes": "1"}), "number"),
        (_policy_doc(limits={"max_input_bytes": True}), "number"),
        (_policy_doc(limits={"files": 1}), "limits.files"),
        (_policy_doc(options={"a": {"b": 1}}), "string, number or boolean"),
        (_policy_doc(options={"": 1}), "empty key"),
        (_policy_doc(allow_test_hooks="yes"), "true or false"),
        ([1, 2], "JSON object"),
        ({"format": 1}, "string"),
    ],
)
def test_parse_policy_is_strict(doc: Any, msg: str) -> None:
    with pytest.raises(PolicyError, match=msg):
        parse_policy(json.dumps(doc))


def test_parse_policy_duplicates_and_malformed() -> None:
    with pytest.raises(PolicyError, match="duplicate member 'policy_id'"):
        parse_policy(
            '{"format": "gtopt-policy", "version": 1, "policy_id": "a", '
            '"policy_id": "b"}'
        )
    with pytest.raises(PolicyError, match="malformed JSON"):
        parse_policy("{")


# ── rules ────────────────────────────────────────────────────────────────


def _compliant() -> tuple[Policy, RunFacts]:
    policy = parse_policy(
        json.dumps(
            _policy_doc(
                expires_at="2030-01-01T00:00:00Z",
                integrity={"min_fingerprint_level": 2, "deterministic": True},
                solvers=["highs"],
                plugin_sha256=[_HEX_A],
                binary_sha256=[_HEX_A],
                input_sha256=[_HEX_A],
                model_input_hash=[_HEX_A],
                options={
                    "method": "sddp",
                    "scale_objective": 1000,
                    "use_kirchhoff": True,
                    "model_options.demand_fail_cost": 1000,
                },
                limits={"max_input_files": 1, "max_input_bytes": 100},
            )
        )
    )
    facts = RunFacts(
        now_utc="2029-01-01T00:00:00Z",
        options={
            "method": "sddp",
            "scale_objective": 1000.0,
            "use_kirchhoff": True,
            "model_options": {"demand_fail_cost": 1000},
        },
        fingerprint_level=2,
        deterministic=True,
        solver="highs",
        binary_sha256=_HEX_A,
        model_input_hash=_HEX_A,
        entries=[
            {
                "role": "planning_json",
                "abs_path": "/c.json",
                "size": 10,
                "sha256": _HEX_A,
            },
            {
                "role": "solver_plugin",
                "abs_path": "/p.so",
                "sha256": _HEX_A,
                "process_scope": True,
            },
        ],
    )
    return policy, facts


@pytest.mark.parametrize(
    ("change", "rule"),
    [
        ({"now_utc": "2030-01-01T00:00:01Z"}, "expires_at"),
        ({"test_hook_vars": ["GTOPT_TEST_X"]}, "allow_test_hooks"),
        ({"fingerprint_level": 1}, "integrity.min_fingerprint_level"),
        ({"deterministic": False}, "integrity.deterministic"),
        ({"solver": "cplex"}, "solvers"),
        ({"binary_sha256": _HEX_B}, "binary_sha256"),
        ({"binary_sha256": ""}, "binary_sha256"),
        ({"model_input_hash": ""}, "model_input_hash"),
    ],
)
def test_rules_each_violation(change: dict[str, Any], rule: str) -> None:
    policy, facts = _compliant()
    assert not evaluate(policy, facts)
    for k, v in change.items():
        setattr(facts, k, v)
    assert any(v.startswith(rule) for v in evaluate(policy, facts))


def test_rules_entries_limits_options() -> None:
    policy, facts = _compliant()
    assert not evaluate(policy, RunFacts())

    facts.entries[1]["sha256"] = ""
    assert evaluate(policy, facts)[0].startswith("plugin_sha256")
    _, facts = _compliant()
    facts.entries[0]["sha256"] = _HEX_B
    assert evaluate(policy, facts)[0].startswith("input_sha256")
    _, facts = _compliant()
    facts.entries.append(dict(facts.entries[0], abs_path="/d.json"))
    assert any(v.startswith("limits.max_input_files") for v in evaluate(policy, facts))
    _, facts = _compliant()
    facts.entries[0]["size"] = 101
    assert evaluate(policy, facts)[0].startswith("limits.max_input_bytes")

    _, facts = _compliant()
    facts.options = {"method": 1, "use_kirchhoff": "true", "model_options": 3}
    found = evaluate(policy, facts)
    assert any(v.startswith("options.method: is 1") for v in found)
    assert any(v.startswith('options.use_kirchhoff: is "true"') for v in found)
    assert any(v.startswith("options.scale_objective: is unset") for v in found)
    assert any(v.startswith("options.model_options.demand_fail_cost") for v in found)
    facts.options = {
        "method": "sddp",
        "scale_objective": True,
        "use_kirchhoff": 1,
        "model_options": {"demand_fail_cost": 1000},
    }
    found = evaluate(policy, facts)
    assert {v.split(":", maxsplit=1)[0] for v in found} == {
        "options.scale_objective",
        "options.use_kirchhoff",
    }


# ── manifest facts, run check, draft ─────────────────────────────────────


def _manifest(tmp: Path, **extra: Any) -> Path:
    data: dict[str, Any] = {
        "format": "gtopt-run-manifest",
        "version": 1,
        "manifest_id": "m1",
        "status": "optimal",
        "written_at": "2029-01-01T00:00:00Z",
        "environment": {"GTOPT_SOLVER": "highs", "GTOPT_TEST_POLICY_PUBKEY_FILE": "x"},
        "solver": {"name": "highs", "version": "1.16"},
        "model_input_hash": _HEX_A,
        "inputs_digest": "",
        "options": {
            "integrity_options": {"fingerprint_level": 2, "deterministic": False},
            "method": "monolithic",
        },
        "inputs": [
            {
                "role": "planning_json",
                "path": "c.json",
                "abs_path": "/c.json",
                "variant": "",
                "size": 10,
                "sha256": _HEX_A,
            },
        ],
        "process_inputs": [
            {
                "role": "binary",
                "path": "gtopt",
                "abs_path": "/gtopt",
                "variant": "",
                "size": 1,
                "sha256": _HEX_B,
            },
            {
                "role": "solver_plugin",
                "path": "p.so",
                "abs_path": "/p.so",
                "variant": "",
                "size": 1,
                "sha256": _HEX_A,
            },
        ],
    }
    data.update(extra)
    path = tmp / "gtopt_manifest.json"
    path.write_text(json.dumps(data), encoding="utf-8")
    return path


def _policy_record(key: _TestKey, policy_path: Path, **extra: Any) -> dict[str, Any]:
    rec = {
        "policy_id": "p",
        "sha256": hashlib.sha256(policy_path.read_bytes()).hexdigest(),
        "key_id": key.key_id_hex,
        "verified": True,
        "test_hooks_compiled": True,
        "result": "pass",
        "violations": [],
    }
    rec.update(extra)
    return rec


def test_facts_from_manifest(tmp_path: Path) -> None:
    data = json.loads(_manifest(tmp_path).read_text())
    facts = facts_from_manifest(data)
    assert facts.solver == "highs"
    assert facts.binary_sha256 == _HEX_B
    assert facts.fingerprint_level == 2
    assert facts.deterministic is False
    assert not facts.test_hook_vars  # the key override is not a hook
    data["environment"]["GTOPT_TEST_FORCE_X"] = "1"
    assert facts_from_manifest(data).test_hook_vars == ["GTOPT_TEST_FORCE_X"]
    data["policy"] = {"test_hooks_compiled": False}
    assert not facts_from_manifest(data).test_hook_vars
    data["options"] = {"lp_fingerprint": True}
    assert facts_from_manifest(data).fingerprint_level == 1
    data["options"] = {"integrity_options": {"fingerprint_level": 9}}
    assert facts_from_manifest(data).fingerprint_level == 3
    data["options"] = None
    data["process_inputs"] = []
    facts = facts_from_manifest(data)
    assert facts.options is None and facts.binary_sha256 is None


def test_check_run(tmp_path: Path) -> None:
    key = _TestKey()
    keys = parse_public_keys(key.public_text())
    policy = _write_signed(
        tmp_path, key, _policy_doc(solvers=["highs"], input_sha256=[_HEX_A])
    )

    m = _manifest(tmp_path, policy=_policy_record(key, policy))
    report = check_run(policy, m, keys)
    assert report.ok, report.findings
    assert report.key_id == key.key_id_hex

    # The manifest records another policy / key / a gtopt-side violation.
    m = _manifest(
        tmp_path,
        status="policy_violation",
        policy=_policy_record(
            key,
            policy,
            sha256=_HEX_B,
            key_id="0000000000000000",
            verified=False,
            result="violated",
            violations=["solvers: solver 'x' is not allowed"],
        ),
    )
    findings = check_run(policy, m, keys).findings
    assert any("another policy" in f for f in findings)
    assert any("verified with key" in f for f in findings)
    assert any("not verified" in f for f in findings)
    assert any(f.startswith("gtopt reported:") for f in findings)
    assert any("run status policy_violation" in f for f in findings)

    m = _manifest(tmp_path, policy=_policy_record(key, policy, result="weird"))
    assert check_run(policy, m, keys).findings == ["manifest: policy result weird"]

    # No policy member: the run did not enforce it; rules still evaluated.
    m = _manifest(tmp_path, solver={"name": "cplex"})
    findings = check_run(policy, m, keys).findings
    assert findings[0].startswith("manifest: the run did not enforce")
    assert any(f.startswith("solvers") for f in findings)

    # --rehash: the recorded files do not exist here.
    m = _manifest(tmp_path, policy=_policy_record(key, policy))
    assert any(
        f.startswith("rehash:")
        for f in check_run(policy, m, keys, rehash=True).findings
    )

    # Wrong key / tampered policy: rejected.
    other = parse_public_keys(_TestKey().public_text())
    with pytest.raises(PolicyError, match="REJECTED"):
        check_run(policy, m, other)
    policy.write_bytes(policy.read_bytes() + b" ")
    with pytest.raises(PolicyError, match="verification failed"):
        verify_policy(policy, None, keys)


def test_load_keys_and_draft(tmp_path: Path) -> None:
    key = _TestKey()
    pub = tmp_path / "k.pub"
    pub.write_text(key.public_text())
    line = key.public_text().splitlines()[1]
    assert len(load_keys(pub, line)) == 2
    with pytest.raises(PolicyError, match="required"):
        load_keys(None, None)
    with pytest.raises(PolicyError, match="public key"):
        load_keys(None, "garbage")

    m = _manifest(tmp_path)
    doc = draft_policy(
        m,
        "draft",
        pin_model_input=True,
        expires_at="2030-01-01T00:00:00Z",
        description="from a run",
    )
    assert doc["solvers"] == ["highs"]
    assert doc["input_sha256"] == [_HEX_A]
    assert doc["plugin_sha256"] == [_HEX_A]
    assert doc["binary_sha256"] == [_HEX_B]
    assert doc["model_input_hash"] == [_HEX_A]
    assert doc["integrity"] == {"min_fingerprint_level": 2}
    assert doc["allow_test_hooks"] is False
    policy = parse_policy(json.dumps(doc))
    assert not evaluate(policy, facts_from_manifest(json.loads(m.read_text())))
    with pytest.raises(PolicyError, match="expires_at"):
        draft_policy(m, "x", expires_at="tomorrow")
    bare = _manifest(tmp_path, options=None, solver={}, inputs=[], process_inputs=[])
    assert draft_policy(bare, "bare") == {
        "format": "gtopt-policy",
        "version": 1,
        "policy_id": "bare",
        "allow_test_hooks": False,
    }


def test_cli_policy_commands(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    key = _TestKey()
    pub = tmp_path / "k.pub"
    pub.write_text(key.public_text())
    policy = _write_signed(tmp_path, key, _policy_doc(solvers=["highs"]))
    m = _manifest(tmp_path, policy=_policy_record(key, policy))

    assert main(["policy", "verify", str(policy), "--pubkey", str(pub)]) == 0
    assert key.key_id_hex in capsys.readouterr().out
    line = key.public_text().splitlines()[1]
    assert main(["policy", "verify", str(policy), "-P", line]) == 0
    assert (
        main(
            [
                "policy",
                "verify",
                str(policy),
                "-P",
                line,
                "--signature",
                str(tmp_path / "policy.json.minisig"),
            ]
        )
        == 0
    )
    assert (
        main(
            ["policy", "check", str(policy), "--manifest", str(m), "--pubkey", str(pub)]
        )
        == 0
    )
    assert "PASS" in capsys.readouterr().out

    m2 = _manifest(
        tmp_path, solver={"name": "cplex"}, policy=_policy_record(key, policy)
    )
    assert (
        main(["policy", "check", str(policy), "--manifest", str(m2), "-P", line]) == 1
    )
    assert "solvers" in capsys.readouterr().out

    other = tmp_path / "o.pub"
    other.write_text(_TestKey().public_text())
    assert main(["policy", "verify", str(policy), "--pubkey", str(other)]) == 1
    assert (
        main(
            [
                "policy",
                "check",
                str(policy),
                "--manifest",
                str(m),
                "--pubkey",
                str(other),
            ]
        )
        == 1
    )
    assert "REJECTED" in capsys.readouterr().out

    out = tmp_path / "draft.json"
    assert (
        main(
            [
                "policy",
                "init",
                "--from-manifest",
                str(m),
                "--policy-id",
                "d",
                "-o",
                str(out),
            ]
        )
        == 0
    )
    assert json.loads(out.read_text())["policy_id"] == "d"
    capsys.readouterr()
    assert main(["policy", "init", "--from-manifest", str(m), "--policy-id", "d"]) == 0
    assert json.loads(capsys.readouterr().out)["policy_id"] == "d"

    assert main(["policy", "keyid", str(_FIX / "test.pub")]) == 0
    assert capsys.readouterr().out.strip() == _FIX_KEY_ID
    assert main(["policy", "keyid", str(tmp_path / "missing.pub")]) == 2
    (tmp_path / "bad.pub").write_text("garbage\n")
    assert main(["policy", "keyid", str(tmp_path / "bad.pub")]) == 2
    assert (
        main(
            [
                "policy",
                "init",
                "--from-manifest",
                str(m),
                "--policy-id",
                "d",
                "--expires-at",
                "x",
            ]
        )
        == 2
    )


# ── end to end: sign, run gtopt, check ───────────────────────────────────

_NEEDS_GTOPT = pytest.mark.skipif(
    find_gtopt_binary() is None or not (_C0 / "system_c0.json").is_file(),
    reason="gtopt binary or the c0 case not available",
)


def _env(pubkey: Path) -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTOPT_TEST_")}
    env["GTOPT_TEST_POLICY_PUBKEY_FILE"] = str(pubkey)
    return env


def _run(binary: str, case_json: Path, cwd: Path, env: dict[str, str], *args: str):
    cmd = ["bash", "-c", 'ulimit -c unlimited; exec "$@"', "gtopt", binary]
    cmd += [str(case_json), *args]
    return subprocess.run(
        cmd, cwd=cwd, env=env, capture_output=True, text=True, check=False
    )


@_NEEDS_GTOPT
def test_gtopt_signed_policy_end_to_end(tmp_path: Path) -> None:
    """Approver workflow: approved run -> draft -> sign -> enforced rerun ->
    independent check; then an edited input is refused."""
    binary = find_gtopt_binary()
    assert binary is not None
    case = tmp_path / "c0"
    shutil.copytree(_C0, case, ignore=shutil.ignore_patterns("output", "*.xlsx"))
    key = _TestKey()
    pub = tmp_path / "approver.pub"
    pub.write_text(key.public_text())
    env = _env(pub)

    # 1. The reference run (manifest on), reviewed by the approver.
    ref = tmp_path / "ref"
    proc = _run(
        binary,
        case / "system_c0.json",
        tmp_path,
        env,
        "--manifest",
        "--set",
        f"output_directory={ref}",
    )
    assert proc.returncode == 0, (proc.stdout + proc.stderr)[-3000:]

    # 2. Draft a policy from it and sign it (TEST key).
    doc = draft_policy(ref / "gtopt_manifest.json", "c0-approved")
    policy = _write_signed(tmp_path, key, doc)

    # 3. The official run enforces it.
    out = tmp_path / "out"
    proc = _run(
        binary,
        case / "system_c0.json",
        tmp_path,
        env,
        "--policy",
        str(policy),
        "--set",
        f"output_directory={out}",
    )
    if "test-hook" not in (proc.stdout + proc.stderr) and proc.returncode != 0:
        pytest.skip("gtopt built without GTOPT_TEST_* hooks (no test key)")
    assert proc.returncode == 0, (proc.stdout + proc.stderr)[-3000:]
    manifest = out / "gtopt_manifest.json"
    rec = json.loads(manifest.read_text())["policy"]
    assert rec["key_id"] == key.key_id_hex
    assert rec["result"] == "pass"
    assert rec["checked"] == ["activation", "pre_solve", "final"]

    # 4. Independent check (approver key on the command line).
    keys = parse_public_keys(pub.read_text())
    report = check_run(policy, manifest, keys, rehash=True)
    assert report.ok, report.findings
    assert (
        main(
            [
                "policy",
                "check",
                str(policy),
                "--manifest",
                str(manifest),
                "--pubkey",
                str(pub),
            ]
        )
        == 0
    )

    # 5. An edited input table is refused (the policy pins input hashes).
    lmax = case / "system_c0" / "Demand" / "lmax.parquet"
    # Same values, other bytes: a codec the fixture does not use.  The
    # fixture is gzip, and a gzip rewrite by the same pyarrow version is
    # byte-identical (no edit at all).
    before = hashlib.sha256(lmax.read_bytes()).hexdigest()
    pq.write_table(pq.read_table(lmax), lmax, compression="zstd")
    assert hashlib.sha256(lmax.read_bytes()).hexdigest() != before
    bad = tmp_path / "bad"
    proc = _run(
        binary,
        case / "system_c0.json",
        tmp_path,
        env,
        "--policy",
        str(policy),
        "--set",
        f"output_directory={bad}",
    )
    assert proc.returncode != 0
    assert "input_sha256" in proc.stdout + proc.stderr
    bad_manifest = json.loads((bad / "gtopt_manifest.json").read_text())
    assert bad_manifest["status"] in ("policy_violation", "policy_rejected")

    # 6. A tampered policy is rejected before solving.
    policy.write_bytes(policy.read_bytes().replace(b"c0-approved", b"c0-approvee"))
    proc = _run(
        binary,
        case / "system_c0.json",
        tmp_path,
        env,
        "--policy",
        str(policy),
        "--set",
        f"output_directory={tmp_path / 't'}",
    )
    assert proc.returncode != 0
    assert "REJECTED" in proc.stdout + proc.stderr


@_NEEDS_GTOPT
@pytest.mark.skipif(shutil.which("minisign") is None, reason="minisign not installed")
def test_gtopt_policy_signed_with_stock_minisign(tmp_path: Path) -> None:
    """The approver signs with the stock minisign tool (throw-away key)."""
    binary = find_gtopt_binary()
    assert binary is not None
    keydir = tmp_path / "approver"
    keydir.mkdir()
    pub, sec = keydir / "test.pub", keydir / "test.key"
    subprocess.run(
        ["minisign", "-G", "-W", "-p", str(pub), "-s", str(sec)],
        check=True,
        capture_output=True,
    )
    policy = tmp_path / "policy.json"
    policy.write_text(
        json.dumps(
            _policy_doc(
                policy_id="minisign-e2e", options={"model_options.use_single_bus": True}
            )
        )
    )
    subprocess.run(
        [
            "minisign",
            "-S",
            "-s",
            str(sec),
            "-m",
            str(policy),
            "-t",
            "approved for the e2e test",
        ],
        check=True,
        capture_output=True,
    )
    sec.unlink()

    out = tmp_path / "out"
    proc = _run(
        binary,
        _C0 / "system_c0.json",
        tmp_path,
        _env(pub),
        "--policy",
        str(policy),
        "--set",
        f"output_directory={out}",
        "--set",
        "model_options.use_single_bus=true",
    )
    if proc.returncode != 0 and "test-hook" not in proc.stdout + proc.stderr:
        pytest.skip("gtopt built without GTOPT_TEST_* hooks (no test key)")
    assert proc.returncode == 0, (proc.stdout + proc.stderr)[-3000:]
    rec = json.loads((out / "gtopt_manifest.json").read_text())["policy"]
    assert rec["trusted_comment"] == "approved for the e2e test"
    assert rec["algorithm"] == "ED"
    keys = parse_public_keys(pub.read_text())
    assert check_run(policy, out / "gtopt_manifest.json", keys).ok
