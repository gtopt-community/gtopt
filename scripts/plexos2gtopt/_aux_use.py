# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS generator auxiliary use (station service) → gtopt.

PLEXOS models station service with three Generator input properties
(PLEXOS Desktop help, ``Generator.AuxFixed`` / ``AuxBase`` / ``AuxIncr``
/ ``AuxiliaryUse``; the XML ``t_property`` rows carry the same units):

* ``Aux Fixed`` [MW] (property 115) -- "Fixed auxiliary usage per
  installed unit", independent of generation and of the units running.
* ``Aux Base`` [MW] (property 116) -- "Auxiliary use per unit
  committed": ``Aux Base × (Units Generating + Units Pumping)``.
* ``Aux Incr`` [%] (property 117) -- "Auxiliary use per unit of
  generation": ``Aux Incr × Generation``.

``Auxiliary Use = Aux Fixed + Aux Base × units on + Aux Incr ×
Generation``; ``Sent Out Generation = Generation − Auxiliary Use``.

Whether the auxiliary use changes the dispatch is set by the Region
property ``Load Metering Point`` (property 1521, input mask
``0;"Generator Terminal";1;"Sent Out"``, default 0).  PLEXOS help,
``Region.LoadMeteringPoint``:

    Generator Terminal (value = 0) Generation is measured at the
    generator terminal i.e. gross output.  Auxiliary loads are accounted
    for in the price of generation but do not affect the quantity.

    Sent Out (value = 1) Generation is measured at the station gate i.e.
    net of Auxiliary Use.  Auxiliary loads are discounted off the gross
    generation before loads are balanced at the node.

and ``Generator.AuxiliaryUse``: "By default auxiliary loads are assumed
to be captured in the input load and thus are only calculated after the
dispatch."

The values come ONLY from the XML property data: the ``t_data`` row of
each property, or the CSV of the ``Data File`` object the row is tagged
with (its ``Filename`` text).  A ``Gen_AuxUse.csv`` that no Data File
references is an orphan, informational file: it is reported (count,
total MW, aux share of gross) and never applied.  On CEN PCP bundles it
is exactly that: its values are MW of station service (Infotécnica gross
capacity × "consumos propios %", e.g. COCHRANE_1 30.06 MW = 10.9 % of
276.1 MW gross), while the 610 ``Aux Base`` rows of the XML are all 0
and the Regions are at Generator Terminal.

