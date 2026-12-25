"""PSS/E RAW power-flow file reader.

Parses the comma-separated PSS/E ``.raw`` format (revisions 30 to 36;
30 / 31 through :mod:`psse2gtopt.ac_raw`; 34+ with their system-wide
data block, ``@!`` header comments and re-shaped generator / branch
records) into the typed dataclasses of :mod:`psse2gtopt.entities`.

The RAW layout is a fixed sequence of sections, each terminated by a
line whose first comma-field is the single character ``0`` (usually
followed by ``/ END OF … DATA, BEGIN … DATA``).  The section order is
part of the format, so we read them positionally rather than trusting
the (optional, sometimes mojibake) end-of-section comments::

    case-id line, title 1, title 2
    BUS … 0 /
    LOAD … 0 /
    FIXED SHUNT … 0 /
    GENERATOR … 0 /
    BRANCH … 0 /
    TRANSFORMER … 0 /      (multi-line records: 4 lines / 2-winding,
                            5 lines / 3-winding)
    AREA … (and the remaining sections, which we don't need)

Reactances are returned in **per-unit on the system MVA base**: PSS/E
branch reactances already are, and transformer reactances are converted
up front according to the per-record ``CZ`` impedance code so callers
never have to deal with PSS/E's I/O codes.

Files are read as Latin-1 — PSS/E writes Windows-1252 / Latin-1 text
(accented Spanish in the Guatemalan titles) which is a strict superset
of ASCII for the numeric payload we care about.
"""

from __future__ import annotations

import logging
import re
from pathlib import Path

from gtopt_shared.source_versions import SourceFormat
from gtopt_shared.ratings import rating_mw

from .entities import (
    BranchSpec,
    BusSpec,
    CaseSpec,
    GenSpec,
    LoadSpec,
    PsseCase,
    TransformerSpec,
)


logger = logging.getLogger(__name__)

#: PSS/E RAW revisions (the ``REV`` field of the case-identification
#: line) the comma-separated reader accepts.  Rev 34-36 (``@!`` column
#: headers, a system-wide data block, NREG in the generator record, NAME
#: and 12 ratings in the branch record, system switching devices; rev 36
#: adds the voltage-droop and switching-device rating-table sections) are
#: read section by section from the ``BEGIN <name> DATA`` terminators;
#: rev >= 37 and rev < 30 are rejected.  Rev 30 / 31 (no fixed shunt
#: section, other bus and switched shunt records) are read by
#: :mod:`psse2gtopt.ac_raw`.  ``tests/data`` exercises rev 30
#: (``pom_v30.raw``), 32 (``ieee14.raw``), 33 (``ieee39.raw`` /
#: ``synthetic.raw``), 34 / 35 (``synth7_v34.raw`` / ``synth7_v35.raw``,
#: the rev-33 ``synth7_v33.raw`` re-exported) and 36 (``rev36_case.raw``,
#: the same network as ``synthetic.raw``).  The gtopt-stability side-car
#: reads the same files with the header-driven :mod:`psse2gtopt.ac_raw`.
SOURCE_FORMAT = SourceFormat(
    name="PSS/E RAW",
    supported=("30", "31", "32", "33", "34", "35", "36"),
    tested=("30", "31", "32", "33", "34", "35", "36"),
    default="33",
)

#: Highest RAW revision the reader understands.
_MAX_REV = 36

#: Section order of the rev-34+ layouts after the system-wide data, used
#: when a terminator line carries no ``BEGIN <name> DATA`` text.
_SECTIONS_V34 = (
    "BUS",
    "LOAD",
    "FIXED SHUNT",
    "GENERATOR",
    "BRANCH",
    "SYSTEM SWITCHING DEVICE",
    "TRANSFORMER",
)
_SECTIONS_V36 = (
    "BUS",
    "LOAD",
    "FIXED SHUNT",
    "VOLTAGE DROOP CONTROL",
    "GENERATOR",
    "SWITCHING DEVICE RATING TABLES",
    "BRANCH",
    "SYSTEM SWITCHING DEVICE",
    "TRANSFORMER",
)

_BEGIN_RE = re.compile(r"BEGIN\s+(.+?)(?:\s+DATA)?\s*$", re.IGNORECASE)


