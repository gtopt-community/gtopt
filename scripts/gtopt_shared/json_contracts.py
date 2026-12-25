# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Machine-readable snapshot of gtopt's C++ JSON input contract.

The C++ source of truth for every JSON key gtopt accepts is the set of
``daw::json::json_data_contract<T>`` member lists in
``include/gtopt/json/json_*.hpp``; the parser is strict
(``UseExactMappingsByDefault::yes``), so any key not declared there — and
not rewritten first by the naming-dialect canonicaliser
(``share/gtopt/naming_dialects.json``) — makes gtopt reject the input.

This module turns those headers into a small JSON snapshot
(``gtopt_shared/data/json_contracts.json``, shipped in the wheel) and
offers :func:`find_schema_problems`, a key walker that reports every
unknown or deprecated key of a planning dict *before* gtopt is run.

The snapshot is regenerated from the headers with::

    python -m gtopt_shared.json_contracts --update

and ``gtopt_shared/tests/test_json_contracts_sync.py`` fails when it is
stale, or when one of the Python mirrors of the contract (igtopt field
metadata / sheets, options partitions, naming dialects, ...) drifts.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path
from typing import Any

#: Bundled snapshot (relative to this package).
SNAPSHOT_RELPATH = ("data", "json_contracts.json")

#: Root contract of a planning file.
ROOT_TYPE = "Planning"

#: Keys the C++ contract still parses ONLY to translate them onto the
#: FutureCost element (``resolve_future_cost_aliases`` in
#: ``source/future_cost_aliases.cpp``).  Tools must not emit them.
#: ``{contract type: {legacy key: replacement}}``.
DEPRECATED_KEYS: dict[str, dict[str, str]] = {
    "SddpOptions": {
        "boundary_cuts_file": "future_cost_array[].cuts_file",
        "boundary_cuts_mode": "future_cost_array[].mode",
        "boundary_cut_sharing_mode": "future_cost_array[].sharing",
        "boundary_cuts_mean_shift": "future_cost_array[].mean_shift",
        "boundary_max_iterations": "future_cost_array[].iteration_limit",
        "missing_cut_var_mode": "future_cost_array[].missing_cut_var_mode",
    },
    "MonolithicOptions": {
        "boundary_cuts_file": "future_cost_array[].cuts_file",
        "boundary_cuts_mode": "future_cost_array[].mode",
        "boundary_cut_sharing_mode": "future_cost_array[].sharing",
        "boundary_max_iterations": "future_cost_array[].iteration_limit",
    },
    "Simulation": {
        "boundary_cuts_file": "future_cost_array[].cuts_file",
        "boundary_cuts_valuation": "future_cost_array[].valuation",
    },
}

#: Keys of removed features the C++ contract still parses ONLY so old
#: inputs load; gtopt ignores them with a warning.  Tools must not emit
#: them.  ``{contract type: {key: why}}``.
REMOVED_KEYS: dict[str, dict[str, str]] = {
    "ModelOptions": {
        "transition_status_rows": "commitment status rows removed 2026-11-26",
    },
    "Commitment": {
        "transition_status_rows": "commitment status rows removed 2026-11-26",
    },
    "SddpOptions": {
        "simulation_state_mode": "simulation re-run on the training trajectory removed 2026-12-17",
    },
}

# ── header parsing ─────────────────────────────────────────────────────────

_CONTRACT_RE = re.compile(r"struct\s+json_data_contract\s*<\s*([A-Za-z_][\w:]*)\s*>")
_MEMBER_LIST_RE = re.compile(r"json_member_list\s*<")
_MEMBER_RE = re.compile(r'^(json_\w+?)\s*<\s*"([^"]+)"\s*(?:,(.*))?>$', re.DOTALL)
_COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)


def _strip_comments(text: str) -> str:
    """Remove C/C++ comments (string literals in contracts never hold them)."""
    return _COMMENT_RE.sub("", text)


def _matching_angle(text: str, start: int) -> int:
    """Index of the ``>`` closing the ``<`` at ``text[start]``."""
    depth = 0
    for i in range(start, len(text)):
        ch = text[i]
        if ch == "<":
            depth += 1
        elif ch == ">":
            depth -= 1
            if depth == 0:
                return i
    raise ValueError("unbalanced '<' in json_member_list")


def _split_top_level(args: str) -> list[str]:
    """Split a template argument list on commas at nesting depth 0."""
    out: list[str] = []
    depth = 0
    cur: list[str] = []
    for ch in args:
        if ch in "<([{":
            depth += 1
        elif ch in ">)]}":
            depth -= 1
        if ch == "," and depth == 0:
            out.append("".join(cur).strip())
            cur = []
        else:
            cur.append(ch)
    tail = "".join(cur).strip()
    if tail:
        out.append(tail)
    return out


