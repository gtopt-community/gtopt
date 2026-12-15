# -*- coding: utf-8 -*-

"""Network domain mixin for :class:`plp2gtopt.gtopt_writer.GTOptWriter`.

Holds the bus / line / demand / battery converters from PLP parsed data
into gtopt JSON arrays.  See :mod:`plp2gtopt.gtopt_writer` for the
host class wiring; this module purely encapsulates the methods.
"""

from __future__ import annotations

import logging
from pathlib import Path
from typing import Any, Callable, Dict

from gtopt_shared.demand_tiers import tier_uid_offset
from gtopt_shared.line_ties import DEFAULT_COUPLER_MODE, declare_ties

from .battery_writer import BatteryWriter
from .bus_parser import resolve_bus_voltages
from .bus_writer import BusWriter
from .demand_writer import DemandWriter
from .falla_segments import FALLA_COST_ATOL, build_falla_tiers
from .line_repair import apply_line_repairs
from .line_writer import LineWriter

_logger = logging.getLogger(__name__)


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

        loaded = {
            str(d.get("name"))
            for d in dems
            if len(d.get("values", ())) and float(max(d["values"])) > 0.0
        }
        self._set_demand_fcost(demand_writer, demand_array, loaded)

        if native_tiers:
            demand_writer.apply_fail_segments(
                demand_array,
                native_tiers,
                self.parser.parsed_data.get("cost_parser"),
                self.parser.parsed_data.get("stage_parser"),
            )

        self.planning["system"]["demand_array"] = demand_array

    def _set_demand_fcost(
        self,
        demand_writer: DemandWriter,
        demand_array: list[Dict[str, Any]],
        loaded: set[str],
    ) -> None:
        """Per-demand ``fcost`` only where it differs from the global VOLL.

        ``model_options.demand_fail_cost`` already carries the cheapest
        falla cost of the case (:func:`falla_cost_floor`, set by
        ``process_options``) and reaches every demand without an
        ``fcost``.  A demand keeps its own ``fcost`` only when its bus
        prices curtailment differently: a dearer falla, a ``plpcosce``
        schedule (``Demand/fcost`` file) or, under ``--falla-segments
        split``, the cost of its tier.  A demand in *loaded* (positive
        load somewhere) on a bus without any falla central is warned
        about: PLP has no curtailment there, the global VOLL applies.
        """
        model = self.planning.get("options", {}).get("model_options", {})
        reference = float(model.get("demand_fail_cost") or 0.0)
        falla_by_bus = self._falla_by_bus()
        filed_uids: set[Any] = set()
        if falla_by_bus:
            filed_uids = demand_writer.write_fcost(
                demand_array,
                falla_by_bus,
                self.parser.parsed_data.get("cost_parser"),
                self.parser.parsed_data.get("stage_parser"),
                self.parser.parsed_data.get("central_parser"),
            )
        no_falla: list[str] = []
        for dem in demand_array:
            uid = dem.get("uid")
            central = demand_writer.tier_centrals.get(uid)
            if central is None:
                central = falla_by_bus.get(dem.get("bus"))  # type: ignore[arg-type]
            if uid in filed_uids:
                dem["fcost"] = "fcost"
            elif central is None:
                if falla_by_bus and str(dem.get("name")) in loaded:
                    no_falla.append(str(dem.get("name")))
            elif abs(float(central.get("gcost", 0.0)) - reference) > FALLA_COST_ATOL:
                dem["fcost"] = float(central.get("gcost", 0.0))
        if no_falla:
            _logger.warning(
                "%d demand(s) on buses without a FALLA central get the global "
                "demand_fail_cost %g (PLP has no curtailment there): %s",
                len(no_falla),
                reference,
                ", ".join(no_falla[:10]) + (" ..." if len(no_falla) > 10 else ""),
            )
        kept = sum(1 for dem in demand_array if "fcost" in dem)
        _logger.info(
            "  demand_fail_cost %g (cheapest FALLA); %d demand(s) keep their own fcost",
            reference,
            kept,
        )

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

        line_array = LineWriter(lines, blocks, manlis, options).to_json_array()
        # --coupler-mode tie (default): bus couplers / aux-bus ties with a
        # placeholder reactance become explicit zero-impedance ties
        # (gtopt_shared.line_ties); raw (--legacy-profile cen) keeps PLP X.
        declare_ties(
            line_array,
            self.planning["system"].get("bus_array", []),
            mode=str(
                (options or {}).get("coupler_mode", DEFAULT_COUPLER_MODE)
                or DEFAULT_COUPLER_MODE
            ),
        )
        self.planning["system"]["line_array"] = line_array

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
