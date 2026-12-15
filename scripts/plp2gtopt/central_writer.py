# -*- coding: utf-8 -*-

"""Writer for converting central data to JSON format."""

import math
from pathlib import Path
from typing import Any, Dict, List, Optional, TypedDict
import typing

from gtopt_shared.cen_cogen import is_cen_cogen
from gtopt_shared.system_builder import generator as build_generator

from .base_writer import BaseWriter
from .block_parser import BlockParser
from .bus_parser import BusParser
from .central_parser import CentralParser
from .cost_parser import CostParser
from .cost_writer import CostWriter
from .mance_parser import ManceParser
from .mance_writer import ManceWriter
from .pmin_policy import PminPolicy
from .stage_parser import StageParser
from .tech_detect import (
    detect_technology,
    has_fossil_fuel_token,
    suspect_technology,
)


# Upper capacity (MW) below which a zero-cost, name-unmatched thermal is
# treated as a small distributed mini-hydro by the Issue #524 fallback.
# Larger zero-cost units (e.g. 334 MW gas/diesel at IE_MEJILLONES, the
# 110 MW CERRO_DOMINADOR CSP) are NOT mini-hydros and must stay thermal.
_MINI_HYDRO_MAX_MW: float = 20.0


# CEN cogen reference list — shared loader in gtopt_shared.cen_cogen
# (bundled ``gtopt_shared/data/cogen/cen_chile_cogen.csv``; required).
_is_cen_cogen = is_cen_cogen


class Generator(TypedDict):
    """Represents a generator in the system."""

    uid: int
    name: str
    bus: int
    gcost: float | str
    capacity: float
    pmax: float | str
    pmin: float | str
    type: str


def max_mance_capacity(nominal: Any, mance: Optional[Dict[str, Any]]) -> Any:
    """``max(nominal, max finite plpmance.dat block pmax)`` [MW].

    ``nominal`` is returned unchanged when it is not a number, when
    there is no maintenance entry, or when no block pmax exceeds it.
    """
    if mance is None or not isinstance(nominal, (int, float)):
        return nominal
    raw = mance.get("pmax")
    values: Any = [] if raw is None else raw
    block_pmax = [float(v) for v in values if v is not None and math.isfinite(float(v))]
    top = max(block_pmax, default=float(nominal))
    return top if top > float(nominal) else nominal