#: gtopt-defined member aliases and the daw kind they expand to
#: (``json_tbstb_null`` = nullable variant, see json_field_sched.hpp;
#: ``json_pass_solver_options_null`` = nullable ``SolverOptions`` class parsed
#: with the per-pass constructor, see json_solver_options.hpp;
#: ``json_ampl_options_null`` = nullable module -> param -> value map, a
#: daw key-value object, see json_ampl_options.hpp).  A plain
#: ``json_key_value`` is a JSON object in the engine's schema too.
_ALIAS_KINDS = {
    "tbstb": "variant",
    "pass_solver_options": "class",
    "ampl_options": "class",
    "key_value": "class",
}

#: Aliases whose value type is fixed by the alias itself (no type argument).
_ALIAS_NESTED = {"json_pass_solver_options_null": "SolverOptions"}


def _member_kind(kind: str) -> str:
    """Daw member kind without the ``json_`` / ``_null`` / ``_raw`` decoration."""
    base = re.sub(r"^json_|_null$|_raw$", "", kind).removesuffix("_raw")
    return _ALIAS_KINDS.get(base, base)


def _norm_type(name: str) -> str:
    return re.sub(r"\s+", "", name).removeprefix("gtopt::")


def _unwrap_candidates(arg: str) -> list[str]:
    """Candidate contract type names for a member's C++ type argument."""
    t = _norm_type(arg)
    cands = [t]
    for wrapper in ("std::optional<", "Array<", "std::vector<"):
        if t.startswith(wrapper) and t.endswith(">"):
            cands.append(_norm_type(t[len(wrapper) : -1]))
    cands += [c[3:] for c in list(cands) if c.startswith("Opt") and len(c) > 3]
    return cands


def parse_contract_headers(json_dir: Path) -> dict[str, dict[str, Any]]:
    """Parse every ``json_*.hpp`` under ``json_dir``.

    Returns ``{type: {"header": str, "fields": [key, ...],
    "required": [key, ...], "kinds": {key: kind}, "nested": {key: type}}}``
    where ``required`` lists the non-nullable members and ``kind`` is the
    daw member kind without the ``json_`` / ``_null`` / ``_raw`` decoration
    (``number``, ``string``, ``bool``, ``variant``, ``array``, ``class``,
    ``custom``), ``nested`` maps a ``json_class`` / ``json_array`` member to
    the contract type of its value (or of its elements) when that type has
    a contract of its own.
    """
    raw: dict[str, dict[str, Any]] = {}
    for path in sorted(Path(json_dir).glob("json_*.hpp")):
        text = _strip_comments(path.read_text(encoding="utf-8"))
        for cm in _CONTRACT_RE.finditer(text):
            ml = _MEMBER_LIST_RE.search(text, cm.end())
            if ml is None:
                continue
            # Only accept the member list that belongs to this contract
            # (before the next contract declaration).
            nxt = _CONTRACT_RE.search(text, cm.end())
            if nxt is not None and ml.start() > nxt.start():
                continue
            open_idx = ml.end() - 1
            close_idx = _matching_angle(text, open_idx)
            members = _split_top_level(text[open_idx + 1 : close_idx])
            fields: list[str] = []
            required: list[str] = []
            type_args: dict[str, tuple[str, list[str]]] = {}
            for member in members:
                mm = _MEMBER_RE.match(member.strip())
                if mm is None:
                    continue
                kind, key = mm.group(1), mm.group(2)
                args = _split_top_level(mm.group(3) or "")
                if key not in fields:
                    fields.append(key)
                    if "_null" not in kind:
                        required.append(key)
                type_args[key] = (kind, args)
            type_name = _norm_type(cm.group(1))
            if type_name in raw:
                raise ValueError(
                    f"duplicate json_data_contract<{type_name}> in "
                    f"{raw[type_name]['header']} and {path.name}"
                )
            raw[type_name] = {
                "header": path.name,
                "fields": fields,
                "required": required,
                "kinds": {
                    k: _member_kind(kind) for k, (kind, _args) in type_args.items()
                },
                "_type_args": type_args,
            }

    known = set(raw)
    for info in raw.values():
        nested: dict[str, str] = {}
        for key, (kind, args) in info.pop("_type_args").items():
            fixed = _ALIAS_NESTED.get(kind)
            if fixed is not None and fixed in known:
                nested[key] = fixed
                continue
            if not args or not kind.startswith(("json_class", "json_array")):
                continue
            ordered = [args[-1], args[0]] if kind.startswith("json_array") else args
            for arg in ordered:
                hit = next((c for c in _unwrap_candidates(arg) if c in known), None)
                if hit is not None:
                    nested[key] = hit
                    break
        info["nested"] = nested
    return raw


