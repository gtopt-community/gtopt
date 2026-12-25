# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI for LP fingerprint (compute, verify, compare) and run manifests."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from gtopt_shared.check_options import parse_args_checked

from ._case import add_case_subcommands
from ._manifest import (
    Finding,
    ManifestError,
    diff_manifests,
    load_manifest,
    verify_manifest,
)
from ._minisign import MinisignError, parse_public_keys
from ._network import (
    compare_network_fingerprints,
    diff_network_rows,
    load_network_fingerprints,
    load_network_rows,
)
from ._policy import (
    PolicyError,
    check_run,
    draft_policy,
    load_keys,
    verify_policy,
)
from ._reproduce import reproduce
from ._values import diff_values, load_values
from ._fingerprint import (
    ComparisonResult,
    FingerprintError,
    LpFingerprint,
    compare_fingerprints,
    compute_from_lp_file,
    load_fingerprint_json,
    lp_comparable,
    write_fingerprint_json,
)


def _cmd_compute(args: argparse.Namespace) -> int:
    """Compute fingerprint from an LP file."""
    fp = compute_from_lp_file(Path(args.lp_file))

    if args.output:
        write_fingerprint_json(fp, Path(args.output))
        print(f"Fingerprint written to {args.output}")
    else:
        print(f"Structural hash: {fp.structural_hash}")
        print(f"  Columns: {len(fp.col_template)} types, {fp.stats.total_cols} total")
        print(f"  Rows:    {len(fp.row_template)} types, {fp.stats.total_rows} total")
        if fp.untracked_cols or fp.untracked_rows:
            print(f"  Untracked: {fp.untracked_cols} cols, {fp.untracked_rows} rows")

    return 0


def _cmd_verify(args: argparse.Namespace) -> int:
    """Verify LP file against a golden fingerprint JSON.

    Both sides are projected onto what an LP label carries (lowercase
    class, variable, context arity), so a gtopt-written golden
    (``lp_fingerprint_*.json``) and one computed from an LP file compare
    on equal terms.
    """
    lp_fp = compute_from_lp_file(Path(args.lp_file))
    if not lp_fp.col_template and not lp_fp.row_template:
        raise FingerprintError(
            f"{args.lp_file}: no gtopt-labelled columns or rows "
            "(was the LP written without names?)"
        )
    actual = lp_comparable(lp_fp)
    expected = lp_comparable(load_fingerprint_json(Path(args.golden)))
    result = compare_fingerprints(actual, expected)

    if result.match:
        print(f"PASS: structural fingerprints match ({actual.structural_hash[:16]}...)")
        if result.untracked_cols or result.untracked_rows:
            print(
                f"  Warning: {result.untracked_cols} untracked cols, "
                f"{result.untracked_rows} untracked rows"
            )
        return 0

    print("FAIL: structural fingerprints differ")
    print(f"  Actual:   {actual.structural_hash}")
    print(f"  Expected: {expected.structural_hash}")
    _print_diff(result)
    return 1


def _cmd_compare(args: argparse.Namespace) -> int:
    """Compare two fingerprint JSON files."""
    actual = load_fingerprint_json(Path(args.actual))
    expected = load_fingerprint_json(Path(args.expected))
    result = compare_fingerprints(actual, expected)

    if result.match:
        print(f"PASS: structural fingerprints match ({actual.structural_hash[:16]}...)")
        _print_stats(actual, expected)
        return 0

    print("FAIL: structural fingerprints differ")
    print(f"  Actual:   {actual.structural_hash}")
    print(f"  Expected: {expected.structural_hash}")
    _print_diff(result)
    _print_stats(actual, expected)
    return 1


def _print_diff(result: ComparisonResult) -> None:
    """Print structural differences."""
    if result.added_cols:
        print(f"\n  Added columns ({len(result.added_cols)}):")
        for e in result.added_cols:
            print(f"    + {e.class_name}.{e.variable_name} ({e.context_type})")
    if result.removed_cols:
        print(f"\n  Removed columns ({len(result.removed_cols)}):")
        for e in result.removed_cols:
            print(f"    - {e.class_name}.{e.variable_name} ({e.context_type})")
    if result.added_rows:
        print(f"\n  Added rows ({len(result.added_rows)}):")
        for e in result.added_rows:
            print(f"    + {e.class_name}.{e.variable_name} ({e.context_type})")
    if result.removed_rows:
        print(f"\n  Removed rows ({len(result.removed_rows)}):")
        for e in result.removed_rows:
            print(f"    - {e.class_name}.{e.variable_name} ({e.context_type})")


