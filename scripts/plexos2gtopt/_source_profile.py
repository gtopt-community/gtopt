# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--source-profile``: corrections that only make sense for one source.

plexos2gtopt's defaults are the clean, generic PLEXOS conversion.  Some
corrections only make sense for the bundles of one system operator: the
``cen`` profile (Coordinador Eléctrico Nacional, Chile, PCP daily
programme) sets the defaults of a few existing options to the values used
to correct those bundles.  The profile only changes DEFAULTS: an option
typed on the command line always wins, and every correction stays
reachable on its own through its option.

This is the opposite direction of ``--legacy-profile cen``, which
reproduces the operator's PLEXOS model with its quirks.  The legacy
profile wins: with it active, ``--source-profile auto`` resolves to
``none``, and an explicit ``--source-profile cen`` together with it is an
error (the two ask for contradictory models).

Resolution of ``auto`` (the default), first match wins:

* ``--legacy-profile`` active -> ``none``;
* ``--operator none`` -> ``none``; ``--operator cen`` -> ``cen``;
* CEN detection on the input (:func:`detect_cen`): the MasterDataSet XML
  is the CEN database ``DBSEN_PRGDIARIO.xml`` (directly, inside a
  directory, or by the CEN bundle layout ``DATOS<date>.zip[.xz]`` /
  ``PLEXOS<date>.zip`` that always carries it), or the PLEXOS Model is a
  CEN ``PRGdia_*`` model (``--plexos-model`` or a Model object in a bare
  XML);
* otherwise (including a ``gtopt2plexos`` export, which uses the CEN
  layout but holds a gtopt case) ``none``.

