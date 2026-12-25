# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-cuts inspect | verify | certify | transform | keygen``."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from pathlib import Path
from typing import Any
from gtopt_shared.check_options import parse_args_checked

from .canonical import CutFormatError, write_cut_csv
from .emit import output_format, write_cut_file
from .manifest import (
    ManifestError,
    manifest_path_for,
    new_manifest,
    parse_manifest,
    sha256_bytes,
    signature_path_for,
)
from .parquet_io import LoadedCuts, load_cut_file, read_cut_file, write_cut_parquet
from .signing import (
    MinisignError,
    generate_keypair,
    load_trusted_keys,
    parse_secret_key,
    write_keypair,
)
from .splice import (
    SpliceError,
    discount_factor_at,
    SpliceOverrides,
    SpliceTarget,
    apply_splice,
    plan_splice,
    target_from_planning,
)
from .validate import validate_cuts
from .verify import verify_cut_file

logger = logging.getLogger("gtopt_cuts")


def load_manifest(path: str | Path) -> tuple[dict[str, Any], bytes] | None:
    """The manifest of a cut file of any format (embedded, else sidecar)."""
    raw = load_cut_file(path).manifest_raw
    if raw is None:
        return None
    return parse_manifest(raw.decode("utf-8")), raw


def _out(text: str) -> None:
    sys.stdout.write(text + "\n")


def _lineage_chain(path: Path, depth: int = 0, seen: set[str] | None = None) -> None:
    seen = seen if seen is not None else set()
    try:
        loaded = load_manifest(path)
    except (CutFormatError, ManifestError, OSError, UnicodeDecodeError):
        loaded = None
    if loaded is None:
        _out(f"{'  ' * depth}- {path} (no manifest)")
        return
    m, raw = loaded
    sha = sha256_bytes(raw)
    _out(
        f"{'  ' * depth}- {path} [{m.get('origin')}/{m.get('status')}] "
        f"manifest {sha[:12]}"
    )
    if sha in seen:
        return
    seen.add(sha)
    for entry in m.get("lineage", []):
        p = Path(entry.get("path", ""))
        if entry.get("path") and p.is_file():
            _lineage_chain(p, depth + 1, seen)
        else:
            _out(
                f"{'  ' * (depth + 1)}- {entry.get('role')}: "
                f"{entry.get('path') or '?'} manifest "
                f"{str(entry.get('manifest_sha256', ''))[:12]} (not on disk)"
            )


def cmd_inspect(args: argparse.Namespace) -> int:
    """Print the manifest summary, the state table and the lineage chain."""
    cuts = load_cut_file(args.cuts)
    loaded = load_manifest(args.cuts)
    if cuts.table is None:
        _out(f"cut file   : {args.cuts} (internal SDDP Parquet, no manifest)")
    else:
        _out(
            f"cut file   : {args.cuts} [{cuts.fmt}] ({len(cuts.table.rows)} cuts, "
            f"{len(cuts.table.states)} states)"
        )
    if loaded is None:
        _out("manifest   : none (unaudited file)")
        return 0
    m, _ = loaded
    if args.json:
        _out(json.dumps(m, indent=2))
        return 0
    prod = m.get("producer", {})
    hor = m.get("horizon", {})
    disc = m.get("discount", {})
    _out(f"origin     : {m.get('origin')}  status: {m.get('status')}")
    _out(
        f"producer   : {prod.get('tool')} {prod.get('version')} "
        f"({prod.get('git_sha')}) run {prod.get('run_id')} {prod.get('created_at')}"
    )
    _out(
        f"case       : {m.get('case', {}).get('name')} hash {m.get('case', {}).get('case_hash')}"
    )
    _out(
        f"horizon    : {hor.get('hours')} h ({hor.get('years')} y), "
        f"{hor.get('num_stages')} stages, {hor.get('num_phases')} phases"
    )
    _out(
        f"discount   : rate {disc.get('annual_discount_rate')} "
        f"({disc.get('convention')}, PV at {disc.get('pv_reference')})"
    )
    _out(f"payload    : {m.get('payload', {}).get('canonical_sha256')}")
    _out("states     :")
    _out("  header | LP name | class | element | attribute | units | meaning")
    for s in m.get("states", []):
        lp = ", ".join(p.get("lp_name", "") for p in s.get("phases", [])) or "-"
        units = (
            f"state {s.get('state', {}).get('unit')} x{s.get('state', {}).get('scale')}"
            f", coef {s.get('coefficient', {}).get('unit')} "
            f"x{s.get('coefficient', {}).get('scale')}"
        )
        _out(
            f"  {s.get('header')} | {lp} | {s.get('class')} | {s.get('name')} "
            f"(uid {s.get('uid')}) | {s.get('attribute')} | {units} | "
            f"{s.get('meaning')}"
        )
    _out("lineage    :")
    _lineage_chain(Path(args.cuts))
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    """Verify; exit 1 under --strict when the file is not trusted."""
    keys = load_trusted_keys(args.trust_dir)
    r = verify_cut_file(args.cuts, keys)
    _out(
        f"{args.cuts}: payload {'ok' if r.payload_ok else 'MISMATCH'}, "
        f"signature {r.signature_state}" + (f" (key {r.key_id})" if r.key_id else "")
    )
    for p in r.problems:
        _out(f"  problem: {p}")
    for n in r.notes:
        _out(f"  note: {n}")
    if args.strict and not r.trusted:
        return 1
    return 0 if r.payload_ok or not r.has_manifest else 1