def detect_version(path: Path) -> str | None:
    """RAW revision from the ``REV`` field of the case-id line, else ``None``.

    Skips a leading ``@!`` column-header comment (PSS/E v35 export), so a
    v35 file reports ``"35"``.  Returns ``None`` when the file cannot be
    read or the case-id line carries no integer ``REV`` field.
    """
    from gtopt_shared.compressed_open import (  # pylint: disable=import-outside-toplevel
        read_text,
    )

    try:
        lines = read_text(path, encoding="latin-1", errors="replace").splitlines()
    except OSError:
        return None
    if lines and lines[0].lstrip().startswith("@!"):
        lines = lines[1:]
    if not lines:
        return None
    fields = _split(lines[0].split("/", 1)[0])
    if len(fields) < 3:
        return None
    try:
        return str(int(float(fields[2])))
    except ValueError:
        return None


# Minimum |reactance| (p.u.) emitted for a branch.  PSS/E bus-tie
# breakers and very short jumpers can have X == 0, which would make the
# DC flow equation f = (θ_a − θ_b) / X singular.  We floor the
# magnitude (preserving sign for the rare series-capacitor) to a small
# but finite value.
_MIN_REACTANCE = 1.0e-5

# A PSS/E rating of 0 means "no rating / unlimited".  It maps to NO gtopt
# ``tmax`` (absent = unlimited), never to a finite placeholder: gtopt's
# loss model took such a number as a physical flow range (internal #970).


def _to_float(token: str) -> float:
    """Parse a PSS/E numeric token, tolerating blanks and stray quotes."""
    token = token.strip().strip("'").strip()
    if not token:
        return 0.0
    try:
        return float(token)
    except ValueError:
        return 0.0


def _to_int(token: str) -> int:
    """Parse a PSS/E integer token (via float to absorb ``1.0`` forms)."""
    return int(_to_float(token))


def _unquote(token: str) -> str:
    """Strip surrounding quotes and whitespace from a name field."""
    return token.strip().strip("'").strip()


def _split(line: str) -> list[str]:
    """Split a RAW record on commas (the PSS/E field separator)."""
    return line.split(",")


def _is_terminator(line: str) -> bool:
    """True for a ``0 /`` section-terminator line.

    A data record always starts with a non-zero bus number or a
    floating-point continuation token (e.g. ``0.00000E+0``), so the
    terminator is unambiguously the line whose first token is exactly
    ``"0"``.  The terminator usually reads ``0 / END OF … DATA`` with no
    comma before the ``/``, so we strip any trailing ``/comment`` from
    the first comma-field before comparing.
    """
    if not line.strip():
        return False
    first = _split(line)[0].strip()
    token = first.split("/", 1)[0].strip()
    return token == "0"  # noqa: S105 - not a secret


def _read_line_section(lines: list[str], pos: int) -> tuple[list[str], int]:
    """Collect one-record-per-line section starting at ``pos``.

    Returns ``(records, new_pos)`` where ``new_pos`` points just past
    the terminator line.
    """
    records: list[str] = []
    n = len(lines)
    while pos < n:
        line = lines[pos]
        if _is_terminator(line):
            return records, pos + 1
        if line.strip():
            records.append(line)
        pos += 1
    return records, pos


def _parse_case_id(line: str) -> CaseSpec:
    """Parse the first RAW line: ``IC, SBASE, REV, XFRRAT, NXFRAT, BASFRQ``.

    The trailing ``/ comment`` (PSS/E version + timestamp) is ignored.
    """
    payload = line.split("/", 1)[0]
    fields = _split(payload)
    sbase = _to_float(fields[1]) if len(fields) > 1 else 100.0
    rev = _to_int(fields[2]) if len(fields) > 2 else 33
    base_freq = _to_float(fields[5]) if len(fields) > 5 else 60.0
    return CaseSpec(
        sbase=sbase if sbase > 0 else 100.0,
        rev=rev,
        base_freq=base_freq if base_freq > 0 else 60.0,
    )


