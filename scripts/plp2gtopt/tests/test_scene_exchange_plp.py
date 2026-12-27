# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt writes Scene.exchange_group from the PLP source (#1006).

``plp_hydro_4b`` has three hydrologies and the same three apertures in
every stage (plpidap2.dat).  With the default snowmelt treatment
(stagewise-independent apertures) every scene shares the same future:
one group.  ``--legacy-profile cen`` (snowmelt_apertures = keep) keeps
PLP's deshielo stages, where each scene repeats its own hydrology: the
scenes split, with the reason, and a requested one_phi falls back.
"""

from __future__ import annotations

import json
import logging
import shutil
from pathlib import Path
from typing import Any

import pytest

from plp2gtopt.plp2gtopt import convert_plp_case

_HYDRO = Path(__file__).resolve().parents[2] / "cases" / "plp_hydro_4b"


def _source(tmp_path: Path, fdesh: tuple[int, ...]) -> Path:
    src = tmp_path / "src"
    shutil.copytree(_HYDRO, src)
    eta = src / "plpeta.dat"
    out = []
    for line in eta.read_text(encoding="utf-8").split("\n"):
        tok = line.split()
        if len(tok) >= 6 and tok[2].isdigit() and int(tok[2]) in fdesh:
            head, _, tail = line.partition(tok[3])
            line = head + "T" + tail if tok[3] == "F" else line
        out.append(line)
    eta.write_text("\n".join(out), encoding="utf-8")
    return src


def _convert(src: Path, out: Path, **extra: Any) -> dict[str, Any]:
    out.mkdir()
    opts: dict[str, Any] = {
        "input_dir": src,
        "output_dir": out,
        "output_file": out / "case.json",
        "hydrologies": "1,2,3",
        "last_stage": -1,
        "last_time": -1,
        "compression": "snappy",
        "probability_factors": None,
        "discount_rate": 0.0,
        "management_factor": 0.0,
        "method": "sddp",
    }
    opts.update(extra)
    convert_plp_case(opts)
    return json.loads((out / "case.json").read_text(encoding="utf-8"))


def _groups(planning: dict[str, Any]) -> list[Any]:
    return [s.get("exchange_group") for s in planning["simulation"]["scene_array"]]


def test_default_snowmelt_one_group(tmp_path: Path) -> None:
    """Default conversion: common apertures in every stage, one group."""
    planning = _convert(_source(tmp_path, (2, 3)), tmp_path / "out")
    assert _groups(planning) == [0, 0, 0]
    assert planning["options"]["sddp_options"]["cut_sharing_mode"] == "none"


def test_legacy_deshielo_splits_with_reason(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """--legacy-profile cen deshielo stages: every scene its own group."""
    with caplog.at_level(logging.INFO):
        planning = _convert(
            _source(tmp_path, (2, 3)),
            tmp_path / "out",
            snowmelt_apertures="keep",
            cut_sharing_mode="one_phi",
        )
    assert _groups(planning) == [0, 1, 2]
    assert "snowmelt (legacy FDesh" in caplog.text
    assert "exchange groups: split: scene 2 vs scene 1" in caplog.text
    # one_phi over three single-scene groups is kept, with a warning.
    assert planning["options"]["sddp_options"]["cut_sharing_mode"] == "one_phi"
    assert "one_phi requested but the scenes are not all exchangeable" in caplog.text
    assert "keeping one_phi (user choice)" in caplog.text