def _print_stats(actual: LpFingerprint, expected: LpFingerprint) -> None:
    """Print stats comparison (informational)."""
    a_stats = actual.stats
    e_stats = expected.stats
    if (
        a_stats.total_cols != e_stats.total_cols
        or a_stats.total_rows != e_stats.total_rows
    ):
        print(
            f"\n  Stats (informational):"
            f"\n    Cols: {a_stats.total_cols} (actual) vs {e_stats.total_cols} (expected)"
            f"\n    Rows: {a_stats.total_rows} (actual) vs {e_stats.total_rows} (expected)"
        )


def _parse_rebase(items: list[str] | None) -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    for item in items or []:
        old, sep, new = item.partition("=")
        if not sep or not old:
            raise ManifestError(f"--rebase expects OLD=NEW, got '{item}'")
        out.append((old, new))
    return out


def _print_finding(f: Finding) -> None:
    line = f"  {f.status.upper():9s} {f.role:18s} {f.path}"
    if f.status in ("changed", "mismatch"):
        line += f"\n            expected {f.expected}\n            actual   {f.actual}"
    elif f.status == "missing":
        line += f"\n            expected {f.expected}"
    print(line)


def _cmd_manifest_verify(args: argparse.Namespace) -> int:
    """Re-hash every input of a run manifest."""
    report = verify_manifest(
        Path(args.manifest),
        rebase=_parse_rebase(args.rebase),
        check_process=not args.inputs_only,
        check_outputs=args.check_outputs,
    )
    problems = report.problems()
    checked = len(report.findings)
    if not problems:
        print(f"PASS: manifest {report.manifest_id}: {checked} item(s) verified")
        if args.verbose:
            for f in report.findings:
                _print_finding(f)
        return 0
    print(
        f"FAIL: manifest {report.manifest_id}: {len(problems)} of "
        f"{checked} item(s) differ"
    )
    for f in report.findings if args.verbose else problems:
        _print_finding(f)
    return 1


def _cmd_manifest_show(args: argparse.Namespace) -> int:
    """Summarise a run manifest."""
    data = load_manifest(Path(args.manifest))
    gt = data.get("gtopt") or {}
    solver = data.get("solver") or {}
    print(f"manifest_id      : {data['manifest_id']}")
    if data.get("parent_manifest_id"):
        print(f"parent           : {data['parent_manifest_id']}")
    print(f"status           : {data.get('status', '')}")
    print(f"gtopt            : {gt.get('version', '')} ({gt.get('revision', '')})")
    print(f"solver           : {solver.get('name', '')} {solver.get('version', '')}")
    print(f"model_input_hash : {data.get('model_input_hash', '')}")
    print(f"inputs_digest    : {data.get('inputs_digest', '')}")
    inputs = data.get("inputs", [])
    roles: dict[str, int] = {}
    for e in inputs:
        roles[str(e["role"])] = roles.get(str(e["role"]), 0) + 1
    print(f"inputs           : {len(inputs)} file(s)")
    for role, n in sorted(roles.items()):
        print(f"  {role:18s} {n}")
    print(f"process inputs   : {len(data.get('process_inputs', []))} file(s)")
    return 0


def _cmd_manifest_diff(args: argparse.Namespace) -> int:
    """Input-level differences between two run manifests."""
    diffs = diff_manifests(Path(args.a), Path(args.b))
    if not diffs:
        print("SAME: both runs read identical inputs with the same options")
        return 0
    print(f"DIFF: {len(diffs)} difference(s)")
    for f in diffs:
        _print_finding(f)
    return 1


