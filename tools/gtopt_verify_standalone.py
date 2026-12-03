#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent reference verifier for gtopt attestations.

Verifies a gtopt case credential (``gtopt_case.cred.json``), a run
output certificate (``gtopt_output.cert.json``) or an install manifest
(``<prefix>/share/gtopt/install-manifest.json``) following
docs/design/certification-spec.md, WITHOUT gtopt or any gtopt package:
only the Python standard library plus PyNaCl or ``cryptography`` for the
Ed25519 check.  It is deliberately one short file, so an auditor can read
all of it in one sitting and trust it instead of gtopt's own verifier.

    python3 gtopt_verify_standalone.py PATH [--trust-dir DIR] [--strict]
                                            [--case DIR] [--now TIME] [--json]

PATH is a case directory / credential file, an output directory /
certificate file, or an install prefix / install manifest.  Exit status: 0 = verdict OK, 1 = FAIL, 2 = cannot
read the input.  Without --strict, OK means "intact" (every hash, digest
and present signature checks out); with --strict it also needs a
signature by a key in the trust dir.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import math
import sys
import time
from decimal import Decimal
from pathlib import Path
from typing import Any

STATEMENT_TYPE = "https://in-toto.io/Statement/v1"
SPEC = (
    "https://github.com/gtopt-community/gtopt/blob/master/docs/design/"
    "certification-spec.md"
)
KINDS = {
    "case": (
        "gtopt_case.cred.json",
        SPEC + "#case-credential-v1",
        "gtopt-case-credential",
    ),
    "output": (
        "gtopt_output.cert.json",
        SPEC + "#run-certificate-v1",
        "gtopt-output-certificate",
    ),
}
INSTALL_MANIFEST = "share/gtopt/install-manifest.json"
INSTALL_PREDICATE = "https://slsa.dev/provenance/v1"
INSTALL_FORMAT = "gtopt-install-manifest"
CHEAP_ROLES = {"planning_json", "system_file", "pampl", "solver_param_file"}
SUPPORTED_VERSION = 1


class InputError(Exception):
    """The input cannot be read or is not a gtopt attestation (exit 2)."""


# ── Ed25519 (from a library, never hand-rolled) ─────────────────────────


def ed25519_verify(public_key: bytes, message: bytes, signature: bytes) -> bool:
    """True when ``signature`` is a valid Ed25519 signature."""
    # Either library will do, so both are imported lazily.
    # pylint: disable=import-outside-toplevel
    try:
        from nacl.exceptions import BadSignatureError
        from nacl.signing import VerifyKey

        try:
            VerifyKey(public_key).verify(message, signature)
            return True
        except BadSignatureError:
            return False
    except ImportError:
        pass
    try:
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives.asymmetric.ed25519 import (
            Ed25519PublicKey,
        )
    except ImportError as exc:
        raise InputError("install PyNaCl or cryptography for Ed25519") from exc
    try:
        Ed25519PublicKey.from_public_bytes(public_key).verify(signature, message)
        return True
    except InvalidSignature:
        return False


# ── minisign files ───────────────────────────────────────────────────────


def b64(text: str, size: int) -> bytes:
    """Decode base64 of exactly ``size`` bytes."""
    raw = base64.b64decode(text.strip(), validate=True)
    if len(raw) != size:
        raise ValueError(f"expected {size} bytes")
    return raw


def key_id_hex(key_id: bytes) -> str:
    """Key id as minisign prints it (little-endian, upper-case hex)."""
    return key_id[::-1].hex().upper()


def parse_public_keys(text: str) -> dict[str, bytes]:
    """``{key id hex: 32-byte key}`` of a minisign public key text."""
    out = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("untrusted comment:"):
            continue
        raw = b64(line, 42)
        if raw[:2] != b"Ed":
            raise ValueError("not an Ed25519 minisign key")
        out[key_id_hex(raw[2:10])] = raw[10:42]
    return out


