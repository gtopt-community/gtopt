# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The ``gtopt-cuts-manifest`` provenance document (format version 1).

Same members as ``manifest_to_json`` in ``source/cut_audit.cpp``; the C++
reader ignores unknown members, so converters may add source details
(``source``) without breaking it.
"""

from __future__ import annotations

import datetime as _dt
import hashlib
import json
from pathlib import Path
from typing import Any

from .canonical import PAYLOAD_SPEC, CutTable, payload_sha256, write_cut_csv
from .units import state_unit

MANIFEST_FORMAT = "gtopt-cuts-manifest"
MANIFEST_VERSION = 1
MANIFEST_SUFFIX = ".manifest.json"
SIGNATURE_SUFFIX = ".minisig"
HOURS_PER_YEAR = 8760.0


class ManifestError(ValueError):
    """A manifest cannot be parsed or has the wrong format."""


def manifest_path_for(cuts: str | Path) -> Path:
    """``<cuts>.manifest.json``."""
    return Path(str(cuts) + MANIFEST_SUFFIX)


def signature_path_for(cuts: str | Path) -> Path:
    """``<cuts>.manifest.json.minisig``."""
    return Path(str(cuts) + MANIFEST_SUFFIX + SIGNATURE_SUFFIX)


def utc_now() -> str:
    """ISO-8601 UTC timestamp (seconds)."""
    return _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def state_meaning(state: dict[str, Any]) -> str:
    """Same text as ``state_meaning`` in C++."""
    cls = state.get("class") or "element"
    name = state.get("name", "")
    attr = state.get("attribute", "efin")
    if attr == "efin":
        what = (
            f"{'stored energy' if cls == 'Battery' else 'stored volume'} of "
            f"{cls} '{name}' at the end of the phase"
        )
    else:
        what = f"state '{attr}' of {cls} '{name}' at the end of the phase"
    cunit = (state.get("coefficient") or {}).get("unit") or ("currency per state unit")
    return (
        f"coefficient = d(alpha)/d({what}) [{cunit}]: the cut reads alpha >= "
        "rhs + coef * state, so -coef is the marginal value of the state "
        "(physical = stored x scale)"
    )


def state_entry(  # pylint: disable=too-many-arguments
    header: str,
    cls: str,
    name: str,
    *,
    uid: int = -1,
    attribute: str = "efin",
    unit: str | None = None,
    scale: float = 1.0,
    currency: str = "USD",
    coefficient_scale: float = 1.0,
    source_variable: str = "",
    phases: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    """One manifest state-table entry."""
    unit = unit or state_unit(cls, attribute)
    entry: dict[str, Any] = {
        "header": header,
        "class": cls,
        "name": name,
        "uid": uid,
        "attribute": attribute,
        "state": {"unit": unit, "scale": scale},
        "coefficient": {
            "unit": "unknown" if unit == "unknown" else f"{currency}/{unit}",
            "scale": coefficient_scale,
        },
        "meaning": "",
        "source_variable": source_variable,
        "phases": phases or [],
    }
    entry["meaning"] = state_meaning(entry)
    return entry


def new_manifest(**kw: Any) -> dict[str, Any]:
    """A manifest skeleton with every member present (defaults)."""
    m: dict[str, Any] = {
        "format": MANIFEST_FORMAT,
        "format_version": MANIFEST_VERSION,
        "origin": kw.get("origin", "gtopt"),
        "status": kw.get("status", "uncertified"),
        "payload": {
            "file": "",
            "canonicalization": PAYLOAD_SPEC,
            "canonical_sha256": "",
            "file_sha256": "",
            "num_cuts": 0,
        },
        "producer": {
            "tool": kw.get("tool", "gtopt_cuts"),
            "version": kw.get("version", ""),
            "git_sha": kw.get("git_sha", ""),
            "run_id": kw.get("run_id", ""),
            "created_at": utc_now(),
            "method": kw.get("method", ""),
        },
        "case": {
            "name": kw.get("case_name", ""),
            "case_hash": kw.get("case_hash", ""),
            "planning_sha256": kw.get("planning_sha256", ""),
            "options_sha256": kw.get("options_sha256", ""),
        },
        "horizon": {
            "time_origin": "t = 0 h at the simulation start",
            "start_date": kw.get("start_date", ""),
            "hours": kw.get("horizon_hours", 0.0),
            "years": kw.get("horizon_hours", 0.0) / HOURS_PER_YEAR,
            "num_stages": kw.get("num_stages", 0),
            "num_phases": kw.get("num_phases", 0),
            "phases": kw.get("phases", []),
        },
        "representative": {
            "phase_uid": kw.get("representative_phase_uid"),
            "hours": kw.get("representative_hours", kw.get("horizon_hours", 0.0)),
            "cost_to_go_to_source_end": True,
        },
        "discount": {
            "annual_discount_rate": kw.get("annual_discount_rate", 0.0),
            "convention": kw.get("discount_convention", "stage_start_annual_compound"),
            "pv_reference": kw.get("pv_reference", "simulation_start"),
            "stage_discount_overrides": kw.get("stage_discount_overrides", False),
            "probability_folded": kw.get("probability_folded", True),
        },
        "units": {
            "currency": kw.get("currency", "USD"),
            "rhs": {
                "unit": kw.get("currency", "USD"),
                "scale": kw.get("rhs_scale", 1.0),
            },
            "scale_objective": kw.get("scale_objective", 1.0),
            "coefficients": "physical",
            "objective": "physical currency units (scale_objective undone)",
            "cut_form": "alpha >= rhs + sum(coef * state)",
        },
        "states": kw.get("states", []),
        "scenarios": {
            "cut_sharing": kw.get("cut_sharing", ""),
            "layout": kw.get("layout", "per_scene"),
            "scenes": kw.get("scenes", []),
        },
        "lineage": kw.get("lineage", []),
        "transform": {"parent_manifest_sha256": "", "operations": []},
        "certification": {"level": "", "key_id": ""},
    }
    if "source" in kw:
        m["source"] = kw["source"]
    return m


def fill_payload(manifest: dict[str, Any], table: CutTable, csv_name: str) -> str:
    """Set the payload members from @table; returns the CSV text."""
    text = write_cut_csv(table)
    manifest["payload"].update(
        {
            "file": csv_name,
            "canonicalization": PAYLOAD_SPEC,
            "canonical_sha256": payload_sha256(table),
            "file_sha256": hashlib.sha256(text.encode()).hexdigest(),
            "num_cuts": len(table.rows),
        }
    )
    return text


def dump_manifest(manifest: dict[str, Any]) -> str:
    """Serialize (2-space indent, trailing newline)."""
    return json.dumps(manifest, indent=2, ensure_ascii=False) + "\n"


def parse_manifest(text: str) -> dict[str, Any]:
    """Parse and check format / version."""
    try:
        doc = json.loads(text)
    except json.JSONDecodeError as exc:
        raise ManifestError(f"malformed manifest JSON ({exc})") from exc
    if not isinstance(doc, dict) or doc.get("format") != MANIFEST_FORMAT:
        raise ManifestError(f"not a {MANIFEST_FORMAT} document")
    version = doc.get("format_version")
    if not isinstance(version, int) or not 1 <= version <= MANIFEST_VERSION:
        raise ManifestError(f"unsupported manifest format_version {version}")
    return doc


def load_manifest(cuts: str | Path) -> tuple[dict[str, Any], bytes] | None:
    """The manifest of a cut file and its raw bytes, or ``None``."""
    path = manifest_path_for(cuts)
    if not path.is_file():
        return None
    raw = path.read_bytes()
    return parse_manifest(raw.decode("utf-8")), raw


def sha256_bytes(data: bytes) -> str:
    """SHA-256 hex."""
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: str | Path) -> str:
    """SHA-256 hex of a file (streamed)."""
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()