def _check_compat(table: Any, case: Path) -> list[str]:
    target = target_from_planning(case)
    names = {(e.cls, e.name) for e in target.elements} | {
        ("", e.name) for e in target.elements
    }
    issues = []
    for h in table.states:
        cls, _, rest = h.partition(":") if ":" in h else ("", "", h)
        name = rest.rsplit(":", 1)[0] if cls and rest.count(":") else rest
        if (cls, name) not in names:
            issues.append(f"state '{h}' is not an element of {case}")
    return issues


def cmd_certify(args: argparse.Namespace) -> int:
    """Check compatibility (and optionally validity), then sign."""
    key = parse_secret_key(Path(args.key).read_text(encoding="ascii"))
    cuts = load_cut_file(args.cuts)
    if cuts.fmt == "internal":
        _out(
            "refusing to certify an internal SDDP cut file: convert it first "
            "('gtopt-cuts convert IN OUT.parquet')"
        )
        return 1
    table = read_cut_file(args.cuts)
    loaded = load_manifest(args.cuts)
    if loaded is None:
        m = new_manifest(origin=args.origin)
    else:
        m, _ = loaded
        if m.get("payload", {}).get("canonical_sha256") not in ("", None) and (
            verify_cut_file(args.cuts, []).payload_ok is False
        ):
            _out("refusing to certify: the payload does not match its manifest")
            return 1
    if args.case:
        issues = _check_compat(table, Path(args.case))
        for i in issues:
            _out(f"  compatibility: {i}")
        if issues and not args.allow_missing:
            _out("refusing to certify (pass --allow-missing to accept)")
            return 1
    level = "imported"
    if args.validate:
        if not args.tail_case or not args.gtopt:
            _out("--validate needs --tail-case and --gtopt")
            return 2
        res = validate_cuts(
            table, Path(args.tail_case), args.gtopt, samples=args.samples
        )
        for v in res.violations:
            _out(f"  INVALID: {v}")
        if not res.ok:
            _out(f"validation failed ({len(res.violations)} violation(s))")
            return 1
        _out(f"validated on {res.samples} sampled state(s)")
        level = "validated"
    write_cut_file(table, m, args.cuts, sign_key=key, level=level, fmt=cuts.fmt)
    _out(f"{args.cuts}: certified '{level}' by key {key.key_id_hex}")
    return 0


def _overrides(args: argparse.Namespace) -> SpliceOverrides:
    return SpliceOverrides(
        scale=args.scale,
        phase_map=args.phase_map or "",
        state_map=args.state_map or "",
        source_discount_rate=args.source_discount_rate,
        target_discount_rate=args.target_discount_rate,
        pv_offset_hours=args.pv_offset_hours,
        target_currency=args.target_currency or "",
        fail_on_missing_state=args.missing_state == "fail",
        target_stage_discount=getattr(args, "target_discount", "stage") == "stage",
    )