def parse_dialect_aliases(dialects_file: Path) -> list[str]:
    """Alternative keys the JSON-input canonicaliser rewrites.

    Only the global ``aliases[]`` section applies to JSON input;
    ``class_aliases[]`` is consulted by the AMPL resolver alone, so a
    class-scoped alias in a planning file is still rejected.
    """
    raw = json.loads(Path(dialects_file).read_text(encoding="utf-8"))
    return sorted({str(row["alt"]) for row in raw.get("aliases", []) if row.get("alt")})


def parse_foreign_sections(header: Path) -> list[str]:
    """Top-level planning keys owned by other tools (gtopt-stability).

    The single source is ``k_foreign_planning_sections`` in
    ``include/gtopt/json/json_foreign_sections.hpp``: gtopt skips these
    top-level members with a warning, so the key walker must accept them
    at the root (and only there).
    """
    if not header.is_file():
        return []
    text = header.read_text(encoding="utf-8")
    return sorted(set(re.findall(r'\.key\s*=\s*"([A-Za-z0-9_]+)"', text)))


def build_snapshot(repo_root: Path) -> dict[str, Any]:
    """Build the snapshot dict from a source checkout."""
    json_dir = repo_root / "include" / "gtopt" / "json"
    dialects = repo_root / "share" / "gtopt" / "naming_dialects.json"
    return {
        "_doc": (
            "GENERATED by `python -m gtopt_shared.json_contracts --update` "
            "from include/gtopt/json/json_*.hpp and "
            "share/gtopt/naming_dialects.json.  Do not edit by hand."
        ),
        "root": ROOT_TYPE,
        "types": parse_contract_headers(json_dir),
        "dialect_aliases": parse_dialect_aliases(dialects),
        "foreign_sections": parse_foreign_sections(
            json_dir / "json_foreign_sections.hpp"
        ),
    }


def find_repo_root(start: Path | None = None) -> Path | None:
    """Closest ancestor holding ``include/gtopt/json`` (None outside a checkout)."""
    here = (start or Path(__file__)).resolve()
    for parent in [here, *here.parents]:
        if (parent / "include" / "gtopt" / "json").is_dir():
            return parent
    return None


def snapshot_path() -> Path:
    return Path(__file__).resolve().parent.joinpath(*SNAPSHOT_RELPATH)