def _cmd_values_check(args: argparse.Namespace) -> int:
    """Recompute the value Merkle tree of a level >= 2 fingerprint."""
    values = load_values(Path(args.fingerprint))
    n_elem = sum(len(c["elements"]) for c in values["classes"])
    print(
        f"PASS: value tree consistent ({len(values['classes'])} classes, "
        f"{n_elem} elements, exact {values['exact'][:16]}...)"
    )
    return 0


def _cmd_values_diff(args: argparse.Namespace) -> int:
    """Name the elements whose values differ between two fingerprints."""
    variant = "rounded" if args.rounded else "exact"
    diffs = diff_values(Path(args.a), Path(args.b), variant)
    if not diffs:
        print(f"SAME: {variant} value digests match")
        return 0
    print(f"DIFF: {len(diffs)} element(s) differ ({variant} digests)")
    for d in diffs:
        target = d.class_name if d.uid is None else f"{d.class_name} uid={d.uid}"
        extra = f"  ({d.detail})" if d.detail else ""
        print(f"  {d.status.upper():8s} {target}{extra}")
    return 1


def _cmd_reproduce(args: argparse.Namespace) -> int:
    """Check that run B reproduced run A."""
    report = reproduce(
        Path(args.a),
        Path(args.b),
        rtol=args.rtol,
        atol=args.atol,
        allow_input_changes=args.allow_input_changes,
    )
    for c in report.checks:
        if args.verbose or c.status != "ok":
            print(f"  {c.status.upper():8s} {c.what:20s} {c.detail}")
    n_ok = sum(c.status == "ok" for c in report.checks)
    if report.ok:
        print(f"REPRODUCED: {n_ok} check(s) passed")
        return 0
    print("NOT REPRODUCED")
    return 1


def _add_reproduce_parser(subparsers: argparse._SubParsersAction) -> None:
    p_rep = subparsers.add_parser(
        "reproduce",
        help="Check that a re-run (B) reproduced a run (A): same inputs and "
        "options, identical LP hashes, results within tolerance",
    )
    p_rep.add_argument("a", help="Output directory of the reference run")
    p_rep.add_argument("b", help="Output directory of the re-run")
    p_rep.add_argument(
        "--rtol", type=float, default=1e-6, help="Relative tolerance (1e-6)"
    )
    p_rep.add_argument(
        "--atol", type=float, default=1e-9, help="Absolute tolerance (1e-9)"
    )
    p_rep.add_argument(
        "--allow-input-changes",
        action="store_true",
        help="Report input differences without failing",
    )
    p_rep.add_argument("-v", "--verbose", action="store_true", help="List every check")
    p_rep.set_defaults(func=_cmd_reproduce)


def _add_values_parsers(subparsers: argparse._SubParsersAction) -> None:
    p_vc = subparsers.add_parser(
        "values-check",
        help="Check the value Merkle tree of a level >= 2 fingerprint JSON",
    )
    p_vc.add_argument("fingerprint", help="lp_fingerprint_*.json (level >= 2)")
    p_vc.set_defaults(func=_cmd_values_check)

    p_vd = subparsers.add_parser(
        "values-diff",
        help="Name the elements whose values differ between two fingerprints",
    )
    p_vd.add_argument("a", help="Fingerprint JSON of run A")
    p_vd.add_argument("b", help="Fingerprint JSON of run B")
    p_vd.add_argument(
        "--rounded",
        action="store_true",
        help="Compare the 12-significant-digit digests (ignore last-bit noise)",
    )
    p_vd.set_defaults(func=_cmd_values_diff)


def _keys(args: argparse.Namespace):
    return load_keys(
        Path(args.pubkey) if args.pubkey else None, getattr(args, "P", None)
    )


def _cmd_policy_verify(args: argparse.Namespace) -> int:
    """Verify the signature of a policy file and parse it."""
    try:
        policy, verified, _ = verify_policy(
            Path(args.policy),
            Path(args.signature) if args.signature else None,
            _keys(args),
        )
    except PolicyError as exc:
        print(f"FAIL: {exc}")
        return 1
    print(
        f"PASS: policy '{policy.policy_id}' signed by key {verified.key_id} "
        f"({verified.algorithm})"
    )
    print(f"  trusted comment: {verified.trusted_comment}")
    return 0


