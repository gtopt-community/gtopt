"""vmin is a hard floor in every block.
PLP's vmin (plpcnfce, overwritten per stage by plpmanem) bounds the
stage-end volume ``vf<u>`` of every stage (genpdcot.f:146).  plp2gtopt
writes ``strict_storage_emin = true`` so gtopt's ``emin`` bounds sini,
every block and the stage end, and gives a reservoir that starts below
vmin ``emin_ramp = from_eini``.
"""

from __future__ import annotations

import logging
from typing import Any, Dict, Optional

import numpy as np
import pytest

from ..gtopt_writer import GTOptWriter
from ..junction_writer import JunctionWriter
from ._falla_case import falla_case_parser
from .test_soft_storage_bounds import (
    MockCentralParser,
    MockManemParser,
    MockStageParser,
    _make_reservoir_central,
)


def _reservoir(
    *,
    vol_ini: float,
    emin: float = 50.0,
    manem: Optional[Dict[str, Any]] = None,
    options: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    central = _make_reservoir_central(emin=emin)
    central["vol_ini"] = vol_ini
    writer = JunctionWriter(
        central_parser=MockCentralParser([central]),
        manem_parser=MockManemParser(manem) if manem is not None else None,
        stage_parser=MockStageParser(num=4),
        options=options or {},
    )
    [system] = writer.to_json_array()
    return next(r for r in system["reservoir_array"] if r["name"] == "RsvA")


def _manem(stage1_emin: float) -> Dict[str, Any]:
    return {
        "name": "RsvA",
        "stage": np.array([1, 3], dtype=np.int32),
        "emin": np.array([stage1_emin, 80.0], dtype=np.float64),
        "emax": np.array([200.0, 200.0], dtype=np.float64),
    }


def test_eini_below_vmin_ramps_from_eini(caplog):
    caplog.set_level(logging.INFO, logger="plp2gtopt.junction_writer")
    res = _reservoir(vol_ini=30.0, emin=50.0)
    assert res["emin_ramp"] == "from_eini"
    assert "below vmin" in caplog.text


@pytest.mark.parametrize("vol_ini", [50.0, 100.0])
def test_eini_at_or_above_vmin_has_no_ramp(vol_ini):
    assert "emin_ramp" not in _reservoir(vol_ini=vol_ini, emin=50.0)


def test_first_stage_manem_vmin_overrides_cnfce():
    # cnfce vmin 50 hm3 < eini 70 hm3, but plpmanem lifts stage 1 to
    # 90 hm3: the reservoir starts below its stage-1 vmin.
    res = _reservoir(vol_ini=70.0, emin=50.0, manem=_manem(90.0))
    assert res["emin_ramp"] == "from_eini"
    # A manem stage-1 vmin below eini needs no ramp.
    res = _reservoir(vol_ini=70.0, emin=50.0, manem=_manem(60.0))
    assert "emin_ramp" not in res


def test_daily_cycle_reservoir_has_no_ramp():
    # It ends every stage where it starts: gtopt brings the volume into
    # the band of the stage (stage 1 at 90 hm3 here).
    res = _reservoir(
        vol_ini=70.0,
        emin=50.0,
        manem=_manem(90.0),
        options={"daily_cycle_reservoirs": "RsvA"},
    )
    assert res["daily_cycle"] is True and res["eini"] == pytest.approx(70.0)
    assert "emin_ramp" not in res


def test_lax_mode_writes_no_ramp():
    res = _reservoir(
        vol_ini=30.0,
        emin=50.0,
        options={"model_options": {"strict_storage_emin": False}},
    )
    assert "emin_ramp" not in res


def test_terminal_floor_reads_the_last_stage_manem():
    writer = JunctionWriter(
        central_parser=MockCentralParser([_make_reservoir_central(emin=50.0)]),
        manem_parser=MockManemParser(_manem(60.0)),
        stage_parser=MockStageParser(num=3),
        options={},
    )
    central = _make_reservoir_central(emin=50.0)
    # Stage 3 (last) is listed at 80 hm3; stage 2 is not (cnfce 50 hm3).
    assert writer._terminal_volume_floor(central) == pytest.approx(80.0)
    assert writer._stage_volume_floor(central, 2) == pytest.approx(50.0)


def test_writer_emits_strict_storage_emin_true():
    writer = GTOptWriter(falla_case_parser())
    writer.process_options({"output_dir": "out"})
    assert writer.planning["options"]["model_options"]["strict_storage_emin"] is True
