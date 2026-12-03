# -*- coding: utf-8 -*-

"""Network domain mixin for :class:`plp2gtopt.gtopt_writer.GTOptWriter`.

Holds the bus / line / demand / battery converters from PLP parsed data
into gtopt JSON arrays.  See :mod:`plp2gtopt.gtopt_writer` for the
host class wiring; this module purely encapsulates the methods.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any, Callable, Dict

from gtopt_shared.demand_tiers import tier_uid_offset

from .battery_writer import BatteryWriter
from .bus_parser import resolve_bus_voltages
from .bus_writer import BusWriter
from .demand_writer import DemandWriter
from .falla_segments import (
    DEFAULT_REAL_DEMAND_FAIL_COST_FALLBACK,
    build_falla_tiers,
)
from .line_repair import apply_line_repairs
from .line_writer import LineWriter


class NetworkMixin:
    """Bus / line / demand / battery processing for ``GTOptWriter``."""

    # Attributes provided by the host class.
    parser: Any
    planning: Dict[str, Any]  # see GTOptWriter.__init__

    # Provided by :class:`plp2gtopt._writer_generation.GenerationMixin`
    # — reachable through the MRO of ``GTOptWriter``, which composes both
    # mixins.  Annotation only (no runtime stub, which could shadow the
    # real method depending on the base-class order).
    _falla_by_bus: Callable[[], Dict[int, Dict[str, Any]]]

    def process_demands(self, options: Dict[str, Any]) -> None:
        """Process demand data to include block and stage information."""
        demands = self.parser.parsed_data.get("demand_parser", [])
        if not demands:
            return

        buses = self.parser.parsed_data.get("bus_parser", [])
        if not buses:
            return

        dems = demands.get_all()
        for demand in dems:
            bus = buses.get_bus_by_name(demand["name"])
            if bus is None:
                demand["bus"] = 0  # mark as unknown; DemandWriter skips bus==0
            else:
                demand["bus"] = bus["number"]

        blocks = self.parser.parsed_data.get("block_parser", [])
        falla_tiers, falla_uid_offset = self._falla_segment_tiers(options, buses)
        # ``split`` = legacy sibling demands; ``all`` = native curve on the
        # original demand (``Demand.fail_segments``, set below).
        native_tiers = (
            falla_tiers if options.get("falla_segments", "first") == "all" else {}
        )
        demand_writer = DemandWriter(
            demands,
            blocks,
            options,
            {} if native_tiers else falla_tiers,
            falla_uid_offset,
        )
        demand_array = demand_writer.to_json_array()

        # Set fcost from falla centrals (bus → min gcost falla).  Real
        # demands on buses without a matching falla central fall back to
        # ``default_real_demand_fail_cost`` (computed from PLP's
        # ``avg_falla_cost`` if available, else 1000 $/MWh) so they
        # aren't freely shed under the post-3581a80e default
        # ``model_options.demand_fail_cost = 0`` (kept at 0 so synthetic
        # battery-charge demands inherit fcost=0; only REAL demands need
        # the per-row fallback).  Synthetic demands are added in C++ at
        # ``System::expand_batteries`` and are NOT in this loop.
        falla_by_bus = self._falla_by_bus()
        central_parser = self.parser.parsed_data.get("central_parser")
        # Hard fallback when the case has zero falla centrals at all
        # (PLP data without any explicit curtailment encoding).  1000
        # $/MWh is the conventional PLP "very expensive" curtailment
        # price and matches gtopt's C++ default for ``demand_fail_cost``.
        default_real_fcost: float = DEFAULT_REAL_DEMAND_FAIL_COST_FALLBACK
        if central_parser is not None:
            try:
                avg = float(central_parser.avg_falla_cost())
            except (TypeError, ValueError):
                # Mock parser in unit tests — keep the fallback.
                avg = 0.0
            if avg > 0.0:
                default_real_fcost = avg

        if falla_by_bus:
            # Write Demand/fcost for fallas with cost schedules
            filed_uids = demand_writer.write_fcost(
                demand_array,
                falla_by_bus,
                self.parser.parsed_data.get("cost_parser"),
                self.parser.parsed_data.get("stage_parser"),
                central_parser,
            )
            for dem in demand_array:
                bus = dem.get("bus")
                tier_central = demand_writer.tier_centrals.get(dem.get("uid"))
                if tier_central is not None:
                    # --falla-segments all: each tier keeps its own cost.
                    dem["fcost"] = (
                        "fcost"
                        if dem.get("uid") in filed_uids
                        else tier_central.get("gcost", 0.0)
                    )
                elif bus in falla_by_bus:
                    if dem.get("uid") in filed_uids:
                        dem["fcost"] = "fcost"
                    else:
                        dem["fcost"] = falla_by_bus[bus].get("gcost", 0.0)
                else:
                    # Real demand without a matching falla → fallback default
                    dem["fcost"] = default_real_fcost
        else:
            # No falla centrals at all — apply the fallback default to
            # every real demand so they aren't freely shed under global
            # demand_fail_cost=0.
            for dem in demand_array:
                dem["fcost"] = default_real_fcost

        if native_tiers:
            demand_writer.apply_fail_segments(
                demand_array,
                native_tiers,
                self.parser.parsed_data.get("cost_parser"),
                self.parser.parsed_data.get("stage_parser"),
            )

        self.planning["system"]["demand_array"] = demand_array

    def _falla_segment_tiers(
        self, options: Dict[str, Any], buses: Any
    ) -> tuple[Dict[int, Any], int]:
        """Return ``(bus -> falla tiers, tier uid offset)``.

        Empty unless ``options["falla_segments"]`` is ``all`` / ``split``.  The uid
        offset is a power of ten above every bus and central number, so
        the tier uids never clash with real demands nor with the
        synthetic ``<battery>_dem`` battery demands (uid = central number).
        """
        if options.get("falla_segments", "first") not in ("all", "split"):
            return {}, 0
        central_parser = self.parser.parsed_data.get("central_parser")
        if not central_parser:
            return {}, 0
        tiers = build_falla_tiers(
            central_parser.centrals, self.parser.parsed_data.get("mance_parser")
        )
        numbers = [int(c.get("number", 0) or 0) for c in central_parser.centrals]
        numbers += [int(b.get("number", 0) or 0) for b in getattr(buses, "items", [])]
        return tiers, tier_uid_offset(max(numbers, default=1))

    def process_buses(self) -> None:
        """Process bus data to include block and stage information."""
        buses = self.parser.parsed_data.get("bus_parser", [])
        if not buses:
            return

        lines = self.parser.parsed_data.get("line_parser", None)
        if lines:
            resolve_bus_voltages(buses.get_all(), lines.get_all())
        self.planning["system"]["bus_array"] = BusWriter(buses).to_json_array()

    def process_lines(self, options: Dict[str, Any]) -> None:
        """Process line data to include block and stage information."""
        lines = self.parser.parsed_data.get("line_parser", [])
        blocks = self.parser.parsed_data.get("block_parser", None)
        manlis = self.parser.parsed_data.get("manli_parser", None)

        # Opt-in data repairs (--line-override / --trafo-rating-repair),
        # applied to the parsed PLP lines before any writer reads them so
        # the plpmanli.dat schedules and the JSON share the same base.
        if lines and (
            options.get("line_overrides")
            or options.get("trafo_rating_repair", "off") != "off"
        ):
            buses = self.parser.parsed_data.get("bus_parser", None)
            apply_line_repairs(
                lines.get_all(), buses.get_all() if buses else [], options
            )

        self.planning["system"]["line_array"] = LineWriter(
            lines, blocks, manlis, options
        ).to_json_array()

    def process_battery(self, options: Dict[str, Any]) -> None:
        """Process battery/ESS data and append to existing arrays."""
        battery_parser = self.parser.parsed_data.get("battery_parser", None)
        ess_parser = self.parser.parsed_data.get("ess_parser", None)
        centrals = self.parser.parsed_data.get("central_parser", None)

        # Proceed if any storage source is available
        has_battery = centrals and any(
            c.get("type") == "bateria" for c in centrals.centrals
        )
        if battery_parser is None and ess_parser is None and not has_battery:
            return

        stages = self.parser.parsed_data.get("stage_parser", None)
        buses = self.parser.parsed_data.get("bus_parser", None)
        manbat = self.parser.parsed_data.get("manbat_parser", None)
        maness = self.parser.parsed_data.get("maness_parser", None)

        output_dir = Path(options["output_dir"]) if options else Path("results")

        writer = BatteryWriter(
            battery_parser=battery_parser,
            ess_parser=ess_parser,
            central_parser=centrals,
            bus_parser=buses,
            stage_parser=stages,
            manbat_parser=manbat,
            maness_parser=maness,
            options=options,
            block_parser=self.parser.parsed_data.get("block_parser", None),
            mance_parser=self.parser.parsed_data.get("mance_parser", None),
        )

        existing_gen = self.planning["system"].get("generator_array", [])
        existing_dem = self.planning["system"].get("demand_array", [])

        result = writer.process(existing_gen, existing_dem, output_dir)

        self.planning["system"]["battery_array"] = result["battery_array"]
        self.planning["system"]["generator_array"] = result["generator_array"]
        self.planning["system"]["demand_array"] = result["demand_array"]
        if writer._clamped_warnings:  # noqa: SLF001
            self.planning.setdefault("_clamped_battery_warnings", []).extend(
                writer._clamped_warnings  # noqa: SLF001
            )
        if "converter_array" in result:
            self.planning["system"]["converter_array"] = result["converter_array"]

        # DCMod=1 ESS charge couplings → user constraints (fresh uids)
        couplings = result.get("charge_coupling_constraints", [])
        if couplings:
            ucs = self.planning["system"].setdefault("user_constraint_array", [])
            next_uid = 1 + max((int(u.get("uid", 0)) for u in ucs), default=0)
            for i, uc in enumerate(couplings):
                ucs.append({"uid": next_uid + i, **uc})

        # DCMod=2 regulation reservoirs: append to existing reservoir_array
        reg_reservoirs = result.get("regulation_reservoirs", [])
        if reg_reservoirs:
            existing_rsv = self.planning["system"].get("reservoir_array", [])
            self.planning["system"]["reservoir_array"] = existing_rsv + reg_reservoirs