The outcome is logged once (``source profile: cen (detected: ...)``) and
recorded in the case provenance (``source_profile``).
"""

from __future__ import annotations

import argparse
import json
import logging
import lzma
import re
import sys
import zipfile
from collections.abc import Sequence
from dataclasses import dataclass, field
from importlib import resources
from pathlib import Path
from typing import Any, Final

from gtopt_shared.cli_flags import LegacyToggle

from .entities import CEN_XML_NAME

_LOG = logging.getLogger(__name__)

AUTO: Final = "auto"
CEN: Final = "cen"
NONE: Final = "none"

#: Values accepted by ``--source-profile``.
SOURCE_PROFILE_CHOICES: Final[tuple[str, ...]] = (AUTO, CEN, NONE)

#: Name prefix of the CEN daily-programme PLEXOS Models.
CEN_MODEL_PREFIX: Final = "PRGdia_"

#: Shipped CEN line-lift table (package data).
CEN_LINE_LIFTS_FILE: Final = "cen_line_lifts.json"

#: ``--plexos-line-lifts-key`` values: the day's own list (falling back to
#: ``common`` when the bundle date has none), or one of the shared lists.
LINE_LIFT_KEYS: Final[tuple[str, ...]] = ("case", "common", "union")

#: Marker file of a ``gtopt2plexos`` export: a gtopt case written in the
#: CEN bundle layout, which is not CEN data.
GTOPT_EXPORT_MARKER: Final = "gtopt2plexos.json"

#: CEN bundle archive names (the loader reads ``DBSEN_PRGDIARIO.xml`` in them).
_CEN_ARCHIVE_RX = re.compile(
    r"^(?:DATOS|PLEXOS)(\d{8})(?:_\d\d)?\.zip(?:\.xz)?$", re.IGNORECASE
)
#: A CEN Model object name in the XML text.
_MODEL_RX = re.compile(
    rb"<name>(" + CEN_MODEL_PREFIX.encode() + rb"[^<]{0,120})</name>"
)
_SCAN_CHUNK = 1 << 20
#: Overlap between scan chunks: longer than any match of ``_MODEL_RX``.
_SCAN_OVERLAP = 160

#: The ``cen`` profile: option defaults that correct CEN PCP bundles.
#: Each entry is ``(dest, value, why, CLI spellings)``; a typed spelling
#: keeps the user's value.  ``lift_line_caps`` is filled from the line-lift
#: table at resolution time (:func:`cen_line_lifts`).
CEN_PROFILE: Final[tuple[LegacyToggle, ...]] = (
    LegacyToggle(
        "el0_lines",
        "extended",
        "lines PLEXOS never enforces (Enforce Limits = 0 in the XML) get a "
        "soft cap, free to the rating: the operator expands them outside "
        "the model (primary line rule)",
        ("--el0-lines",),
    ),
    LegacyToggle(
        "line_losses_mode",
        "tangent_signed_flow",
        "signed-flow line losses (one flow column per line and block, no "
        "phantom bidirectional flow, no non-physical losses at zero or "
        "negative prices); --line-losses-mode piecewise restores the "
        "per-direction PWL family of the PCP runs",
        ("--line-losses-mode",),
    ),
    LegacyToggle(
        "line_losses_pwl",
        "centered",
        "the signed-flow loss rows as secants lowered by c*w^2/8: "
        "zero-mean error +-c*F^2/(8m^2), exact at zero flow (the secant "
        "shape without its systematic over-count)",
        ("--line-losses-pwl",),
    ),
    LegacyToggle(
        "plexos_reserve_ucs",
        "drop",
        "PLEXOS-own reserve user constraints dropped: gtopt's native "
        "reserves carry the requirements",
        ("--plexos-reserve-ucs",),
    ),
    LegacyToggle(
        "reserve_model",
        "native",
        "reserve requirements as native gtopt ReserveZones (hard)",
        ("--reserve-model",),
    ),
    LegacyToggle(
        "bess_reserve",
        "native",
        "BESS reserve rows as native Battery reserve fields",
        ("--bess-reserve",),
    ),
    LegacyToggle(
        "reserves",
        "keep",
        "the reserve model is always converted ('off' is a diagnostic)",
        ("--reserves",),
    ),
)

#: ``(dest, value that defeats the profile, warning)``: explicit flags that
#: undo the cen reserve correction.  They are honoured, with a warning.
_CEN_RESERVE_GUARDS: Final[tuple[tuple[str, str, str], ...]] = (
    (
        "reserves",
        "off",
        "--reserves off with the cen source profile: the reserve "
        "requirements are REMOVED, the case has no reserves at all "
        "(diagnostic only; the cen profile keeps gtopt's native reserves)",
    ),
    (
        "plexos_reserve_ucs",
        "keep",
        "--plexos-reserve-ucs keep with the cen source profile: the PLEXOS "
        "reserve user constraints are KEPT next to gtopt's native reserves",
    ),
    (
        "reserve_model",
        "uc",
        "--reserve-model uc with the cen source profile: the reserves stay "
        "as PLEXOS user constraints instead of gtopt's native zones",
    ),
)


@dataclass
class SourceProfileResolution:
    """Outcome of :func:`resolve_source_profile` (also the provenance)."""

    requested: str
    profile: str
    reason: str
    applied: list[str] = field(default_factory=list)
    kept: list[str] = field(default_factory=list)
    line_lifts: dict[str, Any] | None = None
    warnings: list[str] = field(default_factory=list)

    def describe(self) -> str:
        """The INFO line: ``source profile: cen (detected: ...)``."""
        return f"source profile: {self.profile} ({self.reason})"

    def as_dict(self) -> dict[str, Any]:
        """Provenance record (``requested`` is the CLI value)."""
        out: dict[str, Any] = {
            "requested": self.requested,
            "profile": self.profile,
            "reason": self.reason,
            "applied": list(self.applied),
            "kept_explicit": list(self.kept),
        }
        if self.line_lifts is not None:
            out["line_lifts"] = dict(self.line_lifts)
        if self.warnings:
            out["warnings"] = list(self.warnings)
        return out


def add_source_profile_arguments(parser: argparse.ArgumentParser) -> None:
    """Install ``--source-profile`` and the CEN line-lift table options."""
    items = "; ".join(f"{t.spelling()}: {t.note}" for t in CEN_PROFILE)
    parser.add_argument(
        "--source-profile",
        dest="source_profile",
        choices=SOURCE_PROFILE_CHOICES,
        default=AUTO,
        help=(
            "corrections specific to the source system.  'auto' (default): "
            "detect it from the input (CEN: the DBSEN_PRGDIARIO.xml database "
            "or a PRGdia_* Model); 'none': generic PLEXOS conversion; 'cen': "
            "force the CEN corrections.  The profile only sets defaults, "
            "explicit flags win.  --legacy-profile cen wins over it (auto "
            "resolves to none; --source-profile cen with it is an error).  "
            f"Profile 'cen' applies: {items}; plus --lift-line-caps from the "
            "shipped CEN line-lift table (see --plexos-line-lifts)."
        ),
    )
    parser.add_argument(
        "--plexos-line-lifts",
        dest="plexos_line_lifts",
        default=None,
        metavar="FILE|none",
        help=(
            "line-lift table (JSON with 'common', 'union' and 'per_case' "
            "{date: [line, ...]} lists) whose lines get --lift-line-caps.  "
            "Default: the shipped CEN table under --source-profile cen, "
            "nothing otherwise; 'none' disables it.  An explicit "
            "--lift-line-caps wins."
        ),
    )
    parser.add_argument(
        "--plexos-line-lifts-key",
        dest="plexos_line_lifts_key",
        choices=LINE_LIFT_KEYS,
        default="case",
        help=(
            "list of the line-lift table to use: 'case' (default) = the "
            "bundle date's own list, 'common' when the date has none; "
            "'common' = lines over-rated on every catalogued day; 'union' = "
            "on at least one day."
        ),
    )


def _scan_model_name(path: Path) -> str | None:
    """First ``PRGdia_*`` object name in a (possibly ``.xz``) XML file."""
    opener = lzma.open if path.name.lower().endswith(".xz") else open
    tail = b""
    try:
        with opener(path, "rb") as fh:
            while chunk := fh.read(_SCAN_CHUNK):
                buf = tail + chunk
                match = _MODEL_RX.search(buf)
                if match:
                    return match.group(1).decode("utf-8", "replace")
                tail = buf[-_SCAN_OVERLAP:]
    except (OSError, lzma.LZMAError):
        return None
    return None


def _zip_has_cen_xml(path: Path) -> bool:
    try:
        with zipfile.ZipFile(path) as zf:
            return any(Path(m).name == CEN_XML_NAME for m in zf.namelist())
    except (OSError, zipfile.BadZipFile):
        return False


def detect_cen(input_path: Path | None, plexos_model: str | None = None) -> str | None:
    """Return the CEN evidence found in the input, or ``None``.

    Signals: the CEN database name ``DBSEN_PRGDIARIO.xml`` (bare file,
    inside a directory or zip, or implied by the CEN archive layout) and a
    ``PRGdia_*`` Model (``plexos_model`` or a Model object in a bare XML).
    """
    if plexos_model and plexos_model.startswith(CEN_MODEL_PREFIX):
        return f"--plexos-model {plexos_model}"
    if input_path is None or not input_path.exists():
        return None
    name = input_path.name
    if input_path.is_dir():
        if (input_path / CEN_XML_NAME).is_file():
            return f"{CEN_XML_NAME} in {name}"
        for child in sorted(input_path.iterdir()):
            if _CEN_ARCHIVE_RX.match(child.name):
                return f"CEN bundle {child.name} in {name}"
        return None
    if _CEN_ARCHIVE_RX.match(name):
        return f"CEN bundle {name} (holds {CEN_XML_NAME})"
    lower = name.lower()
    if lower.endswith(".zip"):
        return f"{CEN_XML_NAME} inside {name}" if _zip_has_cen_xml(input_path) else None
    if lower.endswith((".xml", ".xml.xz")):
        if name.removesuffix(".xz").removesuffix(".XZ") == CEN_XML_NAME:
            return f"XML database {CEN_XML_NAME}"
        model = _scan_model_name(input_path)
        if model is not None:
            return f"Model {model} in {name}"
    return None


def bundle_date(input_path: Path | None) -> str | None:
    """``YYYY-MM-DD`` from a CEN bundle name (input or a child), else None."""
    if input_path is None:
        return None
    names = [input_path.name]
    if input_path.is_dir():
        names += sorted(p.name for p in input_path.iterdir())
    for nm in names:
        match = _CEN_ARCHIVE_RX.match(nm)
        if match:
            d = match.group(1)
            return f"{d[:4]}-{d[4:6]}-{d[6:]}"
    return None


def load_line_lifts(path: Path | None = None) -> dict[str, Any]:
    """Read a line-lift table (default: the shipped CEN table)."""
    if path is None:
        text = (
            resources.files("plexos2gtopt")
            .joinpath("data")
            .joinpath(CEN_LINE_LIFTS_FILE)
            .read_text(encoding="utf-8")
        )
        origin = f"plexos2gtopt/data/{CEN_LINE_LIFTS_FILE}"
    else:
        text = path.read_text(encoding="utf-8")
        origin = str(path)
    table = json.loads(text)
    if not isinstance(table, dict):
        raise ValueError(f"{origin}: a line-lift table is a JSON object")
    for key in ("common", "union"):
        if not isinstance(table.get(key, []), list):
            raise ValueError(f"{origin}: '{key}' must be a list of line names")
    if not isinstance(table.get("per_case", {}), dict):
        raise ValueError(f"{origin}: 'per_case' must map dates to lists")
    table["_origin"] = origin
    return table


def line_lifts_for(
    table: dict[str, Any], date: str | None, key: str = "case"
) -> tuple[list[str], str]:
    """Lines of ``table`` for ``key`` and the bundle ``date``.

    Returns ``(names, list used)``; ``case`` falls back to ``common`` when
    the date is unknown or has no list.
    """
    if key == "case":
        per_case = table.get("per_case") or {}
        if date is not None and date in per_case:
            return list(per_case[date]), f"per_case[{date}]"
        key = "common"
    return list(table.get(key) or []), key


def _typed_flags(argv: Sequence[str] | None) -> set[str]:
    return {a.split("=", 1)[0] for a in (sys.argv[1:] if argv is None else argv)}


def _resolve_name(args: argparse.Namespace, bundle: Path | None) -> tuple[str, str]:
    """``(profile, reason)`` for ``args.source_profile``."""
    requested = getattr(args, "source_profile", AUTO) or AUTO
    legacy = getattr(args, "legacy_profile", None)
    if legacy is not None:
        if requested == CEN:
            raise ValueError(
                "--source-profile cen and --legacy-profile "
                f"{legacy} contradict each other: the source profile corrects "
                "the operator's model, the legacy profile reproduces it.  "
                "Pass only one of them."
            )
        return NONE, f"overridden by --legacy-profile {legacy}"
    if requested == NONE:
        return NONE, "--source-profile none"
    if requested == CEN:
        return CEN, "--source-profile cen"
    operator = getattr(args, "operator", AUTO)
    if operator == NONE:
        return NONE, "--operator none"
    if operator == CEN:
        return CEN, "--operator cen"
    if bundle is not None and (bundle / GTOPT_EXPORT_MARKER).is_file():
        return NONE, f"gtopt2plexos export ({GTOPT_EXPORT_MARKER})"
    evidence = detect_cen(bundle, getattr(args, "plexos_model", None))
    if evidence is not None:
        return CEN, f"detected: {evidence}"
    return NONE, "no CEN signal in the input"


def resolve_source_profile(
    args: argparse.Namespace,
    bundle: Path | None,
    argv: Sequence[str] | None = None,
) -> SourceProfileResolution:
    """Resolve ``--source-profile`` and apply its defaults to ``args``.

    Call after :func:`gtopt_shared.cli_flags.apply_legacy_profile`.  A
    toggle whose CLI spelling appears in ``argv`` (default
    ``sys.argv[1:]``) keeps the user's value.  Stores the result on
    ``args.source_profile_resolution`` and returns it; idempotent.

    Raises:
        ValueError: on ``--source-profile cen`` with a legacy profile, or
            an unreadable ``--plexos-line-lifts`` table.
    """
    done = getattr(args, "source_profile_resolution", None)
    if isinstance(done, SourceProfileResolution):
        return done
    requested = getattr(args, "source_profile", AUTO) or AUTO
    profile, reason = _resolve_name(args, bundle)
    res = SourceProfileResolution(requested=requested, profile=profile, reason=reason)
    typed = _typed_flags(argv)
    if profile == CEN:
        _apply_cen_toggles(args, typed, res)
    _apply_line_lifts(args, bundle, profile, typed, res)
    _LOG.info("%s", res.describe())
    if res.applied:
        _LOG.info("source profile %s: applying %s", profile, ", ".join(res.applied))
    if res.kept:
        _LOG.info(
            "source profile %s: explicit flags keep %s", profile, ", ".join(res.kept)
        )
    args.source_profile_resolution = res
    return res


def _apply_cen_toggles(
    args: argparse.Namespace, typed: set[str], res: SourceProfileResolution
) -> None:
    """Set the cen defaults; explicit flags win (reserve undo: warned).

    A toggle whose option this converter version does not have (its
    ``dest`` is absent from ``args``) is skipped.
    """
    for toggle in CEN_PROFILE:
        if not hasattr(args, toggle.dest):
            continue
        if typed & set(toggle.flags):
            res.kept.append(toggle.dest)
            continue
        setattr(args, toggle.dest, toggle.value)
        res.applied.append(f"{toggle.dest}={toggle.value}")
    for dest, value, warning in _CEN_RESERVE_GUARDS:
        if getattr(args, dest, None) == value:
            _LOG.warning("%s", warning)
            res.warnings.append(warning)
    # An explicit --pampl-uc-off wins over --plexos-reserve-ucs.
    off = str(getattr(args, "pampl_uc_off", None) or "")
    if "--pampl-uc-off" in typed and "reserve" not in off.split(","):
        warning = (
            f"--pampl-uc-off {off} with the cen source profile: the PLEXOS "
            "reserve user constraints are KEPT next to gtopt's native "
            "reserves (add 'reserve' to drop them)"
        )
        _LOG.warning("%s", warning)
        res.warnings.append(warning)


def _apply_line_lifts(
    args: argparse.Namespace,
    bundle: Path | None,
    profile: str,
    typed: set[str],
    res: SourceProfileResolution,
) -> None:
    """Set ``args.lift_line_caps`` from the line-lift table when it applies.

    The table applies under the ``cen`` profile (shipped table unless
    ``--plexos-line-lifts`` names another or ``none``) and, under any
    profile, when ``--plexos-line-lifts FILE`` is given explicitly.  An
    explicit ``--lift-line-caps`` always wins.
    """
    raw = getattr(args, "plexos_line_lifts", None)
    if raw is not None and str(raw).lower() == NONE:
        return
    if raw is None and profile != CEN:
        return
    if "--lift-line-caps" in typed:
        res.kept.append("lift_line_caps")
        return
    table = load_line_lifts(Path(raw) if raw is not None else None)
    date = bundle_date(bundle)
    key = getattr(args, "plexos_line_lifts_key", "case") or "case"
    names, used = line_lifts_for(table, date, key)
    if not names:
        return
    args.lift_line_caps = ",".join(names)
    res.applied.append(f"lift_line_caps=<{len(names)} lines: {used}>")
    res.line_lifts = {
        "file": table["_origin"],
        "list": used,
        "date": date,
        "lines": len(names),
    }
