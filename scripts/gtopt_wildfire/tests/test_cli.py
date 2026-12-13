# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-wildfire`` end to end on synthetic data, network mocked."""

import argparse
import json
from datetime import date, datetime, timedelta, timezone, tzinfo
from pathlib import Path

import pandas as pd
import pytest

import dlr2gtopt._towers as tw
from gtopt_wildfire import __main__ as cli
from gtopt_wildfire import _danger as dg
from gtopt_wildfire.tests import _fixtures as fx

# Frozen clock: the moment the old wall-clock version first failed
# (2026-12-06 00:20 Chile = 03:20 UTC). Every "now" of the
# CLI and the danger sources reads it, so the run never depends on the date.
NOW = datetime(2026, 12, 6, 3, 20, tzinfo=timezone.utc)
TODAY = NOW.date()


class _FrozenDatetime(datetime):
    """``datetime`` whose ``now()`` is :data:`NOW`."""

    @classmethod
    def now(cls, tz: tzinfo | None = None) -> "_FrozenDatetime":
        t = NOW.astimezone(tz) if tz else NOW.astimezone().replace(tzinfo=None)
        return cls.combine(t.date(), t.timetz())


def _towers(tmp_path: Path) -> Path:
    pts = [fx.point_at(c, 100) for c in (10, 60, 110, 160, 190)]
    rows = ["line,tower_seq,lat,lon"]
    rows += [f"L1,{k},{lat:.7f},{lon:.7f}" for k, (lat, lon) in enumerate(pts)]
    far = [(-40.0, -72.0), (-40.0, -72.001)]
    rows += [f"L2,{k},{lat},{lon}" for k, (lat, lon) in enumerate(far)]
    p = tmp_path / "towers.csv"
    p.write_text("\n".join(rows) + "\n", encoding="utf-8")
    return p


def _net(tmp_path: Path) -> fx.FakeNet:
    lat, lon = fx.point_at(100, 100)
    # the page DMC serves at NOW: its latest 08:00 / 20:00 local run
    gen = dg.dmc_issue(dg.local_now(clock=lambda: NOW))
    page = fx.dmc_page(
        [("Near", lat, lon, 32.0, 20.0, 10.0)],
        generated=gen.strftime("%d-%m-%Y %H:%M"),
    ).encode()
    bbox = (lat - 1.0, lon - 1.0, lat + 1.0, lon + 1.0)

    def gwis(url: str) -> bytes:
        day = date.fromisoformat(url.split("TIME=")[1][:10])
        return fx.fwi_tiff(0.0 if day > TODAY + timedelta(days=1) else 30.0, bbox)

    def om(url: str) -> bytes:
        n = url.split("latitude=")[1].split("&")[0].count(",") + 1
        item = fx.open_meteo_item(TODAY - timedelta(days=5), 10, 25.0, 30.0, 15.0)
        return json.dumps([item] * n if n > 1 else item).encode()

    return fx.FakeNet(
        {"meteochile": lambda u: page, "maps.effis": gwis, "open-meteo": om}
    )


