# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Typical-day and multi-year time grids of the VAD study."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import main as cli
from opendss2gtopt import vad_time as vt


def _peak(lmax: Any = None) -> dict[str, Any]:
    return {
        "simulation": {
            "annual_discount_rate": 0.06,
            "block_array": [{"uid": i + 1, "duration": 1} for i in range(24)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 24}],
        },
        "system": {
            "demand_array": [
                {"name": "d", "lmax": [[float(i) for i in range(24)]]},
                {"name": "c", "lmax": 2.0 if lmax is None else lmax},
                {"name": "n"},
            ],
            "generator_profile_array": [{"profile": [[[0.5] * 24]]}],
        },
    }


def test_expand_typical_and_multiyear() -> None:
    days = (vt.TypicalDay("low", 300, 0.5, 1.0, 2.0), vt.TypicalDay("pk", 65, 1.0))
    pl = vt.expand_time(_peak(), days)
    st = pl["simulation"]["stage_array"]
    assert [s["name"] for s in st] == ["pk", "low"]  # peak day first
    assert st[1]["discount_factor"] > 1.0  # undo the intra-year discount
    d = pl["system"]["demand_array"]
    assert d[0]["lmax"][1] == pytest.approx([0.5 * 11.5] * 24)  # flattened
    assert d[1]["lmax"][1] == pytest.approx([1.0] * 24)
    assert pl["system"]["generator_profile_array"][0]["profile"][0][1][0] == 1.0
    multi = vt.expand_time(_peak(), days, levels=vt.year_levels(2, 1.21, None))
    names = [s["name"] for s in multi["simulation"]["stage_array"]]
    assert names == ["y1_pk", "y1_low", "y2_pk", "y2_low"]
    assert vt.stage_years(multi) == [0, 0, 1, 1]
    assert vt.stage_years(pl) == [0, 0]
    assert multi["system"]["demand_array"][1]["lmax"][2][0] == pytest.approx(2.42)
    no_rate = _peak()
    no_rate["simulation"]["annual_discount_rate"] = 0.0
    assert (
        "discount_factor"
        not in vt.expand_time(no_rate, days)["simulation"]["stage_array"][1]
    )


def test_expand_errors_and_levels() -> None:
    with pytest.raises(ValueError, match="24-block"):
        vt.expand_time({"simulation": {"block_array": [], "stage_array": []}})
    with pytest.raises(ValueError, match="no typical days"):
        vt.expand_time(_peak(), ())
    with pytest.raises(ValueError, match="365"):
        vt.expand_time(_peak(), (vt.TypicalDay("a", 10),))
    with pytest.raises(ValueError, match="years"):
        vt.year_levels(0, 1.5, None)
    assert vt.year_levels(2, 1.5, 0.1) == pytest.approx([1.1, 1.21])
    assert vt.year_levels(2, 1.44, None) == pytest.approx([1.2, 1.44])


def test_csv_readers(tmp_path: Path) -> None:
    p = tmp_path / "days.csv"
    p.write_text(
        "name,weight,load,flatten,pv\na,300,0.5,,\nb,65,1,0.2,0.9\n", encoding="utf-8"
    )
    days = vt.load_days_csv(p)
    assert days[0].load == 0.5 and days[0].pv == 1.0 and days[1].flatten == 0.2
    (tmp_path / "e.csv").write_text("name,weight\n", encoding="utf-8")
    with pytest.raises(ValueError, match="no typical days"):
        vt.load_days_csv(tmp_path / "e.csv")
    s = tmp_path / "s.csv"
    s.write_text("class,h1\n#c\n\nres," + ",".join(["2"] * 24) + "\n", encoding="utf-8")
    assert vt.load_shapes_csv(s)["res"] == (1.0,) * 24
    s.write_text("bad,1,2\n", encoding="utf-8")
    with pytest.raises(ValueError, match="values"):
        vt.load_shapes_csv(s)
    s.write_text("zero," + ",".join(["0"] * 24) + "\n", encoding="utf-8")
    with pytest.raises(ValueError, match="positive"):
        vt.load_shapes_csv(s)


def test_cli_vad_time_hook(tmp_path: Path) -> None:
    from opendss2gtopt.feeders import (  # pylint: disable=import-outside-toplevel
        synthetic_feeder_dss,
    )

    dss = tmp_path / "f.dss"
    dss.write_text(synthetic_feeder_dss(8), encoding="utf-8")
    days = tmp_path / "d.csv"
    days.write_text("name,weight,load\npk,65,1\nlow,300,0.6\n", encoding="utf-8")
    for mode, extra, nst in (
        ("typical", ["--typical-days", str(days)], 2),
        ("multiyear", ["--years", "3"], 15),
        ("peak", [], 1),
    ):
        out = tmp_path / mode
        args = [
            str(dss),
            "--study",
            "vad",
            "--vad-time",
            mode,
            "-o",
            str(out),
            "--name",
            "f",
            *extra,
        ]
        with pytest.raises(SystemExit) as exc:
            cli.main(args)
        assert exc.value.code == 0
        pl = json.loads((out / "f.json").read_text())
        assert len(pl["simulation"]["stage_array"]) == nst
