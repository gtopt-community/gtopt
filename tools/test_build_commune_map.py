# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for tools/build_commune_map.py."""

from __future__ import annotations

import csv
import importlib.util
import json
import sys
from pathlib import Path
from typing import Self

import pytest

_SPEC = importlib.util.spec_from_file_location(
    "build_commune_map", Path(__file__).with_name("build_commune_map.py")
)
assert _SPEC is not None and _SPEC.loader is not None
bcm = importlib.util.module_from_spec(_SPEC)
sys.modules["build_commune_map"] = bcm
_SPEC.loader.exec_module(bcm)

CENTRALES = [
    {"nombre": "TER SAN ISIDRO", "comuna_nombre": "Quillota", "region_nombre": "V"},
    {"nombre": "TER SAN ISIDRO II", "comuna_nombre": "Quillota", "region_nombre": "V"},
    {"nombre": "TER ATACAMA", "comuna_nombre": "Mejillones", "region_nombre": "II"},
    {
        "nombre": "PMGD TER VIÑALES",
        "comuna_nombre": "Constitución",
        "region_nombre": "VII",
    },
    {"nombre": "TER IEM", "comuna_nombre": "Mejillones", "region_nombre": "II"},
    {"nombre": "", "comuna_nombre": "X"},
]


def test_name_key() -> None:
    assert bcm.name_key("San Isidro II") == "SANISIDRO2"
    assert bcm.name_key("Viñales (ex)") == "VINALES"
    assert bcm.name_key("A-B_c") == "ABC"


def test_apply_alias() -> None:
    aliases = {"ATA": "ATACAMA", "SAN_LORENZO": "SAN LORENZO"}
    assert bcm.apply_alias("ATA-TG1A_GN", aliases) == "ATACAMA-TG1A_GN"
    assert bcm.apply_alias("ATA", aliases) == "ATACAMA"
    assert bcm.apply_alias("ATACAMA_X", aliases) == "ATACAMA_X"
    assert bcm.apply_alias("SAN_LORENZO_U1", aliases) == "SAN LORENZO_U1"


def test_match_units_longest_plant_wins() -> None:
    gens = [
        {"name": "SAN_ISIDRO_2-TG+TV_GNL_E", "fuel": "g"},
        {"name": "SAN_ISIDRO-TG+TV_GNL_E", "fuel": "g"},
        {"name": "ATA-TG1A_GN_D", "fuel": "g"},
        {"name": "IE_MEJILLONES", "fuel": "c"},
        {"name": "VINALES_BL1", "fuel": "b"},
        {"name": "TARAPACA-TG_DIE", "fuel": "d"},
        {"name": "SOLAR_1"},
    ]
    rows = bcm.match_units(gens, CENTRALES, bcm.parse_aliases(None))
    by = {r["generator"]: r for r in rows}
    assert len(rows) == 6
    assert by["SAN_ISIDRO_2-TG+TV_GNL_E"]["plant"] == "TER SAN ISIDRO II"
    assert by["SAN_ISIDRO-TG+TV_GNL_E"]["plant"] == "TER SAN ISIDRO"
    assert by["ATA-TG1A_GN_D"]["commune"] == "Mejillones"
    assert by["IE_MEJILLONES"]["plant"] == "TER IEM"
    assert by["VINALES_BL1"]["commune"] == "Constitución"
    assert by["TARAPACA-TG_DIE"]["match"] == "unmapped"
    assert by["TARAPACA-TG_DIE"]["commune"] == ""


def test_parse_aliases() -> None:
    out = bcm.parse_aliases(["FOO=TER BAR"])
    assert out["FOO"] == "TER BAR" and out["ATA"] == "ATACAMA"
    with pytest.raises(SystemExit):
        bcm.parse_aliases(["nope"])


def test_main_writes_csv(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    planning = tmp_path / "p.json"
    planning.write_text(
        json.dumps(
            {
                "system": {
                    "generator_array": [
                        {"name": "ATA-TG1A", "fuel": "g"},
                        {"name": "NOPE", "fuel": "g"},
                    ]
                }
            }
        ),
        encoding="utf-8",
    )
    cen = tmp_path / "c.json"
    cen.write_text(json.dumps(CENTRALES), encoding="utf-8")
    out = tmp_path / "o" / "map.csv"
    assert (
        bcm.main(
            ["--planning", str(planning), "--centrales", str(cen), "--out", str(out)]
        )
        == 0
    )
    rows = list(csv.DictReader(out.open(encoding="utf-8")))
    assert [r["commune"] for r in rows] == ["Mejillones", ""]
    assert "unmapped: NOPE" in capsys.readouterr().err


def test_load_centrales_download(monkeypatch: pytest.MonkeyPatch) -> None:
    class _Resp:
        def __enter__(self) -> Self:
            return self

        def __exit__(self, *exc: object) -> None:
            return None

        def read(self) -> bytes:
            return json.dumps(CENTRALES[:1]).encode()

    monkeypatch.setattr(bcm.urllib.request, "urlopen", lambda *a, **k: _Resp())
    assert bcm.load_centrales(None)[0]["nombre"] == "TER SAN ISIDRO"


def test_all_generators_maps_fuelless_units(tmp_path: Path) -> None:
    gens = [{"name": "ATA-TG1A"}, {"name": "VINALES_BL1", "fuel": "b"}]
    aliases = bcm.parse_aliases(None)
    assert [r["generator"] for r in bcm.match_units(gens, CENTRALES, aliases)] == [
        "VINALES_BL1"
    ]
    rows = bcm.match_units(gens, CENTRALES, aliases, all_generators=True)
    assert [r["commune"] for r in rows] == ["Mejillones", "Constitución"]

    planning = tmp_path / "p.json"
    planning.write_text(
        json.dumps({"system": {"generator_array": gens}}), encoding="utf-8"
    )
    cen = tmp_path / "c.json"
    cen.write_text(json.dumps(CENTRALES), encoding="utf-8")
    out = tmp_path / "map.csv"
    argv = ["--planning", str(planning), "--centrales", str(cen), "--out", str(out)]
    assert bcm.main([*argv, "--all-generators"]) == 0
    assert len(list(csv.DictReader(out.open(encoding="utf-8")))) == 2