@lru_cache(maxsize=1)
def load_snapshot() -> dict[str, Any]:
    """The bundled snapshot (see :data:`SNAPSHOT_RELPATH`)."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.resources import package_data_file

    path = package_data_file(
        "gtopt_shared", *SNAPSHOT_RELPATH, purpose="gtopt JSON contract snapshot"
    )
    return json.loads(path.read_text(encoding="utf-8"))


def contract_fields(type_name: str) -> list[str]:
    """Canonical JSON keys of contract ``type_name`` (empty when unknown)."""
    info = load_snapshot()["types"].get(type_name)
    return list(info["fields"]) if info else []


def array_types(section: str = "System") -> dict[str, str]:
    """``{array key: element contract type}`` of ``System`` / ``Simulation``."""
    info = load_snapshot()["types"][section]
    return {k: t for k, t in info["nested"].items() if k.endswith("_array")}


# ── live contract from ``gtopt --json-schema`` ─────────────────────────────

#: Accepted values of :func:`load_contract_types`'s ``source``.
CONTRACT_SOURCES = ("auto", "gtopt", "snapshot")

#: Keys compared between the live schema and the header snapshot.
COMPARED_KEYS = ("fields", "required", "kinds", "nested")


def _ref_name(prop: dict[str, Any]) -> str | None:
    ref = prop.get("$ref")
    if isinstance(ref, str) and ref.startswith("#/$defs/"):
        return ref.removeprefix("#/$defs/")
    return None


def _schema_kind(prop: dict[str, Any]) -> str:
    """Snapshot ``kind`` vocabulary for one JSON-Schema property."""
    if _ref_name(prop) is not None:
        return "class"
    if "oneOf" in prop:
        return "variant"
    return {
        "array": "array",
        "boolean": "bool",
        "integer": "number",
        "number": "number",
        "object": "class",
    }.get(str(prop.get("type")), "string")


def types_from_json_schema(schema: dict[str, Any]) -> dict[str, dict[str, Any]]:
    """Contract types from a ``gtopt --json-schema`` dump.

    Returns the same ``{type: {"fields", "required", "kinds", "nested"}}``
    shape as :func:`parse_contract_headers` (without ``header``), one entry
    per ``$defs`` object.  ``json_custom`` members (string-converted enums)
    render as plain strings, so their kind is ``string``.
    """
    out: dict[str, dict[str, Any]] = {}
    for name, body in schema.get("$defs", {}).items():
        props: dict[str, Any] = body.get("properties", {})
        nested: dict[str, str] = {}
        for key, prop in props.items():
            target = _ref_name(prop)
            if target is None and prop.get("type") == "array":
                target = _ref_name(prop.get("items", {}))
            if target is not None:
                nested[key] = target
        out[name] = {
            "fields": list(props),
            "required": list(body.get("required", [])),
            "kinds": {k: _schema_kind(v) for k, v in props.items()},
            "nested": nested,
        }
    return out


def gtopt_json_schema(binary: str | None = None) -> dict[str, Any] | None:
    """Run ``gtopt --json-schema`` and return the parsed full input scheme.

    ``binary`` defaults to :func:`gtopt_shared.gtopt_binary.find_gtopt_binary`.
    Returns ``None`` when no binary is found, it fails, or it predates the
    full-scheme dump (an old gtopt only emitted ``PlanningOptions``).
    """
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.gtopt_binary import find_gtopt_binary

    exe = binary or find_gtopt_binary()
    if exe is None:
        return None
    try:
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            [exe, "--json-schema"],
            capture_output=True,
            text=True,
            check=False,
        )
    except OSError:
        return None
    if proc.returncode != 0:
        return None
    try:
        schema = json.loads(proc.stdout)
    except json.JSONDecodeError:
        return None
    if not isinstance(schema, dict) or ROOT_TYPE not in schema.get("$defs", {}):
        return None
    return schema


def load_contract_types(
    source: str = "auto",
    *,
    gtopt_bin: str | None = None,
    schema_file: Path | None = None,
) -> tuple[dict[str, dict[str, Any]], str]:
    """Contract types and a label naming where they came from.

    * ``schema_file`` — a saved ``gtopt --json-schema`` dump (wins);
    * ``"gtopt"`` — run the gtopt binary (``ValueError`` when unavailable);
    * ``"snapshot"`` — the bundled header snapshot;
    * ``"auto"`` — the gtopt binary when one is found, else the snapshot.
    """
    if source not in CONTRACT_SOURCES:
        raise ValueError(f"unknown contract source {source!r}")
    if schema_file is not None:
        schema = json.loads(Path(schema_file).read_text(encoding="utf-8"))
        return types_from_json_schema(schema), f"schema file {schema_file}"
    if source != "snapshot":
        schema = gtopt_json_schema(gtopt_bin)
        if schema is not None:
            return types_from_json_schema(schema), "gtopt --json-schema"
        if source == "gtopt":
            raise ValueError(
                "gtopt --json-schema is unavailable (no gtopt binary found, "
                "or it predates the full input-scheme dump); set GTOPT_BIN"
            )
    return load_snapshot()["types"], "bundled contract snapshot"


def contract_diff(
    live: dict[str, dict[str, Any]], snapshot: dict[str, dict[str, Any]]
) -> list[str]:
    """Differences between live schema types and snapshot types.

    Only the types present in ``live`` (those reachable from ``Planning``)
    are compared; ``custom`` kinds in the snapshot compare equal to the
    ``string`` the schema renders them as.
    """
    problems: list[str] = []
    for name, info in sorted(live.items()):
        snap = snapshot.get(name)
        if snap is None:
            problems.append(f"{name}: missing from the snapshot")
            continue
        for key in COMPARED_KEYS:
            want = snap.get(key)
            got = info.get(key)
            if key == "kinds" and isinstance(want, dict):
                want = {k: "string" if v == "custom" else v for k, v in want.items()}
            if want != got:
                problems.append(f"{name}.{key}: gtopt {got!r} != snapshot {want!r}")
    return problems


# ── planning key walker ────────────────────────────────────────────────────


@dataclass(frozen=True)
class SchemaIssue:
    """One key problem found by :func:`find_schema_problems`."""

    kind: str  # "unknown" | "deprecated" | "alias"
    path: str  # JSON path, e.g. "options.use_single_bus"
    key: str
    contract: str  # C++ contract type that owns the parent object
    message: str


def _hint(contract: str, key: str, types: dict[str, Any]) -> str:
    owners = sorted(t for t, info in types.items() if key in info["fields"])
    if contract == "PlanningOptions" and "ModelOptions" in owners:
        return " (model options are nested under options.model_options)"
    if owners:
        return f" (declared on {', '.join(owners[:4])})"
    return ""


def find_schema_problems(
    planning: Any,
    *,
    snapshot: dict[str, Any] | None = None,
    root_type: str | None = None,
) -> list[SchemaIssue]:
    """Walk ``planning`` against the C++ contract.

    Reports keys gtopt would reject (``unknown``), keys that are only
    parsed as deprecated aliases (``deprecated``), and naming-dialect
    aliases (``alias``: accepted, but not the canonical spelling).
    Values of scalar / schedule members are not inspected.
    """
    snap = snapshot if snapshot is not None else load_snapshot()
    types: dict[str, Any] = snap["types"]
    aliases = set(snap.get("dialect_aliases", ()))
    root = root_type or snap.get("root", ROOT_TYPE)
    foreign = set(snap.get("foreign_sections", ())) if root == ROOT_TYPE else set()
    issues: list[SchemaIssue] = []

    def walk(obj: Any, contract: str, path: str) -> None:
        if isinstance(obj, list):
            for i, item in enumerate(obj):
                walk(item, contract, f"{path}[{i}]")
            return
        if not isinstance(obj, dict):
            return
        info = types.get(contract)
        if info is None:
            return
        fields = set(info["fields"])
        deprecated = DEPRECATED_KEYS.get(contract, {})
        removed = REMOVED_KEYS.get(contract, {})
        for key, value in obj.items():
            kpath = f"{path}.{key}" if path else key
            if not path and key in foreign:
                continue  # another tool's section (gtopt skips it, warns)
            if key in removed:
                issues.append(
                    SchemaIssue(
                        "deprecated",
                        kpath,
                        key,
                        contract,
                        f"removed key '{kpath}' is ignored ({removed[key]})",
                    )
                )
            elif key in deprecated:
                issues.append(
                    SchemaIssue(
                        "deprecated",
                        kpath,
                        key,
                        contract,
                        f"deprecated key '{kpath}' → use {deprecated[key]}",
                    )
                )
            elif key not in fields:
                if key in aliases:
                    issues.append(
                        SchemaIssue(
                            "alias",
                            kpath,
                            key,
                            contract,
                            f"'{kpath}' is a naming-dialect alias, not the "
                            "canonical key",
                        )
                    )
                else:
                    issues.append(
                        SchemaIssue(
                            "unknown",
                            kpath,
                            key,
                            contract,
                            f"unknown key '{kpath}' — not a field of "
                            f"{contract}{_hint(contract, key, types)}",
                        )
                    )
                continue
            sub = info["nested"].get(key)
            if sub is not None:
                walk(value, sub, kpath)

    walk(planning, root, "")
    return issues


# ── CLI ────────────────────────────────────────────────────────────────────


def _dump(snap: dict[str, Any]) -> str:
    return json.dumps(snap, indent=1, sort_keys=True) + "\n"


def main(argv: list[str] | None = None) -> int:
    """Regenerate (``--update``) or verify (``--check``) the snapshot."""
    parser = argparse.ArgumentParser(
        prog="python -m gtopt_shared.json_contracts",
        description=__doc__.split("\n\n", 1)[0] if __doc__ else None,
    )
    group = parser.add_mutually_exclusive_group()
    group.add_argument(
        "--update", action="store_true", help="rewrite the bundled snapshot"
    )
    group.add_argument(
        "--check",
        action="store_true",
        help="exit 1 when the bundled snapshot is stale (default)",
    )
    parser.add_argument(
        "--repo-root", type=Path, default=None, help="gtopt source checkout"
    )
    args = parser.parse_args(argv)

    root = args.repo_root or find_repo_root()
    if root is None:
        print("error: gtopt source checkout not found", file=sys.stderr)
        return 2
    fresh = _dump(build_snapshot(root))
    target = snapshot_path()
    if args.update:
        target.write_text(fresh, encoding="utf-8")
        print(f"wrote {target}")
        return 0
    current = target.read_text(encoding="utf-8") if target.is_file() else ""
    if current != fresh:
        print(
            f"{target} is stale — run `python -m gtopt_shared.json_contracts --update`",
            file=sys.stderr,
        )
        return 1
    print(f"{target} is up to date")
    return 0


if __name__ == "__main__":
    sys.exit(main())
