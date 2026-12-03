#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate the published certification test vectors.

    python tools/make_certification_vectors.py [OUT_DIR]

Writes ``test/fixtures/certification/`` (default): TEST-ONLY keys, a trust
dir with a revocation list, valid and tampered case credentials and
output certificates, and ``expected.json`` with the verdict every
conforming verifier must reach (docs/design/certification-spec.md,
"Test vectors").  The output is byte-for-byte reproducible: fixed seeds,
key ids, timestamps and file contents.

The keys are derived from public seeds -- they protect nothing and must
never be trusted outside these fixtures.
"""

from __future__ import annotations

import hashlib
import json
import shutil
import sys
from pathlib import Path
from typing import Any

from gtopt_cuts.signing import (
    SecretKey,
    keypair_from_seed,
    public_key_text,
    secret_key_text,
    sign,
)
from gtopt_shared import case_credential as cc
from gtopt_shared import jcs

NOW = "2026-12-01T00:00:00Z"
STAMP = 1796083200  # 2026-12-01T00:00:00Z
CREATED = "2026-11-30T12:00:00Z"

CASE_JSON = {
    "options": {"input_directory": "input", "input_format": "csv"},
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1}],
        "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
        "scenario_array": [{"uid": 1}],
    },
    "system": {
        "name": "vector_case",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
        ],
        "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax"}],
    },
}
TABLE = "stage,block,uid,value\n1,1,1,50\n"
OPTIONS = {"demand_fail_cost": 1000, "scale_objective": 1000, "method": "monolithic"}


def _key(n: int) -> SecretKey:
    seed = hashlib.sha256(f"gtopt certification TEST key {n}".encode()).digest()
    return keypair_from_seed(seed, bytes([0x67, 0x74, 0x6F, 0x70, 0x74, 0, 0, n]))


KEYS = {"org": _key(1), "other": _key(2), "revoked": _key(3), "run": _key(4)}


def _write(path: Path, data: str | bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data.encode() if isinstance(data, str) else data)


def _sign(path: Path, key: SecretKey) -> None:
    _write(Path(str(path) + ".minisig"), sign(path.read_bytes(), key, path.name, STAMP))


def _make_case(root: Path, key: SecretKey | None, expires: str = "") -> Path:
    js = root / "case.json"
    _write(js, json.dumps(CASE_JSON, indent=2) + "\n")
    _write(root / "input" / "Demand" / "lmax.csv", TABLE)
    cred = cc.build_credential(
        js,
        tool="make_certification_vectors",
        version="1",
        author="Test Vector",
        source="synthetic one-bus case",
        planning=CASE_JSON,
        expires_at=expires,
        created_at=CREATED,
    )
    path = root / cc.CREDENTIAL_FILE_NAME
    if key is not None:
        cred["predicate"]["status"] = "certified"
        cred["predicate"]["certification"] = {
            "level": "reviewed",
            "key_id": key.key_id_hex,
        }
    _write(path, cc.credential_bytes(cred))
    sums = cc.sums_text((s["name"], s["digest"]["sha256"]) for s in cred["subject"])
    _write(root / cc.SUMS_FILE_NAME, sums)
    if key is not None:
        _sign(path, key)
        _sign(root / cc.SUMS_FILE_NAME, key)
    return path


def _certificate(out: Path, case_root: Path, key: SecretKey | None) -> dict[str, Any]:
    """An output certificate as gtopt writes it (spec: run-certificate-v1)."""
    _write(
        out / "solution.csv",
        "scene,phase,status,status_name,obj_value\n1,1,0,optimal,0.5\n",
    )
    _write(
        out / "Generator" / "generation_sol.csv",
        "scenario,stage,block,uid:1\n1,1,1,50\n",
    )
    _write(out / "logs" / "big.log", "x" * 64)
    hashed = ["Generator/generation_sol.csv", "solution.csv"]
    subject = [
        {"name": n, "digest": {"sha256": cc.sha256_file(out / n)}} for n in hashed
    ]
    sums = cc.sums_text((s["name"], s["digest"]["sha256"]) for s in subject)
    _write(out / cc.SUMS_FILE_NAME, sums)
    cred_path = case_root / cc.CREDENTIAL_FILE_NAME
    cred_doc = json.loads(cred_path.read_text(encoding="utf-8"))
    signer = {"signed": False, "key_id": "", "public_key": "", "note": "unsigned"}
    if key is not None:
        signer = {
            "signed": True,
            "key_id": key.key_id_hex,
            "public_key": public_key_text(key).splitlines()[1],
            "note": "minisign Ed25519 (prehashed) over the exact bytes of this file",
        }
    return {
        "_type": cc.STATEMENT_TYPE,
        "subject": subject,
        "predicateType": cc.RUN_PREDICATE_TYPE,
        "predicate": {
            "format": "gtopt-output-certificate",
            "format_version": 1,
            "created_at": NOW,
            "signer": signer,
            "inputs": {
                "case_credential_id": cc.sha256_file(cred_path),
                "credential_mode": "warn",
                "case_credentials": [
                    {
                        "case_credential_id": cc.sha256_file(cred_path),
                        "path": cc.CREDENTIAL_FILE_NAME,
                        "signature": "verified",
                        "key_id": KEYS["org"].key_id_hex,
                        "trusted": True,
                        "tool": "make_certification_vectors",
                        "version": "1",
                        "author": "Test Vector",
                        "created_at": CREATED,
                        "source": "synthetic one-bus case",
                        "source_hash": "",
                        "inputs_digest": cred_doc["predicate"]["inputs_digest"],
                        "files": [],
                    }
                ],
                "manifest_inputs_digest": "",
                "files": [],
            },
            "code": {
                "gtopt_version": "0.0.0-test",
                "git_revision": "0000000",
                "build_tag": "",
                "binary": {"name": "gtopt", "build_id": "", "sha256": ""},
                "plugins": [],
                "solver": {"name": "highs", "version": "1.16.0"},
            },
            "run": {
                "manifest_id": "",
                "status": "optimal",
                "method": "monolithic",
                "solver_status": {},
                "solution": [{"scene": "1", "phase": "1", "obj_value": "0.5"}],
                "lp_fingerprints": [],
                "options_sha256": hashlib.sha256(jcs.canonicalize(OPTIONS)).hexdigest(),
                "options": OPTIONS,
            },
            "outputs": {
                "tier": "light",
                "sums_file": cc.SUMS_FILE_NAME,
                "outputs_digest": hashlib.sha256(sums.encode()).hexdigest(),
                "skipped": ["logs/big.log"],
                "unlisted_unsafe_names": [],
                "files": [
                    {"path": n, "size": (out / n).stat().st_size, "hash": "streamed"}
                    for n in hashed
                ],
            },
        },
    }


def _make_output(root: Path, key: SecretKey | None, edit: Any = None) -> Path:
    case_root = root
    _make_case(case_root, KEYS["org"])
    out = root / "output"
    doc = _certificate(out, case_root, key)
    if edit is not None:
        edit(doc)
    cert = out / "gtopt_output.cert.json"
    _write(cert, json.dumps(doc, indent=2, ensure_ascii=False) + "\n")
    if key is not None:
        _sign(cert, key)
        _sign(out / cc.SUMS_FILE_NAME, key)
    return out


def _replace(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    assert old in text, (path, old)
    path.write_text(text.replace(old, new, 1), encoding="utf-8")


def _make_install(prefix: Path, key: SecretKey | None) -> None:
    """An install prefix with its install manifest (spec section 4.3)."""
    files = {
        "bin/gtopt": b"\x7fELF TEST-ONLY gtopt binary\n",
        "lib/gtopt/plugins/libgtopt_solver_highs.so": b"\x7fELF TEST-ONLY plugin\n",
    }
    for rel, data in files.items():
        _write(prefix / rel, data)
    pairs = [(rel, hashlib.sha256(data).hexdigest()) for rel, data in files.items()]
    spec = (
        "https://github.com/gtopt-community/gtopt/blob/master/docs/design/"
        "certification-spec.md"
    )
    doc = {
        "_type": cc.STATEMENT_TYPE,
        "subject": [
            {"name": n, "digest": {"sha256": s}}
            for n, s in sorted(pairs, key=lambda t: t[0].encode())
        ],
        "predicateType": "https://slsa.dev/provenance/v1",
        "predicate": {
            "buildDefinition": {
                "buildType": spec + "#install-v1",
                "externalParameters": {"version": "1.3.0-test"},
                "internalParameters": {
                    "format": "gtopt-install-manifest",
                    "format_version": 1,
                    "prefix_relpath": "../..",
                    "binary": "bin/gtopt",
                    "sums_file": "install-SHA256SUMS",
                    "build_ids": {},
                    "build": {
                        "compiler": "GNU 15.1.0",
                        "build_type": "Release",
                        "cxx_flags": "-O2",
                        "system": "Linux-x86_64",
                        "needed": {"bin/gtopt": ["libc.so.6"]},
                    },
                },
                # Build provenance; fixed TEST-ONLY digests.
                "resolvedDependencies": [
                    {
                        "name": "gtopt-source",
                        "uri": "git+https://github.com/gtopt-community/gtopt",
                        "digest": {
                            "sha256": "1" * 64,
                            "gitCommit": "2" * 40,
                            "gitTree": "3" * 40,
                        },
                        "annotations": {
                            "source_digest": "gtopt-source-tree-v1",
                            "source_roots": ["CMakeLists.txt", "include", "source"],
                            "git_describe": "v1.3.0-test",
                            "git_dirty": False,
                            "git_diff_sha256": "",
                        },
                    },
                    {
                        "name": "spdlog",
                        "uri": "pkg:generic/spdlog@1.15.0",
                        "digest": {"gitCommit": "4" * 40},
                        "annotations": {"version": "1.15.0"},
                    },
                ],
            },
            "runDetails": {
                "builder": {
                    "id": spec + "#cmake-install",
                    "version": {"cmake": "3.31.6"},
                },
                "metadata": {"finishedOn": CREATED},
            },
        },
    }
    out = prefix / "share" / "gtopt"
    _write(out / "install-manifest.json", json.dumps(doc, indent=2) + "\n")
    _write(out / "install-SHA256SUMS", cc.sums_text(pairs))
    if key is not None:
        _sign(out / "install-manifest.json", key)
        _sign(out / "install-SHA256SUMS", key)


def generate(out_root: Path) -> dict[str, dict[str, Any]]:
    """Write every vector under ``out_root``; returns the expectations."""
    if out_root.exists():
        shutil.rmtree(out_root)
    keys_dir = out_root / "keys"
    for name, key in KEYS.items():
        _write(keys_dir / f"{name}.key", secret_key_text(key))
        _write(keys_dir / f"{name}.pub", public_key_text(key))
    trust = out_root / "trust"
    for name in ("org", "revoked"):
        _write(trust / f"{name}.pub", public_key_text(KEYS[name]))
    _write(
        trust / "revoked.list",
        "# key id            revoked since  reason\n"
        f"{KEYS['revoked'].key_id_hex}  2026-11-01     test vector: compromised\n",
    )
    v = out_root / "vectors"
    exp: dict[str, dict[str, Any]] = {}

    def case(name: str, integrity: bool, trusted: bool, what: str) -> None:
        exp[name] = {
            "kind": "case",
            "integrity_ok": integrity,
            "trusted": trusted,
            "what": what,
        }

    def output(name: str, integrity: bool, trusted: bool, what: str) -> None:
        exp[name] = {
            "kind": "output",
            "integrity_ok": integrity,
            "trusted": trusted,
            "what": what,
        }

    _make_case(v / "case_signed", KEYS["org"])
    case("case_signed", True, True, "valid credential signed by a trusted key")
    _make_case(v / "case_unsigned", None)
    case("case_unsigned", True, False, "valid but unsigned")
    _make_case(v / "case_tampered_table", KEYS["org"])
    _write(
        v / "case_tampered_table" / "input" / "Demand" / "lmax.csv",
        "stage,block,uid,value\n1,1,1,51\n",
    )
    case("case_tampered_table", False, False, "an input table changed after signing")
    _make_case(v / "case_tampered_value", KEYS["org"])
    _replace(v / "case_tampered_value" / "case.json", '"gcost": 10.0', '"gcost": 11.0')
    case(
        "case_tampered_value",
        False,
        False,
        "a value in the planning JSON changed, same structure",
    )
    _make_case(v / "case_tampered_credential", KEYS["org"])
    _replace(
        v / "case_tampered_credential" / cc.CREDENTIAL_FILE_NAME,
        "Test Vector",
        "Someone Else",
    )
    case("case_tampered_credential", False, False, "the signed credential was edited")
    _make_case(v / "case_unknown_key", KEYS["other"])
    case("case_unknown_key", True, False, "signed by a key not in the trust dir")
    _make_case(v / "case_revoked_key", KEYS["revoked"])
    case("case_revoked_key", True, False, "signed by a key in revoked.list")
    _make_case(v / "case_expired", KEYS["org"], expires="2026-06-01T00:00:00Z")
    case("case_expired", False, False, "expires_at is before the verification time")
    _make_case(v / "case_extra_subject", KEYS["org"])
    p = v / "case_extra_subject" / cc.CREDENTIAL_FILE_NAME
    d = json.loads(p.read_text(encoding="utf-8"))
    d["subject"].append({"name": "ghost.csv", "digest": {"sha256": "0" * 64}})
    _write(p, cc.credential_bytes(d))
    _sign(p, KEYS["org"])
    case("case_extra_subject", False, False, "signed, but subject and digest disagree")

    _make_output(v / "output_signed", KEYS["org"])
    output("output_signed", True, True, "certificate signed by a trusted long-term key")
    _make_output(v / "output_run_key", KEYS["run"])
    output(
        "output_run_key",
        True,
        False,
        "signed by the embedded ephemeral run key: integrity only",
    )
    _make_output(v / "output_unsigned", None)
    output("output_unsigned", True, False, "unsigned certificate")
    _make_output(v / "output_tampered_output", KEYS["org"])
    _write(
        v / "output_tampered_output" / "output" / "solution.csv",
        "scene,phase,status,status_name,obj_value\n1,1,0,optimal,0.4\n",
    )
    output(
        "output_tampered_output", False, False, "an output file changed after the run"
    )
    _make_output(v / "output_tampered_cert", KEYS["org"])
    _replace(
        v / "output_tampered_cert" / "output" / "gtopt_output.cert.json",
        '"optimal"',
        '"feasible"',
    )
    output("output_tampered_cert", False, False, "the signed certificate was edited")
    _make_output(v / "output_credential_changed", KEYS["org"])
    _replace(
        v / "output_credential_changed" / cc.CREDENTIAL_FILE_NAME,
        "synthetic one-bus case",
        "synthetic one-bus case (edited)",
    )
    output(
        "output_credential_changed",
        False,
        False,
        "the input credential differs from the one the run used",
    )

    def _bad_options(doc: dict[str, Any]) -> None:
        doc["predicate"]["run"]["options"]["demand_fail_cost"] = 1

    _make_output(v / "output_options_mismatch", KEYS["org"], _bad_options)
    output(
        "output_options_mismatch",
        False,
        False,
        "run.options does not hash to run.options_sha256",
    )

    def _forge_run_key(doc: dict[str, Any]) -> None:
        doc["predicate"]["signer"]["public_key"] = public_key_text(
            KEYS["other"]
        ).splitlines()[1]

    _make_output(v / "output_wrong_embedded_key", KEYS["run"], _forge_run_key)
    output(
        "output_wrong_embedded_key",
        True,
        False,
        "embedded key is not the signing key: signer unknown",
    )

    def install(name: str, integrity: bool, trusted: bool, what: str) -> None:
        exp[name] = {
            "kind": "install",
            "integrity_ok": integrity,
            "trusted": trusted,
            "what": what,
        }

    _make_install(v / "install_signed", KEYS["org"])
    install("install_signed", True, True, "install manifest signed by a release key")
    _make_install(v / "install_unsigned", None)
    install("install_unsigned", True, False, "unsigned install manifest")
    _make_install(v / "install_tampered_plugin", KEYS["org"])
    _write(
        v / "install_tampered_plugin" / "lib/gtopt/plugins/libgtopt_solver_highs.so",
        b"\x7fELF TEST-ONLY plugin, swapped\n",
    )
    install(
        "install_tampered_plugin", False, False, "a plugin was replaced after install"
    )
    _make_install(v / "install_tampered_manifest", KEYS["org"])
    _replace(
        v / "install_tampered_manifest" / "share/gtopt/install-manifest.json",
        "1.3.0-test",
        "1.3.1-test",
    )
    install(
        "install_tampered_manifest",
        False,
        False,
        "the signed install manifest was edited",
    )

    _write(
        out_root / "expected.json",
        json.dumps(
            {"now": NOW, "trust_dir": "trust", "vectors": exp}, indent=2, sort_keys=True
        )
        + "\n",
    )
    return exp


def main(argv: list[str]) -> int:
    """CLI."""
    root = (
        Path(argv[1])
        if len(argv) > 1
        else (
            Path(__file__).resolve().parents[1] / "test" / "fixtures" / "certification"
        )
    )
    readme = (
        (root / "README.md").read_text(encoding="utf-8")
        if (root / "README.md").exists()
        else None
    )
    exp = generate(root)
    if readme is not None:
        (root / "README.md").write_text(readme, encoding="utf-8")
    print(f"wrote {len(exp)} vectors to {root}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
