# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Signed run policy (``gtopt --policy``): independent verifier.

Mirrors ``include/gtopt/run_policy.hpp``: the same strict policy format
(``gtopt-policy`` version 1) and the same rules, evaluated here from the
run manifest alone, so an auditor checks a run without trusting gtopt:

1. the policy signature verifies with the approver's public key (given on
   the command line, never taken from the run directory);
2. the manifest's ``policy`` member names that policy (same SHA-256, same
   signer key id) and gtopt reported no violation;
3. every rule holds for the facts the manifest records (inputs, plugins,
   binary, solver, options, integrity level, environment).

``--rehash`` additionally re-hashes every recorded file
(``manifest verify``), so the manifest is checked against the disk.
"""

from __future__ import annotations

import base64
import hashlib
import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from ._manifest import load_manifest, verify_manifest
from ._minisign import (
    MinisignError,
    PublicKey,
    Verified,
    parse_public_keys,
    parse_signature,
    verify,
)

FORMAT = "gtopt-policy"
VERSION = 1
TEST_KEY_ENV = "GTOPT_TEST_POLICY_PUBKEY_FILE"
MAX_FINGERPRINT_LEVEL = 3
#: ``integrity_options.input_verify`` modes, weakest first.
INPUT_VERIFY_MODES = ("off", "warn", "strict")
_NEED_PINNED = "run policy requires a case credential signed by a pinned key"

Scalar = bool | float | str


class PolicyError(ValueError):
    """The policy (or its signature) is invalid."""


@dataclass
class Policy:  # pylint: disable=too-many-instance-attributes
    """A parsed policy document."""

    policy_id: str
    description: str = ""
    expires_at: str | None = None
    min_fingerprint_level: int | None = None
    require_deterministic: bool = False
    solvers: list[str] = field(default_factory=list)
    plugin_sha256: list[str] = field(default_factory=list)
    binary_sha256: list[str] = field(default_factory=list)
    input_sha256: list[str] = field(default_factory=list)
    model_input_hash: list[str] = field(default_factory=list)
    options: dict[str, Scalar] = field(default_factory=dict)
    max_input_files: int | None = None
    max_input_bytes: float | None = None
    allow_test_hooks: bool = False
    #: ``integrity.min_input_verify``: weakest accepted ``input_verify``.
    min_input_verify: str | None = None
    #: ``case_signing_keys``: pinned case-signing keys (base64 key lines,
    #: canonical form).
    case_signing_keys: list[str] = field(default_factory=list)


@dataclass
class RunFacts:  # pylint: disable=too-many-instance-attributes
    """What a policy is checked against (``None`` = not known, skipped)."""

    now_utc: str = ""
    options: dict[str, Any] | None = None
    fingerprint_level: int | None = None
    deterministic: bool | None = None
    solver: str | None = None
    binary_sha256: str | None = None
    model_input_hash: str | None = None
    entries: list[dict[str, Any]] = field(default_factory=list)
    test_hook_vars: list[str] = field(default_factory=list)
    input_verify: str | None = None
    #: The ``case_credential.credentials`` records of the manifest
    #: (``path``, ``signature``, ``key_id``, ``signer_public_key``).
    case_credentials: list[dict[str, Any]] | None = None


# ── parsing ──────────────────────────────────────────────────────────────


def _no_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for key, value in pairs:
        if key in out:
            raise PolicyError(f"duplicate member '{key}'")
        out[key] = value
    return out


def _is_utc(s: str) -> bool:
    shape = "dddd-dd-ddTdd:dd:ddZ"
    return len(s) == len(shape) and all(
        c.isdigit() and c.isascii() if w == "d" else c == w for c, w in zip(s, shape)
    )


def _string(v: Any, what: str) -> str:
    if not isinstance(v, str):
        raise PolicyError(f"{what} must be a string")
    return v


def _bool(v: Any, what: str) -> bool:
    if not isinstance(v, bool):
        raise PolicyError(f"{what} must be true or false")
    return v


def _number(v: Any, what: str) -> float:
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        raise PolicyError(f"{what} must be a number")
    return float(v)


def _count(v: Any, what: str) -> int:
    d = _number(v, what)
    if d < 0 or d != int(d) or d > 9.0e15:
        raise PolicyError(f"{what} must be a non-negative integer")
    return int(d)


def _object(v: Any, what: str) -> dict[str, Any]:
    if not isinstance(v, dict):
        raise PolicyError(f"{what} must be a JSON object")
    return v


def _string_list(v: Any, what: str, sha256: bool) -> list[str]:
    if not isinstance(v, list):
        raise PolicyError(f"{what} must be an array of strings")
    out = []
    for item in v:
        s = _string(item, f"{what} item")
        if sha256:
            s = s.lower()
            if len(s) != 64 or any(c not in "0123456789abcdef" for c in s):
                raise PolicyError(f"{what}: '{s}' is not a SHA-256 hex digest")
        out.append(s)
    return out


def _parse_integrity(v: Any, p: Policy) -> None:
    for name, m in _object(v, "integrity").items():
        if name == "min_fingerprint_level":
            level = _count(m, "integrity.min_fingerprint_level")
            if level > MAX_FINGERPRINT_LEVEL:
                raise PolicyError("integrity.min_fingerprint_level must be 0..3")
            p.min_fingerprint_level = level
        elif name == "deterministic":
            p.require_deterministic = _bool(m, "integrity.deterministic")
        elif name == "min_input_verify":
            mode = _string(m, "integrity.min_input_verify")
            if mode not in INPUT_VERIFY_MODES:
                raise PolicyError(
                    'integrity.min_input_verify must be "off", "warn" or "strict"'
                )
            p.min_input_verify = mode
        else:
            raise PolicyError(f"unknown member integrity.{name}")


def key_line(key: PublicKey) -> str:
    """The base64 key line of a minisign ``.pub`` file for ``key``."""
    return base64.b64encode(b"Ed" + key.key_id + key.public_key).decode("ascii")


def _key_list(v: Any) -> list[str]:
    what = "case_signing_keys"
    if not isinstance(v, list):
        raise PolicyError(f"{what} must be an array of minisign public keys")
    out = []
    for item in v:
        line = _string(item, f"{what} item")
        if "\n" in line or "untrusted comment" in line:
            raise PolicyError(
                f"{what}: give the key line of the .pub file only (the base64 "
                "line, without the comment)"
            )
        try:
            keys = parse_public_keys(line)
        except MinisignError as exc:
            raise PolicyError(
                f"{what}: '{line}' is not a minisign public key ({exc})"
            ) from exc
        out.append(key_line(keys[0]))
    if not out:
        raise PolicyError(
            f"{what} must list at least one key (omit the member for no rule)"
        )
    return out


def _parse_limits(v: Any, p: Policy) -> None:
    for name, m in _object(v, "limits").items():
        if name == "max_input_files":
            p.max_input_files = _count(m, "limits.max_input_files")
        elif name == "max_input_bytes":
            b = _number(m, "limits.max_input_bytes")
            if b < 0:
                raise PolicyError("limits.max_input_bytes must be >= 0")
            p.max_input_bytes = b
        else:
            raise PolicyError(f"unknown member limits.{name}")


def _parse_options(v: Any, p: Policy) -> None:
    for name, m in _object(v, "options").items():
        if not name:
            raise PolicyError("options: empty key")
        if isinstance(m, (bool, str)):
            p.options[name] = m
        elif isinstance(m, (int, float)):
            p.options[name] = float(m)
        else:
            raise PolicyError(f"options.{name} must be a string, number or boolean")


def parse_policy(text: bytes | str) -> Policy:
    """Parse a policy document (strict, like gtopt: unknown members fail)."""
    try:
        doc = json.loads(text, object_pairs_hook=_no_duplicates)
    except json.JSONDecodeError as exc:
        raise PolicyError(f"malformed JSON ({exc})") from exc
    root = _object(doc, "policy")
    p = Policy(policy_id="")
    seen = set()
    simple_lists = {
        "solvers": False,
        "plugin_sha256": True,
        "binary_sha256": True,
        "input_sha256": True,
        "model_input_hash": True,
    }
    for name, m in root.items():
        seen.add(name)
        if name == "format":
            if _string(m, "format") != FORMAT:
                raise PolicyError(f'format must be "{FORMAT}"')
        elif name == "version":
            if _count(m, "version") != VERSION:
                raise PolicyError(
                    f"unsupported policy version (this verifier reads version "
                    f"{VERSION})"
                )
        elif name == "policy_id":
            p.policy_id = _string(m, "policy_id")
        elif name == "description":
            p.description = _string(m, "description")
        elif name == "expires_at":
            s = _string(m, "expires_at")
            if not _is_utc(s):
                raise PolicyError("expires_at must be YYYY-MM-DDTHH:MM:SSZ")
            p.expires_at = s
        elif name == "integrity":
            _parse_integrity(m, p)
        elif name in simple_lists:
            setattr(p, name, _string_list(m, name, simple_lists[name]))
        elif name == "options":
            _parse_options(m, p)
        elif name == "limits":
            _parse_limits(m, p)
        elif name == "allow_test_hooks":
            p.allow_test_hooks = _bool(m, "allow_test_hooks")
        elif name == "case_signing_keys":
            p.case_signing_keys = _key_list(m)
        else:
            raise PolicyError(f"unknown member '{name}'")
    if not {"format", "version"} <= seen or not p.policy_id:
        raise PolicyError("format, version and a non-empty policy_id are required")
    return p


# ── evaluation ───────────────────────────────────────────────────────────


def _lookup(options: dict[str, Any], dotted: str) -> tuple[bool, Any]:
    node: Any = options
    for part in dotted.split("."):
        if not isinstance(node, dict) or part not in node:
            return False, None
        node = node[part]
    return node is not None, node


def _scalar_text(v: Any) -> str:
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, float):
        return f"{v:g}"
    if isinstance(v, str):
        return json.dumps(v)
    return json.dumps(v)


def _equal(got: Any, want: Scalar) -> bool:
    if isinstance(want, bool):
        return isinstance(got, bool) and got == want
    if isinstance(want, float):
        return (
            not isinstance(got, bool)
            and isinstance(got, (int, float))
            and float(got) == want
        )
    return isinstance(got, str) and got == want


def _rank(mode: str) -> int:
    return INPUT_VERIFY_MODES.index(mode) if mode in INPUT_VERIFY_MODES else -1


def _case_key_findings(policy: Policy, facts: RunFacts) -> list[str]:
    """The ``case_signing_keys`` rule (see ``case_key_violations``)."""
    if facts.input_verify == "off":
        return [
            "case_signing_keys: input_verify=off does not check the case "
            f"credential; {_NEED_PINNED}"
        ]
    out: list[str] = []
    for c in facts.case_credentials or []:
        path = c.get("path", "")
        state = c.get("signature", "")
        key_id = c.get("key_id", "")
        if state == "no-credential":
            out.append(
                f"case_signing_keys: no case credential ({path}); {_NEED_PINNED}"
            )
        elif state != "verified":
            key = f" (key {key_id})" if key_id else ""
            out.append(
                f"case_signing_keys: case credential {path} is {state}{key}; "
                f"{_NEED_PINNED}"
            )
        elif c.get("signer_public_key", "") not in policy.case_signing_keys:
            out.append(
                f"case_signing_keys: case credential {path} is signed by key "
                f"{key_id}, which the run policy does not pin (a key trusted "
                "by case_trust_dir is not enough)"
            )
    return out


def evaluate(policy: Policy, facts: RunFacts) -> list[str]:
    """Every rule of ``policy`` that ``facts`` break (empty = compliant)."""
    # pylint: disable=too-many-branches
    out: list[str] = []
    if policy.expires_at and facts.now_utc and facts.now_utc > policy.expires_at:
        out.append(f"expires_at: the policy expired at {policy.expires_at}")
    if not policy.allow_test_hooks and facts.test_hook_vars:
        out.append(
            "allow_test_hooks: test hooks are set ("
            + ", ".join(facts.test_hook_vars)
            + ")"
        )
    if (
        policy.min_fingerprint_level is not None
        and facts.fingerprint_level is not None
        and facts.fingerprint_level < policy.min_fingerprint_level
    ):
        out.append(
            f"integrity.min_fingerprint_level: the run uses level "
            f"{facts.fingerprint_level}, the policy requires >= "
            f"{policy.min_fingerprint_level}"
        )
    if policy.require_deterministic and facts.deterministic is False:
        out.append("integrity.deterministic: the policy requires --deterministic")
    if (
        policy.min_input_verify is not None
        and facts.input_verify is not None
        and _rank(facts.input_verify) < _rank(policy.min_input_verify)
    ):
        stricter = "" if policy.min_input_verify == "strict" else " or stricter"
        out.append(
            "integrity.min_input_verify: run policy requires input_verify="
            f"{policy.min_input_verify}{stricter}, got {facts.input_verify} "
            "(set integrity_options.input_verify or --input-verify)"
        )
    if policy.case_signing_keys:
        out += _case_key_findings(policy, facts)
    if policy.solvers and facts.solver is not None:
        if facts.solver not in policy.solvers:
            out.append(f"solvers: solver '{facts.solver}' is not allowed")
    if policy.binary_sha256 and facts.binary_sha256 is not None:
        if facts.binary_sha256 not in policy.binary_sha256:
            out.append(
                "binary_sha256: the gtopt binary "
                f"({facts.binary_sha256 or 'unhashed'}) is not allowed"
            )
    if policy.model_input_hash and facts.model_input_hash is not None:
        if facts.model_input_hash not in policy.model_input_hash:
            out.append(
                "model_input_hash: the merged model (gtopt_state.json, "
                f"{facts.model_input_hash or 'not written'}) is not the approved one"
            )
    n_inputs = 0
    n_bytes = 0.0
    for e in facts.entries:
        sha = str(e.get("sha256", ""))
        if e.get("process_scope"):
            if (
                e.get("role") == "solver_plugin"
                and policy.plugin_sha256
                and sha not in policy.plugin_sha256
            ):
                out.append(
                    f"plugin_sha256: solver plugin {e.get('abs_path')} "
                    f"({sha or 'unhashed'}) is not allowed"
                )
            continue
        n_inputs += 1
        n_bytes += float(e.get("size", 0))
        if policy.input_sha256 and sha not in policy.input_sha256:
            out.append(
                f"input_sha256: {e.get('role')} {e.get('abs_path')} "
                f"({sha or 'unhashed'}) is not approved"
            )
    if policy.max_input_files is not None and n_inputs > policy.max_input_files:
        out.append(
            f"limits.max_input_files: {n_inputs} files read, limit "
            f"{policy.max_input_files}"
        )
    if policy.max_input_bytes is not None and n_bytes > policy.max_input_bytes:
        out.append(
            f"limits.max_input_bytes: {n_bytes:g} bytes read, limit "
            f"{policy.max_input_bytes:g}"
        )
    if policy.options and facts.options is not None:
        for key, want in policy.options.items():
            found, got = _lookup(facts.options, key)
            if not found:
                out.append(
                    f"options.{key}: is unset, policy requires {_scalar_text(want)}"
                )
            elif not _equal(got, want):
                out.append(
                    f"options.{key}: is {_scalar_text(got)}, policy requires "
                    f"{_scalar_text(want)}"
                )
    return out


def _effective_fingerprint_level(options: dict[str, Any]) -> int:
    integrity = options.get("integrity_options") or {}
    legacy = bool(options.get("lp_fingerprint", False))
    level = integrity.get("fingerprint_level")
    if level is None:
        level = 1 if legacy else 0
    level = max(0, min(int(level), MAX_FINGERPRINT_LEVEL))
    return max(level, 1) if legacy else level


def facts_from_manifest(data: dict[str, Any]) -> RunFacts:
    """The facts a manifest records, in the shape :func:`evaluate` takes."""
    options = data.get("options")
    entries = [dict(e, process_scope=False) for e in data.get("inputs", [])]
    entries += [dict(e, process_scope=True) for e in data.get("process_inputs", [])]
    binary = next(
        (e for e in data.get("process_inputs", []) if e.get("role") == "binary"),
        None,
    )
    pol = data.get("policy") or {}
    hooks: list[str] = []
    if pol.get("test_hooks_compiled", True):
        hooks = sorted(
            k
            for k in (data.get("environment") or {})
            if k.startswith("GTOPT_TEST_") and k != TEST_KEY_ENV
        )
    facts = RunFacts(
        now_utc=str(data.get("written_at", "")),
        entries=entries,
        test_hook_vars=hooks,
        solver=(data.get("solver") or {}).get("name") or None,
        binary_sha256=None if binary is None else str(binary.get("sha256", "")),
        model_input_hash=data.get("model_input_hash"),
    )
    if isinstance(options, dict):
        integrity = options.get("integrity_options") or {}
        facts.options = options
        facts.fingerprint_level = _effective_fingerprint_level(options)
        facts.deterministic = bool(integrity.get("deterministic", False))
        facts.input_verify = str(integrity.get("input_verify") or "warn")
    cred = data.get("case_credential")
    if isinstance(cred, dict):
        facts.case_credentials = [
            c for c in cred.get("credentials", []) if isinstance(c, dict)
        ]
    return facts


# ── signature + run check ────────────────────────────────────────────────


def load_keys(pubkey_file: Path | None, pubkey: str | None) -> list[PublicKey]:
    """Trusted keys from ``--pubkey FILE`` and / or ``-P BASE64``."""
    text = ""
    if pubkey_file is not None:
        text += pubkey_file.read_text(encoding="utf-8") + "\n"
    if pubkey:
        text += pubkey + "\n"
    if not text.strip():
        raise PolicyError("a trusted public key is required (--pubkey / -P)")
    try:
        return parse_public_keys(text)
    except MinisignError as exc:
        raise PolicyError(f"public key: {exc}") from exc


def verify_policy(
    policy_file: Path, signature_file: Path | None, keys: list[PublicKey]
) -> tuple[Policy, Verified, bytes]:
    """Verify the signature of ``policy_file``, then parse it."""
    sig_path = signature_file or Path(str(policy_file) + ".minisig")
    data = policy_file.read_bytes()
    try:
        sig = parse_signature(sig_path.read_text(encoding="utf-8"))
        verified = verify(data, sig, keys)
    except MinisignError as exc:
        raise PolicyError(f"policy {policy_file} REJECTED: {exc}") from exc
    return parse_policy(data), verified, data


@dataclass
class PolicyReport:
    """Outcome of :func:`check_run`."""

    policy_id: str
    key_id: str
    findings: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        """True when nothing was found."""
        return not self.findings


def check_run(
    policy_file: Path,
    manifest_file: Path,
    keys: list[PublicKey],
    signature_file: Path | None = None,
    rehash: bool = False,
) -> PolicyReport:
    """Check that the run of ``manifest_file`` satisfied the signed policy."""
    policy, verified, data = verify_policy(policy_file, signature_file, keys)
    manifest = load_manifest(manifest_file)
    report = PolicyReport(policy_id=policy.policy_id, key_id=verified.key_id)
    rec = manifest.get("policy")
    if not isinstance(rec, dict):
        report.findings.append("manifest: the run did not enforce a policy")
        rec = {}
    else:
        sha = hashlib.sha256(data).hexdigest()
        if rec.get("sha256") != sha:
            report.findings.append(
                f"manifest: the run enforced another policy (sha256 "
                f"{rec.get('sha256')}, expected {sha})"
            )
        if rec.get("key_id") != verified.key_id:
            report.findings.append(
                f"manifest: policy verified with key {rec.get('key_id')}, "
                f"expected {verified.key_id}"
            )
        if rec.get("verified") is not True:
            report.findings.append("manifest: the policy was not verified")
        for v in rec.get("violations", []):
            report.findings.append(f"gtopt reported: {v}")
        if rec.get("result") != "pass" and not rec.get("violations"):
            report.findings.append(f"manifest: policy result {rec.get('result')}")
    status = manifest.get("status")
    if status in ("policy_violation", "policy_rejected"):
        report.findings.append(f"manifest: run status {status}")
    for v in evaluate(policy, facts_from_manifest(manifest)):
        if f"gtopt reported: {v}" not in report.findings:
            report.findings.append(v)
    if rehash:
        for f in verify_manifest(manifest_file).problems():
            report.findings.append(f"rehash: {f.status} {f.role} {f.path}")
    return report


def draft_policy(
    manifest_file: Path,
    policy_id: str,
    *,
    pin_model_input: bool = False,
    expires_at: str | None = None,
    description: str = "",
    min_input_verify: str | None = None,
    pin_case_keys: bool = False,
) -> dict[str, Any]:
    """A policy that the run of ``manifest_file`` satisfies (for approvers).

    ``min_input_verify`` adds the ``integrity.min_input_verify`` rule;
    ``pin_case_keys`` pins the keys that signed the run's verified case
    credentials (``case_signing_keys``; an error when there is none).
    """
    data = load_manifest(manifest_file)
    facts = facts_from_manifest(data)
    doc: dict[str, Any] = {"format": FORMAT, "version": VERSION, "policy_id": policy_id}
    if description:
        doc["description"] = description
    if expires_at:
        if not _is_utc(expires_at):
            raise PolicyError("expires_at must be YYYY-MM-DDTHH:MM:SSZ")
        doc["expires_at"] = expires_at
    if facts.fingerprint_level is not None:
        doc["integrity"] = {"min_fingerprint_level": facts.fingerprint_level}
    if min_input_verify is not None:
        doc.setdefault("integrity", {})["min_input_verify"] = min_input_verify
    if pin_case_keys:
        keys = sorted(
            {
                str(c.get("signer_public_key"))
                for c in facts.case_credentials or []
                if c.get("signature") == "verified" and c.get("signer_public_key")
            }
        )
        if not keys:
            raise PolicyError(
                "--pin-case-keys: the run verified no signed case credential "
                "(run it with input_verify = warn or strict and a trusted key)"
            )
        doc["case_signing_keys"] = keys
    if facts.solver:
        doc["solvers"] = [facts.solver]
    plugins = sorted(
        {
            str(e.get("sha256"))
            for e in data.get("process_inputs", [])
            if e.get("role") == "solver_plugin" and e.get("sha256")
        }
    )
    if plugins:
        doc["plugin_sha256"] = plugins
    if facts.binary_sha256:
        doc["binary_sha256"] = [facts.binary_sha256]
    inputs = sorted(
        {str(e.get("sha256")) for e in data.get("inputs", []) if e.get("sha256")}
    )
    if inputs:
        doc["input_sha256"] = inputs
    if pin_model_input and facts.model_input_hash:
        doc["model_input_hash"] = [facts.model_input_hash]
    doc["allow_test_hooks"] = False
    # Round-trip through the strict parser: the draft must be valid.
    parse_policy(json.dumps(doc))
    return doc