def cmd_transform(args: argparse.Namespace) -> int:
    """Write a NEW cut file (origin transform, parent hash, operations)."""
    table = read_cut_file(args.cuts)
    loaded = load_manifest(args.cuts)
    parent, parent_sha = (None, "")
    if loaded is not None:
        parent, raw = loaded
        parent_sha = sha256_bytes(raw)
    target = target_from_planning(*args.target) if args.target else SpliceTarget()
    if args.auto and not args.target:
        _out("--auto needs --target <planning.json>")
        return 2
    plan = plan_splice(
        table,
        parent,
        target,
        _overrides(args),
        automatic=args.auto,
        role=args.role.replace("-", "_"),
    )
    for line in plan.log:
        logger.info("splice: %s", line)
    for w in plan.warnings:
        logger.warning("splice: %s", w)
    out = apply_splice(table, plan)
    m = json.loads(json.dumps(parent)) if parent else new_manifest()
    m["origin"] = "transform"
    m["status"] = "uncertified"
    m["certification"] = {"level": "", "key_id": ""}
    m["transform"] = {
        "parent_manifest_sha256": parent_sha,
        "operations": plan.operations(),
    }
    m["lineage"] = [
        {
            "role": "parent",
            "manifest_sha256": parent_sha,
            "path": str(args.cuts),
            "origin": (parent or {}).get("origin", "unknown"),
        }
    ]
    if args.auto and plan.manual_scale is None:
        # the automatic splice divided out any folded source probability
        # (scene_factor = 1/p_s): the rows are now at unit probability,
        # and a later splice must not divide them again
        m["discount"] = dict(m.get("discount", {}))
        m["discount"]["probability_folded"] = False
    if args.auto and plan.hot_start:
        m["discount"] = dict(m.get("discount", {}))
        m["discount"]["annual_discount_rate"] = target.annual_discount_rate
        m["discount"]["stage_discount_overrides"] = target.stage_discount_overrides
        m.setdefault("horizon", {})["phases"] = [
            {
                "uid": p.uid,
                "start_hours": p.start_hours,
                "end_hours": p.end_hours,
                "num_stages": p.num_stages,
                "discount_factor_end": discount_factor_at(
                    target.annual_discount_rate, p.end_hours
                )
                * p.discount_override_end,
                "discount_factor_last": discount_factor_at(
                    target.annual_discount_rate, p.end_hours
                )
                * p.discount_override_last,
            }
            for p in target.phases
        ]
    elif args.auto:
        m["representative"] = {
            "phase_uid": None,
            "hours": target.horizon_hours,
            "cost_to_go_to_source_end": True,
        }
        m.setdefault("discount", {})["annual_discount_rate"] = (
            target.annual_discount_rate
        )
    write_cut_file(out, m, args.output, quiet_unsigned=True, fmt=args.to)
    _out(
        f"{args.output}: {len(out.rows)} cuts written (uncertified until "
        "'gtopt-cuts certify')"
    )
    return 0


def _write_sidecar(path: Path, raw: bytes | None) -> None:
    if raw is not None:
        path.write_bytes(raw)
    elif path.exists():
        path.unlink()  # never leave a stale sidecar next to the new file


def cmd_convert(args: argparse.Namespace) -> int:
    """Text <-> Parquet; the manifest and signature bytes are kept as is."""
    src: LoadedCuts = load_cut_file(args.cuts)
    if src.table is None:
        _out(
            f"{args.cuts}: internal SDDP cut file without a manifest: nothing to convert"
        )
        return 1
    out = Path(args.output)
    if out.resolve() == Path(args.cuts).resolve():
        _out("refusing to convert a file onto itself")
        return 2
    fmt = output_format(out, args.to)
    if fmt == "parquet":
        write_cut_parquet(out, src.table, src.manifest_raw, src.signature_raw)
        for side in (manifest_path_for(out), signature_path_for(out)):
            if side.exists():
                side.unlink()
    else:
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(write_cut_csv(src.table), encoding="utf-8")
        _write_sidecar(manifest_path_for(out), src.manifest_raw)
        _write_sidecar(signature_path_for(out), src.signature_raw)
    _out(
        f"{out}: {len(src.table.rows)} cuts written as {fmt} "
        f"(from {src.fmt}; manifest {'kept' if src.manifest_raw else 'none'}, "
        f"signature {'kept' if src.signature_raw else 'none'})"
    )
    return 0


