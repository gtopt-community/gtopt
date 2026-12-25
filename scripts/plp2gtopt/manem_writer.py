# -*- coding: utf-8 -*-

"""Writer for converting reservoir maintenance data to JSON format."""

from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple, TypedDict, cast

import pandas as pd
from .base_writer import BaseWriter
from .block_parser import BlockParser
from .manem_parser import ManemParser
from .central_parser import CentralParser
from .stage_parser import StageParser


class ReservoirMaintenance(TypedDict):
    """Represents reservoir maintenance data."""

    name: str
    stage: List[int]
    emin: List[float]
    emax: List[float]


class ManemWriter(BaseWriter):
    """Converts reservoir maintenance parser data to JSON format used by GTOPT."""

    def __init__(
        self,
        manem_parser: Optional[ManemParser] = None,
        central_parser: Optional[CentralParser] = None,
        stage_parser: Optional[StageParser] = None,
        options: Optional[Dict[str, Any]] = None,
        block_parser: Optional[BlockParser] = None,
    ):
        """Initialize with a ManemParser instance.

        Args:
            manem_parser: Parser for reservoir maintenance data
            central_parser: Parser for central data
            stage_parser: Parser for stage data
            options: Dictionary of writer options (``emin_step``:
                ``stage_end`` (default) or ``every_block``)
            block_parser: Parser for block data (``emin_step =
                stage_end`` needs the blocks of each stage)
        """
        super().__init__(manem_parser, options)
        self.central_parser = central_parser
        self.stage_parser = stage_parser
        self.block_parser = block_parser

    def _emin_at_stage_end(self, df: pd.DataFrame) -> pd.DataFrame:
        """PLP reading of a raised minimum volume: binding at stage end.

        PLP checks the ``plpmanem.dat`` minimum volume on the volume at
        the END of each stage.  gtopt applies ``emin`` to every block's
        volume, so a minimum that steps UP from one stage to the next
        would already bind at the first block of the new stage, which PLP
        never asks (the reservoir has the whole stage to fill).  With
        ``emin_step = stage_end`` the blocks of such a stage, except its
        last one, keep the previous stage's minimum; a minimum that stays
        or falls is unchanged in every block.  The first stage, and a
        stage after a gap in the index, keep their own value.

        Returns a ``block, stage, <cols>`` frame when some minimum steps
        up, else @p df unchanged (stage-indexed).
        """
        blocks = list(getattr(self.block_parser, "blocks", None) or [])
        if df.empty or not blocks or "stage" not in df.columns:
            return df
        by_stage: Dict[int, List[int]] = {}
        for blk in blocks:
            by_stage.setdefault(int(blk["stage"]), []).append(int(blk["number"]))
        data_cols = [c for c in df.columns if c != "stage"]
        rows: List[Dict[str, Any]] = []
        stepped = False
        prev: Dict[str, float] = {}
        prev_stage: Optional[int] = None
        for _, row in df.sort_values("stage").iterrows():
            stage = int(row["stage"])
            stage_blocks = sorted(by_stage.get(stage, []))
            contiguous = bool(prev) and prev_stage == stage - 1
            for k, block in enumerate(stage_blocks):
                out: Dict[str, Any] = {"block": block, "stage": stage}
                for col in data_cols:
                    value = float(row[col])
                    if contiguous and k < len(stage_blocks) - 1 and value > prev[col]:
                        value = prev[col]
                        stepped = True
                    out[col] = value
                rows.append(out)
            prev = {col: float(row[col]) for col in data_cols}
            prev_stage = stage
        if not stepped:
            return df
        return pd.DataFrame(rows, columns=["block", "stage", *data_cols])

    def to_json_array(
        self, items: Optional[List[Dict[str, Any]]] = None
    ) -> List[Dict[str, Any]]:
        """Convert maintenance data to JSON array format."""
        if items is None:
            items = self.items or []
        json_manems: List[ReservoirMaintenance] = [
            {
                "name": manem["name"],
                "stage": manem["stage"].tolist(),
                "emin": manem["emin"].tolist(),
                "emax": manem["emax"].tolist(),
            }
            for manem in items
        ]
        return cast(List[Dict[str, Any]], json_manems)

    def _create_dataframe_for_field(
        self, field: str, items: list[dict[str, Any]]
    ) -> pd.DataFrame:
        """Create a DataFrame for a specific maintenance field (emin/emax).

        The emin/emax field must be DENSE — every stage of every reservoir
        with maintenance data gets a value.  ``_create_dataframe`` already
        fills stages NOT listed in the manem entry with the reservoir's BASE
        ``emin`` / ``emax`` (the ``fill_field`` default sourced from
        ``central_parser``).  But when a reservoir's CentralParser record is
        missing the base ``emin`` / ``emax`` field, the per-column fill
        default is absent and the uncovered stages come back as ``NaN`` — a
        NaN bound would corrupt the C++ ``Reservoir`` reader (it broadcasts a
        stage-indexed series across all blocks).  Guard against that here by
        re-filling any residual NaN from the reservoir's base value
        (falling back to 0.0 only when the base itself is unknown), so the
        emitted profile is always complete.
        """
        df = self._create_dataframe(
            items=items,
            unit_parser=self.central_parser,
            index_parser=self.stage_parser,
            value_field=field,
            index_field="stage",
            fill_field=field,
            skip_types=("falla",),
        )

        # Dense-default guard: re-fill any remaining NaN (reservoir whose
        # CentralParser record lacks the base ``field``) with the per-column
        # base value, then 0.0 as a last resort.  ``stage`` (the index
        # column) is never NaN, so it is unaffected.
        if not df.empty:
            data_cols = [c for c in df.columns if c != "stage"]
            for col in data_cols:
                if df[col].isna().any():
                    base = self._base_value_for_column(field, col)
                    df[col] = df[col].fillna(base)

        return df

    def _base_value_for_column(self, field: str, col_name: str) -> float:
        """Return the reservoir BASE ``emin``/``emax`` for a data column.

        Columns are labelled ``uid:<N>`` (or the reservoir name).  Resolve
        back to the CentralParser record and read its base ``field`` value;
        fall back to 0.0 when the central record or field is unavailable.
        """
        if self.central_parser is None:
            return 0.0
        label = col_name.split(":", 1)[1] if col_name.startswith("uid:") else col_name
        unit = None
        # Try numeric uid first, then name.
        try:
            number = int(label)
        except ValueError:
            number = None
        if number is not None and hasattr(self.central_parser, "get_item_by_number"):
            try:
                unit = self.central_parser.get_item_by_number(number)
            except (KeyError, IndexError, ValueError):
                unit = None
        if unit is None and hasattr(self.central_parser, "get_item_by_name"):
            try:
                unit = self.central_parser.get_item_by_name(label)
            except (KeyError, IndexError, ValueError):
                unit = None
        if unit and field in unit:
            try:
                return float(unit[field])
            except (TypeError, ValueError):
                return 0.0
        return 0.0

    def to_dataframe(
        self, items: Optional[List[Dict[str, Any]]] = None
    ) -> Tuple[pd.DataFrame, pd.DataFrame]:
        """Convert maintenance data to pandas DataFrames for emin and emax."""
        if items is None:
            items = self.items or []

        if not items:
            return pd.DataFrame(), pd.DataFrame()

        try:
            df_emin = self._create_dataframe_for_field("emin", items).copy()
            if self.options.get("emin_step", "stage_end") == "stage_end":
                df_emin = self._emin_at_stage_end(df_emin)
            df_emax = self._create_dataframe_for_field("emax", items).copy()

            return df_emin, df_emax
        except Exception as e:
            raise ValueError(f"Failed to create DataFrames: {str(e)}") from e

    def to_parquet(
        self, output_dir: Path, items: Optional[List[Dict[str, Any]]] = None
    ) -> Dict[str, List[str]]:
        """Write maintenance data to Parquet/CSV files for emin and emax."""
        cols: Dict[str, List[str]] = {"emin": [], "emax": []}
        df_emin, df_emax = self.to_dataframe(items)

        cols["emin"] = df_emin.columns.tolist() if not df_emin.empty else []
        cols["emax"] = df_emax.columns.tolist() if not df_emax.empty else []

        output_dir.mkdir(parents=True, exist_ok=True)
        if not df_emin.empty:
            self.write_dataframe(df_emin, output_dir, "emin")
        if not df_emax.empty:
            self.write_dataframe(df_emax, output_dir, "emax")

        return cols