def minisign_verify(message: bytes, sig_text: str, keys: dict[str, bytes]) -> str:
    """Verify a ``.minisig``; returns the key id or raises ValueError."""
    lines = [ln.rstrip("\r") for ln in sig_text.split("\n") if ln.strip()]
    if len(lines) != 4 or not lines[2].startswith("trusted comment: "):
        raise ValueError("malformed minisign signature")
    sig = b64(lines[1], 74)
    glob = b64(lines[3], 64)
    alg, kid = sig[:2], key_id_hex(sig[2:10])
    if kid not in keys:
        raise LookupError(kid)
    pub = keys[kid]
    if alg == b"ED":
        signed = hashlib.blake2b(message, digest_size=64).digest()
    elif alg == b"Ed":
        signed = message
    else:
        raise ValueError("unknown signature algorithm")
    if not ed25519_verify(pub, signed, sig[10:74]):
        raise ValueError("signature does not match the file")
    trusted = lines[2][len("trusted comment: ") :].encode()
    if not ed25519_verify(pub, sig[10:74] + trusted, glob):
        raise ValueError("trusted comment signature does not match")
    return kid


def load_trust_dir(path: Path | None) -> tuple[dict[str, bytes], set[str]]:
    """Trusted keys (``*.pub``) and revoked ids (``revoked.list``)."""
    keys: dict[str, bytes] = {}
    revoked: set[str] = set()
    if path is None or not path.is_dir():
        return keys, revoked
    for pub in sorted(path.glob("*.pub")):
        keys.update(parse_public_keys(pub.read_text(encoding="ascii")))
    rl = path / "revoked.list"
    if rl.is_file():
        for line in rl.read_text(encoding="utf-8").splitlines():
            if line.strip() and not line.strip().startswith("#"):
                revoked.add(line.split()[0].upper())
    return keys, revoked


# ── RFC 8785 JSON canonicalization ───────────────────────────────────────


def es_number(v: float) -> str:
    """ECMAScript Number.prototype.toString (RFC 8785 sec. 3.2.2.3)."""
    if not math.isfinite(v):
        raise ValueError("non-finite number")
    if v == 0:
        return "0"
    t = Decimal(repr(abs(v))).as_tuple()
    d = list(t.digits)
    e = int(t.exponent)
    while len(d) > 1 and d[-1] == 0:
        d.pop()
        e += 1
    s = "".join(map(str, d))
    k, n = len(s), len(s) + e
    if k <= n <= 21:
        out = s + "0" * (n - k)
    elif 0 < n <= 21:
        out = s[:n] + "." + s[n:]
    elif -6 < n <= 0:
        out = "0." + "0" * -n + s
    else:
        out = (
            s[0]
            + ("." + s[1:] if k > 1 else "")
            + f"e{'+' if n > 0 else '-'}{abs(n - 1)}"
        )
    return ("-" if v < 0 else "") + out


def jcs(v: Any) -> str:
    """RFC 8785 canonical text of a parsed JSON value."""
    if v is None or v is True or v is False:
        return {None: "null", True: "true", False: "false"}[v]
    if isinstance(v, (int, float)):
        return es_number(float(v))
    if isinstance(v, str):
        esc = {
            '"': '\\"',
            "\\": "\\\\",
            "\b": "\\b",
            "\f": "\\f",
            "\n": "\\n",
            "\r": "\\r",
            "\t": "\\t",
        }
        return (
            '"'
            + "".join(esc.get(c, f"\\u{ord(c):04x}" if ord(c) < 32 else c) for c in v)
            + '"'
        )
    if isinstance(v, list):
        return "[" + ",".join(jcs(x) for x in v) + "]"
    if isinstance(v, dict):
        keys = sorted(v, key=lambda k: k.encode("utf-16-be"))
        return "{" + ",".join(jcs(k) + ":" + jcs(v[k]) for k in keys) + "}"
    raise ValueError(f"not JSON: {type(v).__name__}")


# ── verification ─────────────────────────────────────────────────────────


def sha256_file(path: Path) -> str:
    """Hex SHA-256 of a file."""
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sums_text(subject: list[dict[str, Any]]) -> bytes:
    """GNU sha256sum text of the subjects, sorted by UTF-8 path bytes."""
    rows = sorted(
        ((s["name"], s["digest"]["sha256"]) for s in subject),
        key=lambda r: r[0].encode("utf-8"),
    )
    return "".join(f"{sha}  {name}\n" for name, sha in rows).encode("utf-8")