class CentralWriter(BaseWriter):
    """Converts central parser data to JSON format used by GTOPT."""

    def __init__(
        self,
        central_parser: Optional[CentralParser] = None,
        stage_parser: Optional[StageParser] = None,
        block_parser: Optional[BlockParser] = None,
        cost_parser: Optional[CostParser] = None,
        bus_parser: Optional[BusParser] = None,
        mance_parser: Optional[ManceParser] = None,
        options: Optional[Dict[str, Any]] = None,
    ) -> None:
        """Initialize with a CentralParser instance."""
        super().__init__(central_parser, options)
        self.stage_parser = stage_parser
        self.block_parser = block_parser
        self.cost_parser = cost_parser
        self.bus_parser = bus_parser
        self.mance_parser = mance_parser
        #: ``--thermal-pmin`` / ``--hydro-pmin`` (see plp2gtopt.pmin_policy)
        self.pmin_policy = PminPolicy.from_options(self.options)

    @property
    def central_parser(self) -> CentralParser:
        """Get the central parser instance."""
        return typing.cast(CentralParser, self.parser)

    def to_json_array(
        self, items: Optional[List[Dict[str, Any]]] = None
    ) -> List[Dict[str, Any]]:
        """Convert central data to JSON array format."""
        if items is None:
            items = self.items
        if not items:
            return []

        parquet_cols = self._write_parquet_files()

        # Load centipo.csv overrides from the input directory (PLP's own
        # technology classification file) and merge with user overrides.
        # User overrides take precedence over centipo.csv.
        from .tech_detect import load_centipo_csv  # noqa: PLC0415

        input_dir = self.options.get("input_dir", "") if self.options else ""
        centipo_overrides = load_centipo_csv(input_dir) if input_dir else {}

        # Build set of bateria names so we can recognise their phantom
        # ``<bateria>_LOAD`` twins emitted by PLP as ``termica`` entries
        # with ``pmax == 0`` and a large negative ``pmin`` (the battery
        # charge side).  The Battery LP object already models both
        # discharge and charge via ``pmax_discharge`` / ``pmax_charge``,
        # so these phantoms must not be emitted as separate generators —
        # otherwise the catch-all later promotes them to
        # ``renewable:hydro`` and leaves their negative pmin pinning the
        # LP column to a fake "consumer" generator (pmax=0 so it's
        # solver-presolved away, but the JSON shows up in indicators and
        # breaks gen-min-stable parity with PLP).
        bateria_names = {
            str(c["name"]) for c in items if str(c.get("type", "")).lower() == "bateria"
        }

        json_centrals: List[Dict[str, Any]] = []
        for central in items:
            central_name = central["name"]
            central_number = central["number"]

            # skip centrals that are "falla" or "bateria" type –
            # falla is a modelling artefact; bateria is handled by BessWriter
            if central["type"] in ("falla", "bateria"):
                continue

            # skip ``<bateria>_LOAD`` phantoms — the battery charge side
            # is owned by the Battery LP object.
            if (
                central_name.endswith("_LOAD")
                and central_name[: -len("_LOAD")] in bateria_names
            ):
                continue

            # Skip centrals without a bus or with bus 0
            bus_number = central.get("bus", -1)
            if bus_number <= 0:
                continue

            if self.bus_parser:
                bus = self.bus_parser.get_bus_by_number(bus_number)
                if bus is None or bus["number"] != bus_number:
                    print(
                        f"Skipping central {central_name} with invalid bus {bus_number}."
                    )
                    continue

            # lookup for cols in parquet files
            pcol_name = self.pcol_name(central_name, central_number)
            gcost = "gcost" if pcol_name in parquet_cols["gcost"] else central["gcost"]
            pmin = "pmin" if pcol_name in parquet_cols["pmin"] else central["pmin"]
            pmax = "pmax" if pcol_name in parquet_cols["pmax"] else central["pmax"]
            if pmin != "pmin":
                # Scalar Pmin: thermal floor dropped / hydro floor clamped
                # (the per-block plpmance ones were handled when written).
                pmin = self.pmin_policy.scalar(
                    str(central_name), str(central.get("type", "")), pmin, pmax
                )
            # ``--mance-split``: maintenance derates moved to a schedule.
            has_outage = pcol_name in parquet_cols.get("outage_fraction", [])

            plp_type = central.get("type", "unknown")
            user_overrides = (
                self.options.get("tech_overrides") if self.options else None
            )
            # Merge: user overrides > centipo.csv overrides
            effective_overrides = {**centipo_overrides}
            if user_overrides:
                effective_overrides.update(user_overrides)
            auto_detect_tech = (
                self.options.get("auto_detect_tech", False) if self.options else False
            )
            gen_type = detect_technology(
                plp_type,
                central_name,
                overrides=effective_overrides,
                auto_detect=auto_detect_tech,
            )

            # Last-resort fallback (#524): when auto-detect is on AND
            # detect_technology still returned bare ``"thermal"`` AND
            # the central has no fuel-cost signal (``gcost`` is the
            # zero scalar), the central is almost certainly a small
            # distributed renewable that PLP catch-all'd into the
            # thermal bucket and that name-pattern detection couldn't
            # refine (e.g. local plant names without the canonical
            # ``_FV`` / ``_EO`` suffix).  Default to
            # ``renewable:hydro`` — the most common case for CEN
            # PLP-only thermals with HR=0 is small ROR / mini-hydros.
            # Downstream consumers can refine via ``--tech-overrides``.
            #
            # Gated on ``auto_detect_tech=True`` so the legacy "suspected"
            # description workflow (auto-detect off) is preserved.
            # Only reclassify a GENUINELY zero-cost thermal (scalar 0 or
            # absent gcost).  A STRING ``gcost`` is a time-varying fuel-cost
            # SCHEDULE — the unit DOES burn fuel, so it must stay thermal.
            # The old check treated a string as "no cost" (because it is not
            # an int/float), which reclassified real coal / gas / diesel
            # plants (Guacolda, Angamos, Kelar, San Isidro, …) as
            # ``renewable:hydro`` — hiding coal from the tech breakdown and
            # mis-attributing their fuel cost to "hydro".
            gcost_is_zero = gcost is None or (
                isinstance(gcost, (int, float)) and float(gcost) == 0.0
            )
            # Capacity gate: a "small distributed renewable" is, by
            # definition, small.  Restrict the mini-hydro default to units
            # at or below ``_MINI_HYDRO_MAX_MW`` so large zero-cost thermals
            # (IE_MEJILLONES gas/diesel, CERRO_DOMINADOR CSP) stay thermal.
            cap = central.get("pmax")
            is_small = isinstance(cap, (int, float)) and 0.0 < float(cap) <= (
                _MINI_HYDRO_MAX_MW
            )
            # Fuel gate: a name that carries a fossil-fuel token
            # (``…_GN_C``, ``…_DIE``, ``…_PETCOKE``) burns fuel even when
            # its PLP ``CosVar`` is a zero placeholder — never a mini-hydro.
            if (
                auto_detect_tech
                and gen_type == "thermal"
                and gcost_is_zero
                and is_small
                and not has_fossil_fuel_token(central_name)
            ):
                gen_type = "renewable:hydro"

            # Contract-checked item; ``None`` fields are dropped.
            generator = build_generator(
                central_number,
                central_name,
                bus_number,
                gcost=gcost,
                capacity=self.capacity_of(central_name, central["pmax"]),
                pmax=pmax,
                pmin=pmin,
                type=gen_type,
            )
            if has_outage:
                generator["outage_fraction"] = "outage_fraction"
            # Self-describing cogen flag — same lookup used by
            # plexos2gtopt + gtopt_marginal_units.  Bundled CSV at
            # ``scripts/gtopt_shared/data/cogen/cen_chile_cogen.csv`` carries the full
            # CEN cogen list (Cogeneración SIP tags + pulp-mill / sulfur
            # / refinery prefixes from CEN-SIP + Informe-CEN sources).
            # The emissions-overlay fallback later sets the same flag
            # when ``--emissions-file`` carries ``thermal:cogen``
            # generator_overrides; this layer catches cogens BEFORE the
            # overlay runs so the flag is present even without
            # ``--emissions``.
            if _is_cen_cogen(central_name):
                # First-class C++ field; see include/gtopt/generator.hpp +
                # generator_enums.hpp.  L1 ("dispatched") means LP-free
                # dispatch — downstream tools still skip in merit walk-up.
                generator["cogen_mode"] = "dispatched"
            if not auto_detect_tech:
                suspected = suspect_technology(plp_type, central_name)
                if suspected:
                    generator["description"] = f"suspected {suspected}"
            json_centrals.append(generator)
        self.pmin_policy.report()

        return json_centrals

    def capacity_of(self, central_name: str, nominal: Any) -> Any:
        """``Generator.capacity`` [MW]: PLP ``PotMax`` (plpcnfce.dat), raised
        to the largest per-block ``PotMax`` of plpmance.dat when that is
        above it.

        The per-block ``pmax`` schedule comes from plpmance.dat and the
        scalar capacity from plpcnfce.dat; the two files are rounded
        independently (CEN ANGAMOS_2: 234.33 MW per block vs 234.3 MW
        nominal), and ``Generator.pmax > capacity`` is an input warning
        in gtopt.  Taking the max keeps capacity >= every block pmax.
        """
        return max_mance_capacity(
            nominal,
            self.mance_parser.get_mance_by_name(central_name)
            if self.mance_parser is not None
            else None,
        )

    def _write_parquet_files(self) -> Dict[str, List[str]]:
        """Write demand data to Parquet file format."""
        output_dir = (
            self.options["output_dir"] / "Generator"
            if "output_dir" in self.options
            else Path("Generator")
        )
        output_dir.mkdir(parents=True, exist_ok=True)

        cost_writer = CostWriter(
            self.cost_parser,
            self.central_parser,
            self.stage_parser,
            self.options,
        )
        cost_cols = cost_writer.to_parquet(output_dir)

        mance_writer = ManceWriter(
            self.mance_parser, self.central_parser, self.block_parser, self.options
        )
        mance_cols = mance_writer.to_parquet(output_dir, pmin_policy=self.pmin_policy)

        #
        # collect the cols
        #
        mcols = {}
        for d in cost_cols, mance_cols:
            for key, value in d.items():
                mcols[key] = value

        return mcols