def _parse_buses(records: list[str]) -> list[BusSpec]:
    """BUS: ``I, NAME, BASKV, IDE, AREA, ZONE, OWNER, VM, VA, …``."""
    out: list[BusSpec] = []
    for rec in records:
        f = _split(rec)
        if len(f) < 4:
            continue
        out.append(
            BusSpec(
                number=_to_int(f[0]),
                name=_unquote(f[1]),
                base_kv=_to_float(f[2]),
                ide=_to_int(f[3]),
                area=_to_int(f[4]) if len(f) > 4 else 1,
                zone=_to_int(f[5]) if len(f) > 5 else 1,
                vm=_to_float(f[7]) if len(f) > 7 and f[7].strip() else 1.0,
            )
        )
    return out


def _parse_loads(records: list[str]) -> list[LoadSpec]:
    """LOAD: ``I, ID, STATUS, AREA, ZONE, PL, QL, IP, IQ, YP, YQ, …``."""
    out: list[LoadSpec] = []
    for rec in records:
        f = _split(rec)
        if len(f) < 7:
            continue
        out.append(
            LoadSpec(
                bus=_to_int(f[0]),
                ident=_unquote(f[1]),
                status=_to_int(f[2]),
                pl=_to_float(f[5]),
                ql=_to_float(f[6]),
                ip=_to_float(f[7]) if len(f) > 7 else 0.0,
                yp=_to_float(f[9]) if len(f) > 9 else 0.0,
            )
        )
    return out


def _parse_gens(records: list[str], rev: int = 33) -> list[GenSpec]:
    """GENERATOR: ``I, ID, PG, QG, QT, QB, VS, IREG, [NREG,] MBASE, …, STAT, RMPCT, PT, PB, …``.

    Rev 34+ inserts ``NREG`` after ``IREG``, shifting the later fields by one.
    """
    k = 1 if rev >= 34 else 0
    out: list[GenSpec] = []
    for rec in records:
        f = _split(rec)
        if len(f) < 18 + k:
            continue
        out.append(
            GenSpec(
                bus=_to_int(f[0]),
                ident=_unquote(f[1]),
                pg=_to_float(f[2]),
                mbase=_to_float(f[8 + k]),
                status=_to_int(f[14 + k]),
                pmax=_to_float(f[16 + k]),
                pmin=_to_float(f[17 + k]),
            )
        )
    return out


def _parse_branches(records: list[str], rev: int = 33) -> list[BranchSpec]:
    """BRANCH: ``I, J, CKT, R, X, B, RATEA, RATEB, RATEC, …, ST, …``.

    Rev 34+: ``I, J, CKT, R, X, B, NAME, RATE1 … RATE12, GI, BI, GJ, BJ,
    ST, …`` (``ST`` at index 23).
    """
    rate0, stat, min_len = (7, 23, 24) if rev >= 34 else (6, 13, 14)
    out: list[BranchSpec] = []
    for rec in records:
        f = _split(rec)
        if len(f) < min_len:
            continue
        out.append(
            BranchSpec(
                from_bus=_to_int(f[0]),
                to_bus=abs(_to_int(f[1])),  # < 0: J is the metered end
                ckt=_unquote(f[2]),
                r=_to_float(f[3]),
                x=_to_float(f[4]),
                b=_to_float(f[5]),
                rate_a=_to_float(f[rate0]),
                rate_b=_to_float(f[rate0 + 1]),
                rate_c=_to_float(f[rate0 + 2]),
                status=_to_int(f[stat]),
            )
        )
    return out


def _parse_rating_tables(records: list[str]) -> dict[str, tuple[float, float, float]]:
    """Rev-36 SWITCHING DEVICE RATING TABLES: ``RSETNAME, DESC, RATE1 …``."""
    out: dict[str, tuple[float, float, float]] = {}
    for rec in records:
        f = _split(rec)
        if len(f) < 5:
            continue
        out[_unquote(f[0])] = (_to_float(f[2]), _to_float(f[3]), _to_float(f[4]))
    return out