def load(path: Path) -> tuple[str, Path, dict[str, Any], bytes]:
    """Find, read and type-check the attestation at ``path``."""
    if path.is_dir():
        for kind, (name, _, _) in KINDS.items():
            if (path / name).is_file():
                path = path / name
                break
        else:
            if not (path / INSTALL_MANIFEST).is_file():
                raise InputError(f"{path}: no gtopt credential or certificate in it")
            path = path / INSTALL_MANIFEST
    try:
        raw = path.read_bytes()
        doc = json.loads(raw)
    except (OSError, ValueError) as exc:
        raise InputError(f"{path}: {exc}") from exc
    for kind, (_, ptype, fmt) in KINDS.items():
        if (
            isinstance(doc, dict)
            and doc.get("_type") == STATEMENT_TYPE
            and doc.get("predicateType") == ptype
        ):
            pred = doc.get("predicate")
            if not isinstance(pred, dict) or pred.get("format") != fmt:
                raise InputError(f"{path}: predicate.format is not {fmt}")
            if pred.get("format_version") != SUPPORTED_VERSION:
                raise InputError(
                    f"{path}: format_version {pred.get('format_version')} unsupported"
                )
            if not isinstance(doc.get("subject"), list):
                raise InputError(f"{path}: subject is not a list")
            return kind, path, doc, raw
    if (
        isinstance(doc, dict)
        and doc.get("_type") == STATEMENT_TYPE
        and doc.get("predicateType") == INSTALL_PREDICATE
    ):
        bd = (doc.get("predicate") or {}).get("buildDefinition") or {}
        params = bd.get("internalParameters") or {}
        if params.get("format") != INSTALL_FORMAT:
            raise InputError(f"{path}: not a gtopt install manifest")
        if params.get("format_version") != SUPPORTED_VERSION:
            raise InputError(
                f"{path}: format_version {params.get('format_version')} unsupported"
            )
        if not isinstance(doc.get("subject"), list):
            raise InputError(f"{path}: subject is not a list")
        return "install", path, doc, raw
    raise InputError(f"{path}: not a gtopt in-toto statement")


def check_subjects(
    root: Path, doc: dict[str, Any], skip: set[str], problems: list[str]
) -> int:
    """Re-hash every subject under ``root``; returns how many matched."""
    seen: set[str] = set()
    ok = 0
    for s in doc["subject"]:
        name = s.get("name", "")
        sha = (s.get("digest") or {}).get("sha256", "")
        if name in seen:
            problems.append(f"{name}: listed twice")
        seen.add(name)
        if not name or name.startswith("/") or ".." in name.split("/") or "\\" in name:
            problems.append(f"{name!r}: unsafe path")
            continue
        if name in skip:
            continue
        f = root / name
        if not f.is_file():
            problems.append(f"{name}: missing")
        elif sha256_file(f) != sha:
            problems.append(f"{name}: modified (sha256 differs)")
        else:
            ok += 1
    return ok


def check_signature(  # pylint: disable=too-many-return-statements
    path: Path, raw: bytes, keys: dict[str, bytes], revoked: set[str], embedded: str
) -> dict[str, Any]:
    """Signature status: present / trusted / run_key / broken / key_id."""
    st = {
        "present": False,
        "trusted": False,
        "run_key": False,
        "broken": False,
        "key_id": "",
        "note": "",
    }
    sig_path = Path(str(path) + ".minisig")
    if not sig_path.is_file():
        st["note"] = "unsigned"
        return st
    st["present"] = True
    text = sig_path.read_text(encoding="ascii", errors="replace")
    usable = {k: v for k, v in keys.items() if k not in revoked}
    try:
        st["key_id"] = minisign_verify(raw, text, usable)
        st["trusted"] = True
        return st
    except LookupError as exc:
        st["key_id"] = str(exc.args[0])
    except ValueError as exc:
        st["broken"] = True
        st["note"] = str(exc)
        return st
    if st["key_id"] in revoked:
        st["note"] = f"key {st['key_id']} is revoked"
        return st
    if embedded:
        try:
            minisign_verify(raw, text, parse_public_keys(embedded))
            st["run_key"] = True
            st["note"] = "valid signature by the embedded run key (integrity only)"
            return st
        except LookupError:
            pass
        except ValueError as exc:
            st["broken"] = True
            st["note"] = str(exc)
            return st
    st["note"] = f"key {st['key_id']} is not in the trust dir"
    return st