@pytest.fixture(name="env")
def _env(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> dict[str, Path]:
    raster = fx.write_class_raster(tmp_path / "r" / "5_riesgo.tif")
    net = _net(tmp_path)
    monkeypatch.setattr(tw, "urllib_get", net)
    for mod in (cli, dg):
        monkeypatch.setattr(mod, "datetime", _FrozenDatetime)
    return {"raster": raster, "towers": _towers(tmp_path), "tmp": tmp_path}


def _common(env: dict[str, Path]) -> list[str]:
    return [
        "--cache-root",
        str(env["tmp"] / "cache"),
        "--pause",
        "0",
        "--start",
        TODAY.isoformat(),
        "--days",
        "4",
    ]


def test_run_end_to_end_and_offline(
    env: dict[str, Path], capsys: pytest.CaptureFixture[str]
) -> None:
    out = env["tmp"] / "out"
    rc = cli.main(
        [
            "-v",
            "run",
            "--towers",
            str(env["towers"]),
            "--raster",
            str(env["raster"].parent),
            "--danger-source",
            "dmc,gwis,openmeteo-fwi",
            *_common(env),
            "-K",
            "100",
            "--block-hours",
            "6",
            "--format",
            "csv",
            "--gtopt-line",
            "L1=line_one",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    risk = json.loads((out / "wildfire_risk.json").read_text())
    l1 = risk["lines"]["L1"]
    assert all(v is not None and v > 0 for v in l1)
    assert risk["lines"]["L2"] == [0.0, 0.0, 0.0, 0.0]  # outside the raster: weight 0
    srcs = {p["source"] for p in risk["metadata"]["provenance"]}
    assert srcs == {"dmc", "gwis", "openmeteo-fwi"}
    gj = json.loads((out / "wildfire_spans.geojson").read_text())
    p0 = gj["features"][0]["properties"]
    assert p0["danger_source"] == "dmc" and p0["danger"] == "dmc30_2"
    day3 = gj["features"][0]["properties"]["danger_by_date"]
    assert list(day3)[3] == (TODAY + timedelta(days=3)).isoformat()
    df = pd.read_csv(out / "LineCommitment" / "wildfire_status_cost.csv")
    assert len(df) == 16 * 2 and set(df["uid"]) == {1, 2}
    snip = json.loads((out / "wildfire_line_commitment.json").read_text())
    assert snip["system"]["line_commitment_array"][0]["line"] == "line_one"
    meta = json.loads((out / "wildfire_status_cost.meta.json").read_text())
    assert meta["k_price"] == 100.0
    assert "L1" in capsys.readouterr().out

    # offline: same result from the cache, no network
    def boom(url: str) -> bytes:
        raise AssertionError(url)

    tw.urllib_get = boom  # monkeypatch restores it
    dfile = env["tmp"] / "d.json"
    assert (
        cli.main(
            [
                "danger",
                "--structural",
                str(out / "wildfire_structural.csv"),
                "--danger-source",
                "gwis,dmc",
                "--offline",
                *_common(env),
                "-o",
                str(dfile),
            ]
        )
        == 0
    )
    doc = json.loads(dfile.read_text())
    assert [s["source"] for s in doc["series"]] == ["gwis", "dmc"]


def test_steps_with_planning_and_blocks(env: dict[str, Path]) -> None:
    a, b = fx.point_at(20, 50), fx.point_at(180, 50)
    plan = {
        "system": {
            "bus_array": [
                {"uid": 1, "name": "b1", "lat": a[0], "lon": a[1]},
                {"uid": 2, "name": "b2", "lat": b[0], "lon": b[1]},
                {"uid": 3, "name": "b3"},
            ],
            "line_array": [
                {"uid": 5, "name": "lx", "bus_a": 1, "bus_b": 2},
                {"uid": 6, "name": "ly", "bus_a": 1, "bus_b": 3},
            ],
        }
    }
    pj = env["tmp"] / "plan.json"
    pj.write_text(json.dumps(plan), encoding="utf-8")
    sfile, dfile, out = env["tmp"] / "s.csv", env["tmp"] / "d.json", env["tmp"] / "o"
    assert (
        cli.main(
            [
                "structural",
                "--planning",
                str(pj),
                "--raster",
                str(env["raster"]),
                "-o",
                str(sfile),
            ]
        )
        == 0
    )
    assert (
        cli.main(
            [
                "danger",
                "--structural",
                str(sfile),
                "--danger-source",
                "gwis",
                *_common(env),
                "-o",
                str(dfile),
            ]
        )
        == 0
    )
    assert (
        cli.main(
            [
                "risk",
                "--structural",
                str(sfile),
                "--danger",
                str(dfile),
                "--map-date",
                (TODAY + timedelta(days=1)).isoformat(),
                "--line-agg",
                "max",
                "--fwi-multipliers",
                "1,1,1,1,1,1",
                "--prefix",
                "p",
                "-o",
                str(out),
            ]
        )
        == 0
    )
    risk = json.loads((out / "p_risk.json").read_text())
    assert risk["lines"]["lx"][2] is None  # GWIS has no data from day 2
    blocks = env["tmp"] / "blocks.csv"
    blocks.write_text("stage,block,hours\n1,1,12\n1,2,12\n1,3,24\n", encoding="utf-8")
    assert (
        cli.main(
            [
                "emit",
                "--risk",
                str(out / "p_risk.json"),
                "--prefix",
                "p",
                "-K",
                "2",
                "--blocks",
                str(blocks),
                "--missing",
                "zero",
                "--uid-base",
                "10",
                "-o",
                str(out),
            ]
        )
        == 0
    )
    df = pd.read_parquet(out / "LineCommitment" / "p_status_cost.parquet")
    assert df["uid"].tolist() == [10, 10, 10]
    assert df["value"].iloc[2] == pytest.approx(2.0 * risk["lines"]["lx"][1])


def test_errors(env: dict[str, Path], tmp_path: Path) -> None:
    with pytest.raises(SystemExit, match="no spans"):
        cli.main(["structural", "--raster", "x", "-o", str(tmp_path / "s.csv")])
    with pytest.raises(SystemExit, match="no class raster"):
        cli.main(
            [
                "structural",
                "--towers",
                str(env["towers"]),
                "--raster",
                str(tmp_path / "none"),
                "-o",
                "x",
            ]
        )
    with pytest.raises(SystemExit):
        cli.main(["danger", "--structural", "s", "--danger-source", "nope", "-o", "x"])
    risk = tmp_path / "r.json"
    risk.write_text(json.dumps({"days": ["2026-12-04"], "lines": {"A": [1.0]}}))
    with pytest.raises(SystemExit, match="-K"):
        cli.main(["emit", "--risk", str(risk), "-o", str(tmp_path)])
    with pytest.raises(SystemExit, match="RISK_LINE"):
        cli.main(
            [
                "emit",
                "--risk",
                str(risk),
                "-K",
                "1",
                "--gtopt-line",
                "A",
                "-o",
                str(tmp_path),
            ]
        )


def test_all_sources_fail(
    env: dict[str, Path], caplog: pytest.LogCaptureFixture
) -> None:
    out = env["tmp"] / "o"
    cli.main(
        [
            "structural",
            "--towers",
            str(env["towers"]),
            "--lines",
            "L1",
            "--raster",
            str(env["raster"]),
            "-o",
            str(out / "s.csv"),
        ]
    )
    with pytest.raises(SystemExit, match="no danger source"):
        cli.main(
            [
                "danger",
                "--structural",
                str(out / "s.csv"),
                "--danger-source",
                "dmc",
                "--offline",
                *_common(env),
                "-o",
                str(out / "d.json"),
            ]
        )
    assert "danger source dmc failed" in caplog.text


def test_planning_skip_warning(
    env: dict[str, Path], caplog: pytest.LogCaptureFixture
) -> None:
    pj = env["tmp"] / "p.json"
    a = fx.point_at(20, 50)
    pj.write_text(
        json.dumps(
            {
                "bus_array": [{"uid": 1, "lat": a[0], "lon": a[1]}, {"uid": 2}],
                "line_array": [{"uid": 1, "name": "x", "bus_a": 1, "bus_b": 2}],
            }
        )
    )
    with pytest.raises(SystemExit, match="no spans"):
        cli.main(
            [
                "structural",
                "--planning",
                str(pj),
                "--raster",
                str(env["raster"]),
                "-o",
                "x",
            ]
        )
    assert "line x: no route" in caplog.text


def test_series_json_round_trip() -> None:
    s = dg.DangerSeries("gwis", "fwi", [date(2026, 12, 4)], {("A", 1): [float("nan")]})
    back = cli.series_from_json(cli.series_to_json([s]))[0]
    assert back.values["A", 1][0] != back.values["A", 1][0]  # nan survives
    assert isinstance(cli.build_parser(), argparse.ArgumentParser)