def cmd_keygen(args: argparse.Namespace) -> int:
    """Generate a minisign-compatible key pair (secret key mode 0600)."""
    key = generate_keypair()
    write_keypair(key, Path(args.secret), Path(args.public))
    _out(
        f"key {key.key_id_hex}: secret {args.secret} (keep it OUT of the repo), "
        f"public {args.public}"
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    p = argparse.ArgumentParser(
        prog="gtopt-cuts",
        description="Inspect, verify, certify, transform and convert auditable "
        "gtopt Benders cut files (CSV + manifest + minisign signature, or "
        "Parquet with the manifest embedded).",
    )
    p.add_argument("-v", "--verbose", action="store_true")
    sub = p.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("inspect", help="manifest, state table and lineage")
    s.add_argument("cuts")
    s.add_argument("--json", action="store_true", help="dump the raw manifest")
    s.set_defaults(func=cmd_inspect)

    s = sub.add_parser("verify", help="payload hash + signature")
    s.add_argument("cuts")
    s.add_argument("--trust-dir", default=None)
    s.add_argument("--strict", action="store_true")
    s.set_defaults(func=cmd_verify)

    s = sub.add_parser("certify", help="check, (validate,) and sign")
    s.add_argument("cuts")
    s.add_argument("--key", required=True, help="unencrypted minisign secret key")
    s.add_argument("--case", help="planning JSON the cuts must fit")
    s.add_argument("--allow-missing", action="store_true")
    s.add_argument(
        "--origin", default="gtopt", help="origin for a file without manifest"
    )
    s.add_argument("--validate", action="store_true", help="costly lower-bound check")
    s.add_argument("--tail-case", help="tail planning JSON for --validate")
    s.add_argument("--gtopt", help="gtopt binary for --validate")
    s.add_argument("--samples", type=int, default=3)
    s.set_defaults(func=cmd_certify)

    s = sub.add_parser("transform", help="write a transformed copy")
    s.add_argument("cuts")
    s.add_argument("-o", "--output", required=True)
    s.add_argument("--auto", action="store_true", help="splice from the manifests")
    s.add_argument("--target", nargs="*", help="target planning JSON file(s)")
    s.add_argument("--scale", type=float)
    s.add_argument("--phase-map")
    s.add_argument("--state-map")
    s.add_argument("--source-discount-rate", type=float)
    s.add_argument("--target-discount-rate", type=float)
    s.add_argument(
        "--target-discount",
        choices=("stage", "annual"),
        default="stage",
        help="target PV factor: annual factor x the stage discount_factor "
        "override (stage, default) or the annual factor only (annual)",
    )
    s.add_argument("--pv-offset-hours", type=float)
    s.add_argument("--target-currency")
    s.add_argument("--missing-state", choices=("drop", "fail"), default="drop")
    s.add_argument(
        "--role",
        choices=("boundary", "hot-start"),
        default="boundary",
        help="boundary: select one phase; hot-start: keep and map every phase",
    )
    s.add_argument(
        "--to", choices=("text", "parquet"), help="output format (default: suffix)"
    )
    s.set_defaults(func=cmd_transform)

    s = sub.add_parser("convert", help="text <-> Parquet (manifest + signature kept)")
    s.add_argument("cuts")
    s.add_argument("output")
    s.add_argument(
        "--to", choices=("text", "parquet"), help="output format (default: suffix)"
    )
    s.set_defaults(func=cmd_convert)

    s = sub.add_parser("keygen", help="new Ed25519 key pair (minisign format)")
    s.add_argument("--secret", required=True)
    s.add_argument("--public", required=True)
    s.set_defaults(func=cmd_keygen)
    return p


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(levelname)s %(message)s",
    )
    try:
        return int(args.func(args))
    except (
        CutFormatError,
        ManifestError,
        MinisignError,
        SpliceError,
        OSError,
        ValueError,
    ) as exc:
        _out(f"error: {exc}")
        return 2