def _parse_switching_devices(
    records: list[str],
    rev: int,
    tables: dict[str, tuple[float, float, float]],
) -> list[BranchSpec]:
    """Rev-34+ SYSTEM SWITCHING DEVICE records as zero-resistance branches.

    Rev 34/35: ``I, J, CKT, X, RATE1 … RATE12, STAT, NSTAT, MET, STYPE,
    NAME``; rev 36: ``I, J, CKT, X, RSETNAME, STAT, NSTAT, MET, STYPE,
    NAME`` with the ratings in the rating tables.  A closed breaker joins
    its two buses, so dropping it would split the network.
    """
    out: list[BranchSpec] = []
    for rec in records:
        f = _split(rec)
        if rev >= 36:
            if len(f) < 6:
                continue
            ra, rb, rc = tables.get(_unquote(f[4]), (0.0, 0.0, 0.0))
            status = _to_int(f[5])
        else:
            if len(f) < 17:
                continue
            ra, rb, rc = _to_float(f[4]), _to_float(f[5]), _to_float(f[6])
            status = _to_int(f[16])
        out.append(
            BranchSpec(
                from_bus=_to_int(f[0]),
                to_bus=_to_int(f[1]),
                ckt=_unquote(f[2]),
                x=_to_float(f[3]),
                rate_a=ra,
                rate_b=rb,
                rate_c=rc,
                status=status,
            )
        )
    return out


def _section_name(terminator: str) -> str | None:
    """``"LOAD"`` from ``0 / END OF BUS DATA, BEGIN LOAD DATA`` (else None)."""
    comment = terminator.split("/", 1)[1] if "/" in terminator else ""
    match = _BEGIN_RE.search(comment.strip())
    return match.group(1).strip().upper() if match else None


def _read_named_sections(
    lines: list[str], pos: int, rev: int, sbase: float
) -> tuple[dict[str, list[str]], list[TransformerSpec]]:
    """Read the rev-34+ sections up to and including TRANSFORMER.

    Each section's name comes from the ``BEGIN <name> DATA`` text of the
    previous terminator, else from the revision's section order.
    """
    order = _SECTIONS_V36 if rev >= 36 else _SECTIONS_V34
    sections: dict[str, list[str]] = {}
    name: str | None = "BUS"
    idx = 0
    n = len(lines)
    while pos < n:
        current = name or (order[idx] if idx < len(order) else "")
        if current == "TRANSFORMER":
            transformers, _pos = _read_transformer_section(lines, pos, sbase)
            return sections, transformers
        records, pos = _read_line_section(lines, pos)
        sections[current] = records
        name = _section_name(lines[pos - 1]) if pos - 1 < n else None
        idx += 1
    return sections, []


def _winding_x_to_system_base(
    r: float, x: float, cz: int, sbase_wind: float, sbase_sys: float
) -> float:
    """Convert a transformer winding reactance to system-base per-unit.

    PSS/E ``CZ`` impedance I/O code:

    * ``1`` — already in p.u. on the system base → returned unchanged.
    * ``2`` — in p.u. on the winding MVA base → scaled by
      ``sbase_sys / sbase_wind``.
    * ``3`` — ``r`` is the load loss [W] and ``x`` is |Z| in p.u. on the
      winding MVA base.
    """
    from .stab_case import z_sys  # pylint: disable=import-outside-toplevel

    return z_sys(r, x, cz, sbase_wind, sbase_sys).imag


def _winding_ratings(winding_fields: list[str]) -> tuple[float, float, float]:
    """Extract (RATA, RATB, RATC) MVA ratings from a transformer winding line."""
    ra = _to_float(winding_fields[3]) if len(winding_fields) > 3 else 0.0
    rb = _to_float(winding_fields[4]) if len(winding_fields) > 4 else 0.0
    rc = _to_float(winding_fields[5]) if len(winding_fields) > 5 else 0.0
    return ra, rb, rc