def _cmd_policy_check(args: argparse.Namespace) -> int:
    """Check a run (its manifest) against a signed policy."""
    try:
        report = check_run(
            Path(args.policy),
            Path(args.manifest),
            _keys(args),
            signature_file=Path(args.signature) if args.signature else None,
            rehash=args.rehash,
        )
    except PolicyError as exc:
        print(f"FAIL: {exc}")
        return 1
    if report.ok:
        print(
            f"PASS: the run satisfies policy '{report.policy_id}' "
            f"(signed by key {report.key_id})"
        )
        return 0
    print(
        f"FAIL: {len(report.findings)} finding(s) against policy '{report.policy_id}'"
    )
    for f in report.findings:
        print(f"  {f}")
    return 1


def _cmd_policy_init(args: argparse.Namespace) -> int:
    """Draft a policy the run of a manifest satisfies."""
    doc = draft_policy(
        Path(args.from_manifest),
        args.policy_id,
        pin_model_input=args.pin_model_input,
        expires_at=args.expires_at,
        description=args.description or "",
        min_input_verify=args.min_input_verify,
        pin_case_keys=args.pin_case_keys,
    )
    text = json.dumps(doc, indent=2) + "\n"
    if args.output:
        Path(args.output).write_text(text, encoding="utf-8")
        print(f"Draft policy written to {args.output}; review it, then sign:")
        print(f"  minisign -S -s approver.key -m {args.output}")
    else:
        sys.stdout.write(text)
    return 0


def _cmd_policy_keyid(args: argparse.Namespace) -> int:
    """Print the key id(s) of a minisign public key file."""
    for key in parse_public_keys(Path(args.pubkey_file).read_text(encoding="utf-8")):
        print(key.key_id_hex)
    return 0


def _add_key_args(p: argparse.ArgumentParser) -> None:
    p.add_argument(
        "--pubkey",
        metavar="FILE",
        help="Approver's minisign public key file (never read from the run)",
    )
    p.add_argument("-P", metavar="BASE64", help="Approver's public key (base64)")
    p.add_argument(
        "--signature",
        metavar="FILE",
        help="Detached minisign signature (default: POLICY.minisig)",
    )


def _add_policy_parser(subparsers: argparse._SubParsersAction) -> None:
    p_policy = subparsers.add_parser(
        "policy", help="Signed run policy (gtopt --policy) tools"
    )
    psub = p_policy.add_subparsers(dest="policy_command", required=True)

    p_pv = psub.add_parser("verify", help="Verify a policy signature and format")
    p_pv.add_argument("policy", help="Policy JSON file")
    _add_key_args(p_pv)
    p_pv.set_defaults(func=_cmd_policy_verify)

    p_pc = psub.add_parser("check", help="Check a run manifest against a signed policy")
    p_pc.add_argument("policy", help="Policy JSON file")
    p_pc.add_argument("--manifest", required=True, help="gtopt_manifest.json")
    _add_key_args(p_pc)
    p_pc.add_argument(
        "--rehash",
        action="store_true",
        help="Also re-hash every file the manifest lists (manifest verify)",
    )
    p_pc.set_defaults(func=_cmd_policy_check)

    p_pi = psub.add_parser(
        "init", help="Draft a policy from the manifest of an approved run"
    )
    p_pi.add_argument("--from-manifest", required=True, help="gtopt_manifest.json")
    p_pi.add_argument("--policy-id", required=True, help="Identifier of the policy")
    p_pi.add_argument("--description", help="Free-text description")
    p_pi.add_argument("--expires-at", help="Expiry, YYYY-MM-DDTHH:MM:SSZ (UTC)")
    p_pi.add_argument(
        "--pin-model-input",
        action="store_true",
        help="Pin model_input_hash (the merged gtopt_state.json; it includes "
        "the output directory, so reruns must use the same paths)",
    )
    p_pi.add_argument(
        "--min-input-verify",
        choices=("off", "warn", "strict"),
        help="Add integrity.min_input_verify: the weakest accepted "
        "integrity_options.input_verify (strict = every run verifies its "
        "case credential)",
    )
    p_pi.add_argument(
        "--pin-case-keys",
        action="store_true",
        help="Pin the keys that signed the run's case credentials "
        "(case_signing_keys): a credential signed by any other key is "
        "refused, even when it is in the case trust directory",
    )
    p_pi.add_argument("-o", "--output", help="Write the draft here (default stdout)")
    p_pi.set_defaults(func=_cmd_policy_init)

    p_pk = psub.add_parser("keyid", help="Print the key id of a minisign public key")
    p_pk.add_argument("pubkey_file", help="minisign public key file")
    p_pk.set_defaults(func=_cmd_policy_keyid)