def verify(
    path: Path, trust_dir: Path | None, case_dir: Path | None, now: str
) -> dict[str, Any]:
    """Full verification; returns the verdict record."""
    kind, path, doc, raw = load(path)
    pred = doc["predicate"]
    keys, revoked = load_trust_dir(trust_dir)
    problems: list[str] = []
    embedded = ""
    if kind == "output":
        pub = (pred.get("signer") or {}).get("public_key") or ""
        embedded = f"untrusted comment: embedded\n{pub}\n" if pub else ""
    sig = check_signature(path, raw, keys, revoked, embedded)
    root = path.parent
    digest = hashlib.sha256(sums_text(doc["subject"])).hexdigest()
    if kind == "install":
        params = pred["buildDefinition"]["internalParameters"]
        # Subjects are relative to the install prefix (spec 4.3).
        prefix = (root / params.get("prefix_relpath", "")).resolve()
        sums = root / (params.get("sums_file") or "install-SHA256SUMS")
        if sums.is_file() and hashlib.sha256(sums.read_bytes()).hexdigest() != digest:
            problems.append(f"{sums.name} does not match the manifest")
        if params.get("binary") not in {s.get("name") for s in doc["subject"]}:
            problems.append("internalParameters.binary is not a subject")
        verified = check_subjects(prefix, doc, set(), problems)
    elif kind == "case":
        if digest != pred.get("inputs_digest"):
            problems.append("inputs_digest does not match the subjects")
        roles = {e.get("path"): e.get("role") for e in pred.get("inputs", [])}
        if set(roles) != {s.get("name") for s in doc["subject"]}:
            problems.append("predicate.inputs and subject differ")
        if pred.get("expires_at") and now > pred["expires_at"]:
            problems.append(f"expired at {pred['expires_at']}")
        verified = check_subjects(root, doc, set(), problems)
    else:
        outputs = pred.get("outputs") or {}
        if digest != outputs.get("outputs_digest"):
            problems.append("outputs_digest does not match the subjects")
        sums = root / (outputs.get("sums_file") or "SHA256SUMS")
        if sums.is_file() and hashlib.sha256(sums.read_bytes()).hexdigest() != digest:
            problems.append(f"{sums.name} does not match the certificate")
        run = pred.get("run") or {}
        options = run.get("options")
        options_sha = (
            hashlib.sha256(jcs(options).encode()).hexdigest()
            if isinstance(options, dict)
            else None
        )
        if options_sha is not None and options_sha != run.get("options_sha256"):
            problems.append("run.options_sha256 does not match run.options")
        signer = pred.get("signer") or {}
        if sig["present"] and signer.get("key_id") not in ("", sig["key_id"]):
            problems.append("signer.key_id does not match the signature")
        for c in (pred.get("inputs") or {}).get("case_credentials") or []:
            cpath = (case_dir or root.parent) / c.get("path", "")
            cid = c.get("case_credential_id")
            if cid and cpath.is_file() and sha256_file(cpath) != cid:
                problems.append(f"credential {c.get('path')} changed since the run")
        verified = check_subjects(root, doc, set(), problems)
    if sig["broken"]:
        problems.append(f"signature: {sig['note']}")
    integrity_ok = not problems
    return {
        "kind": kind,
        "path": str(path),
        "id": hashlib.sha256(raw).hexdigest(),
        "files_verified": verified,
        "signature": sig,
        "integrity_ok": integrity_ok,
        "trusted": integrity_ok and sig["trusted"],
        "problems": problems,
    }


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n", maxsplit=1)[0])
    ap.add_argument("path", type=Path)
    ap.add_argument("--trust-dir", type=Path, default=None)
    ap.add_argument("--case", type=Path, default=None, help="case dir of an output")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--now", default=time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()))
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)
    try:
        r = verify(a.path, a.trust_dir, a.case, a.now)
    except InputError as exc:
        print(f"ERROR: {exc}")
        return 2
    ok = r["trusted"] if a.strict else r["integrity_ok"]
    r["verdict"] = "OK" if ok else "FAIL"
    if a.json:
        print(json.dumps(r, indent=2))
    else:
        s = r["signature"]
        who = (
            f"trusted key {s['key_id']}"
            if s["trusted"]
            else f"run key {s['key_id']} (integrity only)"
            if s["run_key"]
            else s["note"]
        )
        print(
            f"{r['verdict']}: {r['kind']} {r['path']}: {r['files_verified']} file(s) verified, signature: {who}"
        )
        for p in r["problems"]:
            print(f"  - {p}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
