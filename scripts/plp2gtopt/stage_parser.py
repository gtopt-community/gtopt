# -*- coding: utf-8 -*-


"""Parser for plpeta.dat format files containing stage data."""

from typing import Any, List, Dict, Optional


from .base_parser import BaseParser


def _parse_fortran_bool(token: str) -> bool:
    """Fortran list-directed LOGICAL: ``T``/``.TRUE.``/``F``/``.FALSE.``."""
    t = token.strip().strip(".").strip("'").upper()
    if t.startswith("T"):
        return True
    if t.startswith("F"):
        return False
    raise ValueError(f"invalid FDesh flag {token!r} (expected T or F)")


class StageParser(BaseParser):
    """Parser for plpeta.dat format files containing stage data.

    Handles:
    - File parsing and validation
    - Stage data structure creation
    - Duration and discount factor calculation
    """

    def parse(self, parsers: Optional[dict[str, Any]] = None) -> None:
        """Parse the stage file and populate the stages structure."""
        self.validate_file()
        lines = self._read_non_empty_lines()

        idx = 0
        # Extract just the number part from first line (may have trailing metadata)
        first_line_parts = lines[idx].split()
        num_stages = self._parse_int(first_line_parts[0])
        idx += 1

        for _ in range(num_stages):
            # Parse stage line w/format: Ano Mes Etapa FDesh NHoras FactTasa TipoEtapa
            parts = lines[idx].split()
            if len(parts) < 6:
                raise ValueError(f"Invalid stage entry at line {idx + 1}")

            # `Mes` in plpeta.dat is a HYDROLOGICAL month (1 = April ..
            # 12 = March; the calendar year rolls at month 10 = January
            # — see the PLP convention in genpdmaule.f:1860-1862
            # and leelajam.f, plus the February=672h discriminator in
            # the production files).  Convert to the calendar month
            # (1 = January .. 12 = December) that every downstream
            # consumer (Stage.month, the agreement schedules) expects.
            hydro_month = int(parts[1])
            month = ((hydro_month + 2) % 12) + 1
            stage_num = int(parts[2])  # Etapa is the stage number
            # FDesh: dependent-hydrology (snowmelt) stage.  In PLP's
            # backward pass the apertures of such a stage re-draw only the
            # centrals with Hid_Indep = T (plp-fasedual.f: ApertInd2 vs
            # ApertInd(IApert, ISimul, IEta); plpidape.dat lists the
            # simulation's own hydrology for every aperture there).
            dependent_hydrology = parts[3].strip().upper() == "T"
            duration = float(parts[4])  # NHoras is the duration
            # Calculate discount factor from FactTasa if present, default to 1.0
            discount_factor = (
                1.0 / float(parts[5])
                if len(parts) > 5 and float(parts[5]) != 0
                else 1.0
            )
            idx += 1
            stage = {
                "number": stage_num,
                "month": month,
                # PLP `Ano` column: 1-based year index of the case — the
                # Maule manual-year tables (PRiegoMauleAnual,
                # QRiego105Anual) are keyed by it.
                "year": int(parts[0]),
                "duration": duration,
                "discount_factor": discount_factor,
                "dependent_hydrology": dependent_hydrology,
                # PLP `FDesh` (FDepHidEta, leeeta.f): T on the snowmelt
                # (deshielo) stages.  PLP then keeps each simulation on its
                # own hydrology class: identity transition of the future
                # cost (plp-fijasimu.f, defprbpd.f) and own-class openings
                # for the snowmelt-dependent inflows (plpidape.dat).
                "hydro_dependent": _parse_fortran_bool(parts[3]),
            }

            self._append(stage)

    @property
    def stages(self) -> List[Dict[str, Any]]:
        """Return the parsed stages structure."""
        return self.get_all()

    @property
    def num_stages(self) -> int:
        """Return the number of stages in the file."""
        return len(self.stages)