def _cmd_network_show(args: argparse.Namespace) -> int:
    """List the per-stage network fingerprints of a manifest."""
    try:
        nets = load_network_fingerprints(Path(args.file))
    except (OSError, ValueError, KeyError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    for stage, e in sorted(nets.items()):
        print(
            f"stage {stage}: {e.get('network', '')} "
            f"({e.get('buses', 0)} buses, {e.get('ac_lines', 0)} AC lines, "
            f"{e.get('dc_lines', 0)} DC links)"
        )
    return 0


def _cmd_network_compare(args: argparse.Namespace) -> int:
    """Compare the network fingerprints of two runs (gtopt vs stability)."""
    try:
        a = load_network_fingerprints(Path(args.a))
        b = load_network_fingerprints(Path(args.b))
    except (OSError, ValueError, KeyError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    diffs = compare_network_fingerprints(a, b, args.stage or None)
    if not diffs:
        print("SAME: identical networks (physical units) in every stage")
        return 0
    print(f"DIFF: {len(diffs)} stage(s) with a different network")
    for d in diffs:
        print(f"  {d.describe()}")
    return 1


def _cmd_network_diff(args: argparse.Namespace) -> int:
    """Field-level diff of two network row tables (gtopt-network-v1)."""
    try:
        a = load_network_rows(Path(args.a))
        b = load_network_rows(Path(args.b))
    except (OSError, ValueError, KeyError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    rc = 0
    for name, doc in (("A", a), ("B", b)):
        if doc.declared is not None and doc.declared != doc.network:
            print(
                f"CORRUPT: {name} states {doc.declared} but its rows hash to "
                f"{doc.network}"
            )
            rc = 1
    diffs = diff_network_rows(a.rows, b.rows, args.rel_tol, args.abs_tol)
    if not diffs and a.network == b.network:
        print(f"SAME: {a.network} ({len(a.rows)} rows)")
        return rc
    print(f"DIFF: A {a.network}, B {b.network}: {len(diffs)} field(s)")
    for d in diffs[: args.max_lines] if args.max_lines > 0 else diffs:
        print(f"  {d.describe()}")
    if 0 < args.max_lines < len(diffs):
        print(f"  ... {len(diffs) - args.max_lines} more (--max-lines 0: all)")
    return 1


def _add_network_parser(subparsers: argparse._SubParsersAction) -> None:
    p_net = subparsers.add_parser(
        "network",
        help="Network fingerprints (physical units) of a manifest / report",
    )
    nsub = p_net.add_subparsers(dest="network_command", required=True)
    p_ns = nsub.add_parser("show", help="List the per-stage network hashes")
    p_ns.add_argument("file", help="gtopt_manifest.json or a stability report")
    p_ns.set_defaults(func=_cmd_network_show)
    p_nc = nsub.add_parser(
        "compare", help="Compare the per-stage network hashes of two files"
    )
    p_nc.add_argument("a", help="Manifest / report A")
    p_nc.add_argument("b", help="Manifest / report B")
    p_nc.add_argument(
        "--stage",
        type=int,
        action="append",
        help="Compare only this stage uid (repeatable)",
    )
    p_nc.set_defaults(func=_cmd_network_compare)
    p_nd = nsub.add_parser(
        "diff",
        help="Field-level diff of two network row tables "
        "(gtopt_stab --fingerprint --rows, or a converter's rows file)",
    )
    p_nd.add_argument("a", help="Rows document A (the source)")
    p_nd.add_argument("b", help="Rows document B")
    p_nd.add_argument(
        "--rel-tol",
        type=float,
        default=0.0,
        help="Relative tolerance (default 0: any change of the hashed text)",
    )
    p_nd.add_argument(
        "--abs-tol", type=float, default=0.0, help="Absolute tolerance (default 0)"
    )
    p_nd.add_argument(
        "--max-lines",
        type=int,
        default=50,
        help="Print at most this many differences (0: all; default 50)",
    )
    p_nd.set_defaults(func=_cmd_network_diff)


def _add_manifest_parser(subparsers: argparse._SubParsersAction) -> None:
    p_manifest = subparsers.add_parser(
        "manifest", help="Run manifest (gtopt_manifest.json) tools"
    )
    msub = p_manifest.add_subparsers(dest="manifest_command", required=True)

    p_mv = msub.add_parser("verify", help="Re-hash every input listed in a manifest")
    p_mv.add_argument("manifest", help="Path to gtopt_manifest.json")
    p_mv.add_argument(
        "--rebase",
        action="append",
        metavar="OLD=NEW",
        help="Replace the recorded path prefix OLD by NEW (repeatable)",
    )
    p_mv.add_argument(
        "--inputs-only",
        action="store_true",
        help="Skip the gtopt binary and solver plugins",
    )
    p_mv.add_argument(
        "--check-outputs",
        action="store_true",
        help="Also check gtopt.manifest_id in the Parquet outputs and "
        "the solver_status.json audit block next to the manifest",
    )
    p_mv.add_argument("-v", "--verbose", action="store_true", help="List every item")
    p_mv.set_defaults(func=_cmd_manifest_verify)

    p_ms = msub.add_parser("show", help="Summarise a manifest")
    p_ms.add_argument("manifest", help="Path to gtopt_manifest.json")
    p_ms.set_defaults(func=_cmd_manifest_show)

    p_md = msub.add_parser("diff", help="Input-level diff of two manifests")
    p_md.add_argument("a", help="Manifest of run A")
    p_md.add_argument("b", help="Manifest of run B")
    p_md.set_defaults(func=_cmd_manifest_diff)


def main(argv: list[str] | None = None) -> int:
    """Entry point for the CLI."""
    parser = argparse.ArgumentParser(
        prog="gtopt_check_fingerprint",
        description="LP structural fingerprint tool for GTOpt",
    )
    subparsers = parser.add_subparsers(dest="command", required=True)

    # compute
    p_compute = subparsers.add_parser(
        "compute", help="Compute fingerprint from an LP file"
    )
    p_compute.add_argument("lp_file", help="Path to LP file (.lp, .lp.gz, .lp.zst)")
    p_compute.add_argument("-o", "--output", help="Output JSON file path")

    # verify
    p_verify = subparsers.add_parser(
        "verify", help="Verify LP file against a golden fingerprint"
    )
    p_verify.add_argument("--lp-file", required=True, help="Path to LP file")
    p_verify.add_argument("--golden", required=True, help="Path to golden JSON")

    # compare
    p_compare = subparsers.add_parser(
        "compare", help="Compare two fingerprint JSON files"
    )
    p_compare.add_argument("--actual", required=True, help="Actual fingerprint JSON")
    p_compare.add_argument(
        "--expected", required=True, help="Expected fingerprint JSON"
    )

    _add_manifest_parser(subparsers)
    _add_network_parser(subparsers)
    _add_values_parsers(subparsers)
    _add_reproduce_parser(subparsers)
    _add_policy_parser(subparsers)
    p_case = subparsers.add_parser(
        "case", help="Input-case credentials, same as gtopt-case"
    )
    add_case_subcommands(p_case.add_subparsers(dest="case_command", required=True))

    args = parse_args_checked(parser, argv)

    commands = {
        "compute": _cmd_compute,
        "verify": _cmd_verify,
        "compare": _cmd_compare,
    }
    try:
        if hasattr(args, "func"):
            return int(args.func(args))
        return commands[args.command](args)
    except (
        OSError,
        FingerprintError,
        ManifestError,
        MinisignError,
        PolicyError,
    ) as exc:
        print(f"gtopt_check_fingerprint: error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
