# -*- coding: utf-8 -*-

"""Writer for converting stage data to JSON format."""

import logging

from typing import Any, Dict, List, TypedDict, Optional, cast
from .base_writer import BaseWriter
from .stage_parser import StageParser
from .block_parser import BlockParser
from .snowmelt import keeps_plp_snowmelt

logger = logging.getLogger(__name__)


_MONTH_NAMES = [
    "",
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
]


#: Length [h] of the typical day a monthly stage repeats.
_DAY_HOURS = 24.0


class _StageRequired(TypedDict):
    """Required fields of a stage (always present)."""

    uid: int
    first_block: int
    count_block: int
    active: int
    discount_factor: float
    month: Optional[str]


class Stage(_StageRequired, total=False):
    """Represents a stage in the system."""

    dependent_hydrology: bool
    period_hours: float


class StageWriter(BaseWriter):
    """Converts stage parser data to JSON format used by GTOPT."""

    def __init__(
        self,
        stage_parser: Optional[StageParser] = None,
        block_parser: Optional[BlockParser] = None,
        options: Optional[Dict[str, Any]] = None,
    ):
        """Initialize with a BlockParser instance."""
        super().__init__(stage_parser, options)
        self.block_parser = block_parser

    def to_json_array(
        self, items: Optional[List[Dict[str, Any]]] = None
    ) -> List[Dict[str, Any]]:
        """Convert stage data to JSON array format."""
        if items is None:
            items = self.items or []

        blocks = self.block_parser.items if self.block_parser else []
        last_stage = self._get_last_stage(blocks)

        total_time = 0.0
        json_stages: List[Stage] = []
        for stage in items:
            stage_number = stage["number"]
            if stage_number > last_stage:
                continue

            month_num = stage.get("month")
            month_name = (
                _MONTH_NAMES[month_num] if month_num and 1 <= month_num <= 12 else None
            )
            jstage: Stage = {
                "uid": stage_number,
                "first_block": stage.get("first_block", 0),
                "count_block": stage.get("count_block", -1),
                "active": 1,
                "discount_factor": stage["discount_factor"],
                "month": month_name,
            }
            # ``--legacy-profile cen`` (snowmelt_apertures = keep): PLP
            # FDesh = T stages, whose backward apertures re-draw only the
            # Hid_Indep inflows (plp2gtopt.snowmelt).
            if keeps_plp_snowmelt(self.options) and stage.get("dependent_hydrology"):
                jstage["dependent_hydrology"] = True
            # ``--typical-day-volume``: the blocks of a monthly stage are one
            # typical day repeated over the month.
            if (
                (self.options or {}).get("typical_day_volume", "off") != "off"
                and jstage["count_block"] > 1
                and stage["duration"] > _DAY_HOURS
            ):
                jstage["period_hours"] = _DAY_HOURS
            total_time += stage["duration"]

            json_stages.append(jstage)
        logger.debug(
            "Total period: %d [h] %.2f [m]",
            round(total_time, 2),
            round(total_time / (30.0 * 24.0), 2),
        )

        return cast(List[Dict[str, Any]], json_stages)