def _read_transformer_section(
    lines: list[str], pos: int, sbase_sys: float
) -> tuple[list[TransformerSpec], int]:
    """Parse the multi-line TRANSFORMER section.

    Each record is 4 lines (2-winding, ``K == 0``) or 5 lines
    (3-winding).  Line 1 holds the bus triple + ``CZ`` + status; line 2
    holds the winding-pair impedances; the remaining lines hold the
    per-winding tap / rating data (we keep ``RATA``).
    """
    out: list[TransformerSpec] = []
    n = len(lines)
    while pos < n:
        line1 = lines[pos]
        if _is_terminator(line1):
            return out, pos + 1
        if not line1.strip():
            pos += 1
            continue
        f1 = _split(line1)
        bus_i = _to_int(f1[0])
        bus_j = _to_int(f1[1])
        bus_k = _to_int(f1[2])
        ckt = _unquote(f1[3]) if len(f1) > 3 else "1"
        cz = _to_int(f1[5]) if len(f1) > 5 else 1
        name = _unquote(f1[10]) if len(f1) > 10 else ""
        status = _to_int(f1[11]) if len(f1) > 11 else 1
        two_winding = bus_k == 0

        f2 = _split(lines[pos + 1]) if pos + 1 < n else []

        if two_winding:
            x12 = _winding_x_to_system_base(
                _to_float(f2[0]) if f2 else 0.0,
                _to_float(f2[1]) if len(f2) > 1 else 0.0,
                cz,
                _to_float(f2[2]) if len(f2) > 2 else 0.0,
                sbase_sys,
            )
            w1 = _split(lines[pos + 2]) if pos + 2 < n else []
            ra1, rb1, rc1 = _winding_ratings(w1)
            out.append(
                TransformerSpec(
                    bus_i=bus_i,
                    bus_j=bus_j,
                    bus_k=0,
                    ckt=ckt,
                    name=name,
                    status=status,
                    windings=2,
                    x12=x12,
                    rate1=ra1,
                    rate1_b=rb1,
                    rate1_c=rc1,
                )
            )
            pos += 4
        else:
            sb12 = _to_float(f2[2]) if len(f2) > 2 else 0.0
            sb23 = _to_float(f2[5]) if len(f2) > 5 else 0.0
            sb31 = _to_float(f2[8]) if len(f2) > 8 else 0.0
            x12 = _winding_x_to_system_base(
                _to_float(f2[0]) if len(f2) > 0 else 0.0,
                _to_float(f2[1]) if len(f2) > 1 else 0.0,
                cz,
                sb12,
                sbase_sys,
            )
            x23 = _winding_x_to_system_base(
                _to_float(f2[3]) if len(f2) > 3 else 0.0,
                _to_float(f2[4]) if len(f2) > 4 else 0.0,
                cz,
                sb23,
                sbase_sys,
            )
            x31 = _winding_x_to_system_base(
                _to_float(f2[6]) if len(f2) > 6 else 0.0,
                _to_float(f2[7]) if len(f2) > 7 else 0.0,
                cz,
                sb31,
                sbase_sys,
            )
            w1 = _split(lines[pos + 2]) if pos + 2 < n else []
            w2 = _split(lines[pos + 3]) if pos + 3 < n else []
            w3 = _split(lines[pos + 4]) if pos + 4 < n else []
            ra1, rb1, rc1 = _winding_ratings(w1)
            ra2, rb2, rc2 = _winding_ratings(w2)
            ra3, rb3, rc3 = _winding_ratings(w3)
            out.append(
                TransformerSpec(
                    bus_i=bus_i,
                    bus_j=bus_j,
                    bus_k=bus_k,
                    ckt=ckt,
                    name=name,
                    status=status,
                    windings=3,
                    x12=x12,
                    x23=x23,
                    x31=x31,
                    rate1=ra1,
                    rate2=ra2,
                    rate3=ra3,
                    rate1_b=rb1,
                    rate2_b=rb2,
                    rate3_b=rb3,
                    rate1_c=rc1,
                    rate2_c=rc2,
                    rate3_c=rc3,
                )
            )
            pos += 5
    return out, pos


def floor_reactance(x: float) -> float:
    """Clamp |x| to a finite minimum, preserving sign (see ``_MIN_REACTANCE``)."""
    if abs(x) < _MIN_REACTANCE:
        return _MIN_REACTANCE if x >= 0 else -_MIN_REACTANCE
    return x


def rating_to_tmax(rate_a: float) -> float | None:
    """Map a PSS/E MVA rating to a gtopt ``tmax``; ``None`` (no tmax) when
    unrated: 0, or a 9900 / 9999 / 99999 placeholder
    (:mod:`gtopt_shared.ratings`, internal #970)."""
    return rating_mw(rate_a)


def _parse_raw_ac(path: Path, raw_lines: list[str]) -> PsseCase:
    """Rev 30 / 31 / 34 / 35 through :mod:`psse2gtopt.ac_raw` (``@!`` headers kept)."""
    from .ac_planning import (  # pylint: disable=import-outside-toplevel
        to_psse_case,
    )
    from .ac_raw import (  # pylint: disable=import-outside-toplevel
        parse_ac_raw_text,
    )

    psse = to_psse_case(parse_ac_raw_text("\n".join(raw_lines)))
    logger.info(
        "parsed %s (REV %d, AC reader): %d buses, %d gens, %d branches",
        path.name,
        psse.case.rev,
        len(psse.buses),
        len(psse.gens),
        len(psse.branches),
    )
    return psse