gtopt has no auxiliary-use field (deferred, scripts/plexos2gtopt/DESIGN.md).
When the auxiliary use applies (``--generation-aux-use on``; ``auto``
with non-zero XML data and every Region metered ``Sent Out``; or an
explicit ``--generation-aux-use-file``) it is mapped to
``Generator.lossfactor`` -- gross generation dispatched and costed,
``(1 − lossfactor) ×`` generation injected -- with a WARNING:
lossfactor is a loss factor, used here as an approximation of station
service.  See :func:`aux_lossfactor` for the units and the rating basis
(``--generation-aux-rating gross|net``).
"""

from __future__ import annotations

import csv
import logging
import os
import statistics
from collections.abc import Iterable, Mapping
from dataclasses import dataclass, replace
from pathlib import Path, PureWindowsPath

from .entities import GeneratorSpec
from .plexos_csv import bundle_start, read_long
from .plexos_loader import PlexosBundle
from .plexos_xml import PlexosDb

logger = logging.getLogger(__name__)

#: ``--generation-aux-use`` choices.
GENERATION_AUX_USE_MODES = ("auto", "on", "off")
DEFAULT_GENERATION_AUX_USE = "auto"
#: Environment bridge of ``--generation-aux-use`` (``_options._ENV_BRIDGE``).
GENERATION_AUX_USE_ENV = "GTOPT_GENERATION_AUX_USE"
#: ``--generation-aux-use-file`` (explicit Name,Value MW file).
GENERATION_AUX_USE_FILE_ENV = "GTOPT_GENERATION_AUX_USE_FILE"
#: ``--generation-aux-rating``: is the generator rating gross or net?
GENERATION_AUX_RATINGS = ("gross", "net")
DEFAULT_GENERATION_AUX_RATING = "gross"
GENERATION_AUX_RATING_ENV = "GTOPT_GENERATION_AUX_RATING"

#: Region ``Load Metering Point`` enum (XML input mask).
METERING_GENERATOR_TERMINAL = 0
METERING_SENT_OUT = 1

#: Full-load auxiliary use above this share of the rating is implausible
#: for station service (coal plants run ~8-12 %, CCGTs ~2-3 %).
AUX_PLAUSIBLE_MAX_SHARE = 0.20

#: Bundle file CEN ships with per-generator station service [MW].
AUX_USE_CSV = "Gen_AuxUse.csv"

_AUX_FIXED = "Aux Fixed"
_AUX_BASE = "Aux Base"
_AUX_INCR = "Aux Incr"
_AUX_PROPERTIES = (_AUX_FIXED, _AUX_BASE, _AUX_INCR)


@dataclass(frozen=True)
class GeneratorAux:
    """Auxiliary-use inputs of one PLEXOS Generator, in PLEXOS units."""

    name: str
    #: ``Aux Fixed`` [MW per installed unit].
    aux_fixed: float = 0.0
    #: ``Aux Base`` [MW per committed unit].
    aux_base: float = 0.0
    #: ``Aux Incr`` [% of generation].
    aux_incr: float = 0.0
    #: ``Units`` (installed units, default 1).
    units: float = 1.0
    #: Where each non-zero property came from: ``"xml"`` or a CSV name.
    sources: tuple[tuple[str, str], ...] = ()

    def any_nonzero(self) -> bool:
        """True when any of the three properties is non-zero."""
        return self.aux_fixed > 0.0 or self.aux_base > 0.0 or self.aux_incr > 0.0


def generation_aux_use_mode(value: str | None = None) -> str:
    """``--generation-aux-use`` mode (argument, else env, else ``auto``)."""
    raw = value if value is not None else os.environ.get(GENERATION_AUX_USE_ENV)
    mode = (raw or DEFAULT_GENERATION_AUX_USE).strip().lower()
    if mode not in GENERATION_AUX_USE_MODES:
        raise ValueError(
            f"--generation-aux-use must be one of {GENERATION_AUX_USE_MODES}, "
            f"got {raw!r}"
        )
    return mode


def load_metering_points(db: PlexosDb) -> dict[str, int]:
    """Region name → ``Load Metering Point`` (0 when the Region has no row)."""
    out: dict[str, int] = {}
    for region in db.objects_of_class("Region"):
        value = db.static_property(
            "Region",
            region.object_id,
            "Load Metering Point",
            default=float(METERING_GENERATOR_TERMINAL),
        )
        out[region.name] = int(round(value))
    return out


def aux_applies(mode: str, metering: Mapping[str, int]) -> bool:
    """Whether the auxiliary use changes the dispatch.

    ``on`` / ``off`` force it.  ``auto`` follows the model: applied only
    when every Region is metered ``Sent Out``; a model with no Region,
    or with a Region at the default Generator Terminal, keeps the
    auxiliary use informational.  Mixed Regions are warned about.
    """
    if mode == "on":
        return True
    if mode == "off":
        return False
    values = set(metering.values())
    if METERING_SENT_OUT in values and len(values) > 1:
        sent_out = sorted(r for r, v in metering.items() if v == METERING_SENT_OUT)
        logger.warning(
            "Region Load Metering Point is mixed (Sent Out: %s; the other "
            "Regions at Generator Terminal): gtopt applies auxiliary use "
            "model-wide, so --generation-aux-use auto keeps it "
            "informational; pass --generation-aux-use on to apply it",
            ", ".join(sent_out),
        )
        return False
    return values == {METERING_SENT_OUT}


def datafile_filenames(db: PlexosDb) -> dict[int, str]:
    """``Data File`` object id → file name (basename of its Filename text)."""
    files = {o.object_id for o in db.objects_of_class("Data File")}
    if not files:
        return {}
    by_mid = {m.membership_id: m.child_object_id for m in db.memberships}
    out: dict[int, str] = {}
    for row in db.data_rows:
        text = db.text_for_data.get(row.data_id)
        oid = by_mid.get(row.membership_id)
        if text and oid in files:
            out.setdefault(oid, PureWindowsPath(text.strip()).name)
    return out


def _csv_value(bundle: PlexosBundle, filename: str, gen_name: str) -> float | None:
    """Value of ``gen_name`` in a Data File CSV (first period), else None.

    Two layouts: ``Name,Value`` scalars (``Gen_AuxUse.csv``) and the
    long ``NAME,YEAR,MONTH,DAY,PERIOD,[BAND,]VALUE`` series.
    """
    if not bundle.has(filename):
        return None
    path = bundle.csv(filename)
    with path.open(encoding="utf-8", newline="") as fh:
        header = [h.strip().upper() for h in next(csv.reader(fh), [])]
    if "PERIOD" in header:
        series = read_long(path, start=bundle_start(bundle), n_days=bundle.n_days)
        vals = series.get(gen_name)
        return vals[0] if vals else None
    return read_name_value_csv(bundle, filename).get(gen_name)


def read_name_value_csv(bundle: PlexosBundle, filename: str) -> dict[str, float]:
    """``Name,Value`` bundle CSV → {name: value}."""
    return _name_value_rows(bundle.csv(filename))


def _name_value_rows(path: Path) -> dict[str, float]:
    """``Name,Value`` CSV → {name: value}; unparsable rows are skipped."""
    out: dict[str, float] = {}
    with path.open(encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            norm = {(k or "").strip().upper(): v for k, v in row.items()}
            name = (norm.get("NAME") or "").strip()
            try:
                value = float(norm.get("VALUE") or "")
            except ValueError:
                continue
            if name:
                out[name] = value
    return out


def read_generator_aux(
    db: PlexosDb, bundle: PlexosBundle
) -> tuple[dict[str, GeneratorAux], frozenset[str]]:
    """Auxiliary-use inputs per Generator from the XML property data.

    Returns ``({generator: GeneratorAux}, bound_files)``: only generators
    with at least one Aux row are listed; ``bound_files`` are the Data
    File CSVs an Aux row is tagged with.  A ``t_data`` row tagged with a
    Data File takes its value from that CSV (row for the generator,
    first period); otherwise the row value is used.
    """
    coll = db.collection_for("System", "Generator")
    if coll is None:
        return {}, frozenset()
    pids = {
        name: pid
        for name in _AUX_PROPERTIES
        if (pid := db.property_by_name(coll.collection_id, name)) is not None
    }
    if not pids:
        return {}, frozenset()
    filenames = datafile_filenames(db)
    bound: set[str] = set()
    out: dict[str, GeneratorAux] = {}
    for gen in db.objects_of_class("Generator"):
        mid = db.system_membership_id("Generator", gen.object_id)
        if mid is None:
            continue
        values: dict[str, float] = {}
        sources: list[tuple[str, str]] = []
        for name, pid in pids.items():
            rows = db.data_for(mid, pid)
            if not rows:
                continue
            res = db.resolve_rows(rows, when=db.horizon_start, band=1)
            if res.winner is None:
                continue
            value, source = res.winner.value, "xml"
            for tag in db.source_tags(res.winner.data_id):
                fname = filenames.get(tag)
                if fname is None:
                    continue
                bound.add(fname)
                csv_val = _csv_value(bundle, fname, gen.name)
                if csv_val is not None:
                    value, source = csv_val, fname
                break
            values[name] = value
            if value > 0.0:
                sources.append((name, source))
        if not values:
            continue
        units = db.static_property("Generator", gen.object_id, "Units", default=1.0)
        out[gen.name] = GeneratorAux(
            name=gen.name,
            aux_fixed=max(values.get(_AUX_FIXED, 0.0), 0.0),
            aux_base=max(values.get(_AUX_BASE, 0.0), 0.0),
            aux_incr=max(values.get(_AUX_INCR, 0.0), 0.0),
            units=units if units > 0.0 else 1.0,
            sources=tuple(sources),
        )
    return out, frozenset(bound)


def read_aux_file(bundle: PlexosBundle, filename: str) -> dict[str, float]:
    """``--generation-aux-use-file``: ``Name,Value`` station service [MW].

    ``filename`` is a bundle CSV (``Gen_AuxUse.csv``) or a path on disk.
    """
    if bundle.has(filename):
        return read_name_value_csv(bundle, filename)
    path = Path(filename).expanduser()
    if not path.is_file():
        raise FileNotFoundError(
            f"--generation-aux-use-file: {filename!r} is neither a bundle "
            "CSV nor a file"
        )
    return _name_value_rows(path)


def apply_aux_file(
    aux: Mapping[str, GeneratorAux], values: Mapping[str, float]
) -> dict[str, GeneratorAux]:
    """Overlay the explicit file: its MW replace the XML Aux of a generator.

    A file value is station service with the unit running, so it is held
    as ``Aux Base`` of one unit (``units = 1``).
    """
    out = dict(aux)
    for name, mw in values.items():
        if mw > 0.0:
            out[name] = GeneratorAux(
                name=name, aux_base=mw, units=1.0, sources=((_AUX_BASE, "file"),)
            )
    return out


def _rating(gen: GeneratorSpec | None) -> float:
    return gen.pmax if gen is not None and gen.pmax > 0.0 else 0.0


def aux_lossfactor(a: GeneratorAux, rating: float, basis: str) -> float:
    """Full-load auxiliary use of gross generation, as a fraction.

    ``m = (Aux Fixed + Aux Base) × Units`` [MW, every unit on] and
    ``i = Aux Incr / 100``.  ``gross`` rating (PLEXOS: Rating / Max
    Capacity bound the gross Generation): ``G = rating``.  ``net`` rating
    (sent out, e.g. CEN ``Gen_Rating`` = Infotécnica net effective
    capacity): ``G = (rating + m) / (1 − i)``.  Then
    ``lossfactor = i + m / G``; for a pure MW aux on a net rating that is
    ``aux / (rating + aux)``, on a gross rating ``aux / rating``.
    Returns 0 when the rating is not positive.
    """
    if rating <= 0.0:
        return 0.0
    m = (a.aux_fixed + a.aux_base) * a.units
    i = a.aux_incr / 100.0
    if basis == "net":
        if i >= 1.0:
            return 1.0
        gross = (rating + m) / (1.0 - i)
    else:
        gross = rating
    return i + m / gross


def generation_aux_rating(value: str | None = None) -> str:
    """``--generation-aux-rating`` basis (argument, else env, else gross)."""
    raw = value if value is not None else os.environ.get(GENERATION_AUX_RATING_ENV)
    basis = (raw or DEFAULT_GENERATION_AUX_RATING).strip().lower()
    if basis not in GENERATION_AUX_RATINGS:
        raise ValueError(
            f"--generation-aux-rating must be one of {GENERATION_AUX_RATINGS}, "
            f"got {raw!r}"
        )
    return basis


def report_orphan_aux_csv(
    bundle: PlexosBundle,
    aux: Mapping[str, GeneratorAux],
    gens: Mapping[str, GeneratorSpec],
    basis: str,
) -> None:
    """INFO on an unbound ``Gen_AuxUse.csv``; WARNING where the XML disagrees.

    The file holds station service [MW] per generator.  Its share is
    reported on gross output, ``aux / (rating + aux)`` (CEN ``Gen_Rating``
    is net).  A generator whose XML auxiliary use is non-zero and differs
    from the CSV value by more than 1 % (0.01 MW floor) is a
    disagreement; the file is never applied unless passed explicitly
    (``--generation-aux-use-file``).
    """
    values = {
        n: v for n, v in read_name_value_csv(bundle, AUX_USE_CSV).items() if v > 0.0
    }
    if not values:
        return
    shares = [
        (v / (r + v), n) for n, v in values.items() if (r := _rating(gens.get(n))) > 0.0
    ]
    share_txt = ""
    if shares:
        top, top_name = max(shares)
        share_txt = (
            f", aux share of gross aux/(rating+aux) median "
            f"{statistics.median(s for s, _ in shares) * 100.0:.1f} %, "
            f"max {top * 100.0:.1f} % ({top_name})"
        )
    logger.info(
        "%s is not bound to any PLEXOS property (no Data File references "
        "it): informational only, not applied (--generation-aux-use-file "
        "%s applies it) -- %d generator(s), total %.1f MW of station "
        "service%s",
        AUX_USE_CSV,
        AUX_USE_CSV,
        len(values),
        sum(values.values()),
        share_txt,
    )
    disagree: list[str] = []
    for name, csv_mw in sorted(values.items()):
        a = aux.get(name)
        if a is None or not a.any_nonzero():
            continue
        rating = _rating(gens.get(name))
        xml_mw = aux_lossfactor(a, rating, basis) * (
            rating if basis == "gross" else rating + csv_mw
        )
        if abs(xml_mw - csv_mw) > max(0.01, 0.01 * csv_mw):
            disagree.append(f"{name} xml {xml_mw:.4g} MW vs csv {csv_mw:.4g} MW")
    if disagree:
        logger.warning(
            "%s disagrees with the XML auxiliary use (Aux Fixed/Base/Incr at "
            "full load) for %d generator(s): %s",
            AUX_USE_CSV,
            len(disagree),
            "; ".join(disagree[:10]),
        )


def _with_lossfactor(gen: GeneratorSpec, lf: float, basis: str) -> GeneratorSpec:
    """``gen`` carrying ``aux_lossfactor``; a net rating is raised to gross.

    gtopt's ``pmax`` bounds the gross generation column (the bus gets
    ``(1 − lossfactor) × generation``), so a net (sent-out) rating is
    divided by ``1 − lossfactor``: the net output limit stays the rating.
    """
    if basis != "net":
        return replace(gen, aux_lossfactor=lf)
    k = 1.0 / (1.0 - lf)
    return replace(
        gen,
        aux_lossfactor=lf,
        pmax=gen.pmax * k,
        pmax_profile=tuple(v * k for v in gen.pmax_profile),
        pmax_segments=tuple(v * k for v in gen.pmax_segments),
    )


def plan_generation_aux(  # pylint: disable=too-many-arguments
    db: PlexosDb,
    bundle: PlexosBundle,
    generators: Iterable[GeneratorSpec],
    *,
    mode: str | None = None,
    aux_file: str | None = None,
    rating: str | None = None,
) -> tuple[GeneratorSpec, ...]:
    """Read, report and (when it applies) map the generator auxiliary use.

    Returns the generators, those with an applied auxiliary use carrying
    ``aux_lossfactor`` (and, on a net rating, a gross ``pmax``).
    """
    gen_list = tuple(generators)
    gens = {g.name: g for g in gen_list}
    resolved = generation_aux_use_mode(mode)
    basis = generation_aux_rating(rating)
    explicit = (
        aux_file
        if aux_file is not None
        else os.environ.get(GENERATION_AUX_USE_FILE_ENV)
    )
    aux, bound = read_generator_aux(db, bundle)
    if bundle.has(AUX_USE_CSV) and AUX_USE_CSV not in bound and not explicit:
        report_orphan_aux_csv(bundle, aux, gens, basis)
    if explicit:
        aux = apply_aux_file(aux, read_aux_file(bundle, explicit))
    nonzero = {n: a for n, a in aux.items() if a.any_nonzero() and n in gens}
    if not nonzero:
        return gen_list
    lfs = {n: aux_lossfactor(a, _rating(gens[n]), basis) for n, a in nonzero.items()}
    implausible = sorted(n for n, lf in lfs.items() if lf > AUX_PLAUSIBLE_MAX_SHARE)
    if implausible:
        logger.warning(
            "generator auxiliary use above %.0f %% of gross generation for %d "
            "generator(s) (check the units: Aux Fixed / Aux Base are MW, "
            "Aux Incr is %%; rating basis %s): %s",
            AUX_PLAUSIBLE_MAX_SHARE * 100.0,
            len(implausible),
            basis,
            ", ".join(f"{n} {lfs[n] * 100.0:.1f} %" for n in implausible[:10]),
        )
    metering = load_metering_points(db)
    total = sum(lf * _rating(gens[n]) for n, lf in lfs.items())
    applies = aux_applies(resolved, metering) or (bool(explicit) and resolved != "off")
    if not applies:
        logger.info(
            "generator auxiliary use not applied (--generation-aux-use %s, "
            "Region Load Metering Point %s): %d generator(s), ~%.1f MW at "
            "full load, informational only",
            resolved,
            "Sent Out"
            if metering and set(metering.values()) == {METERING_SENT_OUT}
            else "Generator Terminal",
            len(nonzero),
            total,
        )
        return gen_list
    bad = sorted(n for n, lf in lfs.items() if not 0.0 < lf < 1.0)
    if bad:
        logger.warning(
            "generator auxiliary use: %d generator(s) without a positive "
            "rating or with aux >= 100 %% skipped: %s",
            len(bad),
            ", ".join(bad[:10]),
        )
    applied = {n: lf for n, lf in lfs.items() if 0.0 < lf < 1.0}
    logger.warning(
        "generator auxiliary use applied as Generator.lossfactor for %d "
        "generator(s) (~%.1f MW at full load, rating basis %s): lossfactor is "
        "a LOSS factor, used here only as an approximation of station "
        "service (Aux Fixed / Aux Base taken with every unit on)",
        len(applied),
        total,
        basis,
    )
    return tuple(
        _with_lossfactor(g, applied[g.name], basis) if g.name in applied else g
        for g in gen_list
    )