def parse_raw(path: str | Path) -> PsseCase:
    """Parse a PSS/E RAW file into a :class:`PsseCase`.

    Args:
        path: Path to the ``.raw`` file.

    Returns:
        The fully parsed case (bus / load / generator / branch /
        transformer sections; later sections are skipped).

    Raises:
        FileNotFoundError: If ``path`` does not exist.
        ValueError: If the file is too short to hold a case-id line, or
            if its revision is newer than 36 or older than 30.
    """
    from gtopt_shared.compressed_open import (  # pylint: disable=import-outside-toplevel
        find_compressed_path,
        read_text,
    )

    path = Path(path)
    if find_compressed_path(path) is None:
        raise FileNotFoundError(f"PSS/E RAW file not found: {path}")

    # Transparent .xz/.gz/… decompression (and plain → compressed fallback).
    raw_lines = read_text(path, encoding="latin-1", errors="replace").splitlines()

    # PSS/E v35+ writes ``@!`` column-header comments: one before the
    # case-id line and one (or more) at the head of every section.  They
    # are not records; drop them before reading.
    lines = [ln for ln in raw_lines if not ln.lstrip().startswith("@!")]
    if len(lines) < 3:
        raise ValueError(f"{path}: not a PSS/E RAW file (fewer than 3 lines)")
    case = _parse_case_id(lines[0])
    if case.rev > _MAX_REV:
        raise ValueError(
            f"{path}: PSS/E RAW revision {case.rev} is newer than the "
            f"supported range (30-{_MAX_REV}). Export the case as PSS/E "
            f"v{_MAX_REV} (or older) RAW."
        )
    if case.rev < 32 or case.rev in (34, 35):
        # rev 30 / 31: other bus, shunt and section layouts (older: refused);
        # rev 34 / 35: the header-driven AC reader (system-wide block,
        # switching devices, @! column headers, rev-35 NREG), the same
        # reader as the gtopt-stability side-car, so both see one network.
        return _parse_raw_ac(path, raw_lines)
    case.title1 = lines[1].strip()
    case.title2 = lines[2].strip()

    pos = 3
    switches: list[BranchSpec] = []
    if case.rev >= 34:
        # The v34+ system-wide data block (GENERAL / GAUSS / NEWTON /
        # RATING …) runs up to its own ``0 / END OF SYSTEM-WIDE DATA``.
        _system_wide, pos = _read_line_section(lines, pos)
        sections, transformers = _read_named_sections(lines, pos, case.rev, case.sbase)
        bus_recs = sections.get("BUS", [])
        load_recs = sections.get("LOAD", [])
        gen_recs = sections.get("GENERATOR", [])
        branch_recs = sections.get("BRANCH", [])
        switches = _parse_switching_devices(
            sections.get("SYSTEM SWITCHING DEVICE", []),
            case.rev,
            _parse_rating_tables(sections.get("SWITCHING DEVICE RATING TABLES", [])),
        )
    else:
        bus_recs, pos = _read_line_section(lines, pos)
        load_recs, pos = _read_line_section(lines, pos)
        _shunt_recs, pos = _read_line_section(lines, pos)  # fixed shunt — unused
        gen_recs, pos = _read_line_section(lines, pos)
        branch_recs, pos = _read_line_section(lines, pos)
        transformers, pos = _read_transformer_section(lines, pos, case.sbase)

    psse = PsseCase(
        case=case,
        buses=_parse_buses(bus_recs),
        loads=_parse_loads(load_recs),
        gens=_parse_gens(gen_recs, case.rev),
        branches=_parse_branches(branch_recs, case.rev) + switches,
        transformers=transformers,
    )
    logger.info(
        "parsed %s (REV %d): %d buses, %d loads, %d gens, %d branches, %d transformers",
        path.name,
        case.rev,
        len(psse.buses),
        len(psse.loads),
        len(psse.gens),
        len(psse.branches),
        len(psse.transformers),
    )
    return psse
