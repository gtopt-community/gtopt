# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Daily instructions of the Coordinador (``gtopt_daily.instructions``)."""

from __future__ import annotations

import csv
import json
import os
import re
import subprocess
from dataclasses import replace
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any

import pandas as pd
import pytest
from gtopt_shared.output_reader import read_stream_pandas

from gtopt_daily.builder import write_block_hour_map
from gtopt_daily.calendar import Layout, NewStage
from gtopt_daily.coarsen import CoarsenReport, _coarsen_pampl, make_block_map
from gtopt_daily.instructions import (
    DEFAULT_FILE,
    FILE_MARK,
    HISTORY_FILE,
    add_instructions,
    instructions_file,
    rewrite_instructions,
    volume_at_level,
)


def _layout(start: datetime, hours: int = 48) -> Layout:
    """One hourly chronological stage and one stage of two long blocks."""
    end = start + timedelta(hours=hours)
    week = NewStage(0, "week", start, end, tuple((h,) for h in range(hours)), True)
    rest = tuple(tuple(range(hours + 12 * k, hours + 12 * k + 12)) for k in range(2))
    later = NewStage(1, "later", end, end + timedelta(hours=24), rest, False)
    return Layout(start, start.date(), (week, later), 0)


def _plant(name: str, uid: int, pmax: float, factor: float) -> dict[str, list[Any]]:
    """A plant of two units, the first one out for maintenance."""
    units = [f"{name}_U1", f"{name}_U2"]
    return {
        "generator_array": [
            {"uid": uid, "name": units[0], "bus": 1, "gcost": 0.0, "pmax": 0.0},
            {
                "uid": uid + 1,
                "name": units[1],
                "bus": 1,
                "gcost": 0.0,
                "pmax": pmax,
                "initial_generation": 50.0,
            },
        ],
        "turbine_array": [
            {
                "uid": uid + k,
                "name": unit,
                "generator": unit,
                "junction_a": name,
                "junction_b": "sea",
                "production_factor": factor,
            }
            for k, unit in enumerate(units)
        ],
        "junction_array": [{"uid": uid, "name": name, "drain": name != "PANGUE"}],
        "flow_array": [{"uid": uid, "name": name, "junction": name, "discharge": 400}],
    }


def _system() -> dict[str, Any]:
    system: dict[str, Any] = {"name": "t"}
    plants = (("PANGUE", 1, 400.0, 0.8), ("ANTUCO", 3, 300.0, 1.6))
    for args in (*plants, ("ANGOSTURA", 5, 160.0, 0.43)):
        for key, items in _plant(*args).items():
            system.setdefault(key, []).extend(items)
    system["junction_array"].append({"uid": 9, "name": "sea", "drain": True})
    system["reservoir_array"] = [
        {
            "uid": 1,
            "name": "PANGUE",
            "junction": "PANGUE",
            "eini": 40.0,
            "emin": 0.0,
            "emax": 72.0,
            "spillway_cost": 0.0,
            "spillway_capacity": 5000.0,
        }
    ]
    return system


def _rows(case_dir: Path) -> dict[str, str]:
    text = (case_dir / "instrucciones_cen.pampl").read_text(encoding="utf-8")
    found = re.findall(r"^constraint (\w+)[^:]*(?:\"[^\"]*\")?:\n([^;]*);", text, re.M)
    return {name: " ".join(body.split()) for name, body in found}


ROWS = [
    "cen_pangue_caudal_min",
    "cen_pangue_subida",
    "cen_antuco_subida",
    "cen_antuco_subida_tarde",
    "cen_angostura_verano",
]
#: The instructions on reserves in force in January 2027, without reserves.
NO_RESERVE = [
    "cen_antuco_sin_cpf_csf",
    "cen_angostura_verano_reserva",
]


def test_file_option(tmp_path: Path) -> None:
    assert instructions_file("cen") == DEFAULT_FILE
    assert instructions_file("historial") == HISTORY_FILE
    assert instructions_file("none") is None
    mine = tmp_path / "mine.tampl"
    mine.write_text("module mine;\n")
    assert instructions_file(str(mine)) == mine
    with pytest.raises(ValueError, match="no such file"):
        instructions_file(str(tmp_path / "gone.tampl"))


def _written(rep: dict[str, Any] | None) -> list[str]:
    assert rep is not None
    return [row for e in rep["instructions"] for row in e["rows"]]


def _left_out(rep: dict[str, Any] | None) -> dict[str, str]:
    assert rep is not None
    return {k: v for e in rep["instructions"] for k, v in e["left_out"].items()}


def test_summer_counts_every_unit_and_the_hours(tmp_path: Path) -> None:
    system = _system()
    rep = add_instructions(
        system, _layout(datetime(2027, 1, 4)), tmp_path, DEFAULT_FILE, stages="week"
    )
    assert _written(rep) == ROWS
    left = _left_out(rep)
    assert {left[row] for row in NO_RESERVE} == {
        "ANTUCO gives no such reserve",
        "ANGOSTURA gives no such reserve",
    }
    assert left["cen_eltoro_tasa_diaria"] == "turned off"
    assert system["user_constraint_files"] == ["instrucciones_cen.pampl"]
    rows = _rows(tmp_path)
    assert rows["cen_pangue_caudal_min"] == (
        "turbine('PANGUE_U1').flow + turbine('PANGUE_U2').flow"
        " + reservoir('PANGUE').drain >= pangue_caudal_min, for(stage in {1})"
    )
    assert rows["cen_antuco_subida_tarde"] == (
        "generator('ANTUCO_U1').generation + generator('ANTUCO_U2').generation"
        " - (generator('ANTUCO_U1').generation_prev"
        " + generator('ANTUCO_U2').generation_prev) <= antuco_subida_tarde,"
        " for(stage in {1}, block in {20..22, 44..46})"
    )
    assert rows["cen_antuco_subida"].endswith("block in {1..19, 23..43, 47..48})")
    assert rows["cen_angostura_verano"].endswith("block in {10..21, 34..45})")


def test_only_what_is_in_force(tmp_path: Path) -> None:
    """25 May 2026: no summer rule, the ramp of Pangue came in November."""
    system = _system()
    for unit in system["generator_array"]:
        unit.pop("initial_generation", None)
    layout = _layout(datetime(2026, 5, 25))
    rep = add_instructions(system, layout, tmp_path, DEFAULT_FILE, stages="week")
    assert _written(rep) == [ROWS[0], *ROWS[2:4]]
    off = "not in force in the case"
    left = _left_out(rep)
    assert left[ROWS[1]] == left[ROWS[4]] == left["cen_pangue_cota_max"] == off
    assert left["cen_colbun_cota_418"] == "no plant COLBUN"
    assert _rows(tmp_path)["cen_antuco_subida"].endswith(
        "block in {2..19, 23..43, 47..48})"
    )
    text = (tmp_path / "instrucciones_cen.pampl").read_text(encoding="utf-8")
    assert "# Vigencia: desde 2024-12-01, hasta 2027-03-31; cada año del" in text
    assert "IL 2026001240 (2026-05-20)" in " ".join(text.replace("#", "").split())


@pytest.mark.parametrize("source", [DEFAULT_FILE, HISTORY_FILE])
def test_every_shipped_instruction_is_documented(tmp_path: Path, source: Path) -> None:
    rep = add_instructions(_system(), _layout(datetime(2027, 1, 4)), tmp_path, source)
    assert rep is not None
    for item in rep["instructions"]:
        assert len(item["descripcion"]) > 40
        assert re.search(
            r"nforme diario del Coordinador|Restricci.n(es)? \w+ del PCP",
            item["fuente"],
        )
        assert item["desde"] <= item["fecha"]
        assert all(len(note) > 20 for note in item["notes"].values())


def test_the_expired_ones_have_an_end(tmp_path: Path) -> None:
    rep = add_instructions(
        _system(), _layout(datetime(2027, 1, 4)), tmp_path, HISTORY_FILE
    )
    assert rep is not None and not _written(rep)
    assert all(item["hasta"] < "2026-01-01" for item in rep["instructions"])


def test_the_index_names_shipped_instructions() -> None:
    known = {
        name
        for source in (DEFAULT_FILE, HISTORY_FILE)
        for name in re.findall(r"^     id='(\w+)'", source.read_text("utf-8"), re.M)
    }
    with HISTORY_FILE.with_suffix(".csv").open(encoding="utf-8", newline="") as f:
        rows = list(csv.DictReader(f))
    assert len(rows) > 500
    for row in rows:
        assert row["central"] and row["temas"]
        assert "2020-01-05" <= row["primer_informe"] <= row["ultimo_informe"]
        assert {*row["instruccion"].split(), *row["plantilla"].split()} <= known


def test_nothing_to_limit(tmp_path: Path) -> None:
    layout = _layout(datetime(2027, 1, 4))
    empty: dict[str, Any] = {}
    rep = add_instructions(empty, layout, tmp_path, DEFAULT_FILE)
    assert not _written(rep) and set(ROWS) < set(_left_out(rep))
    assert not empty  # gtopt refuses a file without constraints
    assert add_instructions(_system(), layout, tmp_path, None) is None


def _dir(path: Path) -> Path:
    path.mkdir()
    return path


def _blocks(days: int, start: datetime = datetime(2026, 6, 1)) -> Layout:
    """Two phases, each a typical day of 8 blocks of 3 hours of *days* days."""
    stages = []
    for k in range(2):
        first = 24 * days * k
        day = tuple(
            tuple(first + 24 * d + h + i for d in range(days) for i in range(3))
            for h in range(0, 24, 3)
        )
        begin = start + timedelta(hours=first)
        end = begin + timedelta(days=days)
        stages.append(NewStage(k, "week", begin, end, day, False))
    return Layout(start, start.date(), tuple(stages), 0)


_FORMS_OF_BLOCKS = """
constraint a: {{ generacion('ANTUCO') }} >= 9, {{ horas(7, 17) }};
constraint b "[MW/h]: a <= b": {{ generacion('ANTUCO') }} - ({{ generacion_previa('ANTUCO') }}) <= 82, {{ horas(0, 19, previa='ANTUCO') }};
constraint c: {{ caudal_diario('PANGUE') }} >= 24 * 65, {{ dias() }};
constraint d: {{ volumen('PANGUE') }} <= 60, {{ dias('domingo') }};
constraint e: {{ generacion('ANTUCO') }} <= 5, {{ horas(8, 10) }};
constraint f: {{ caudal_diario('PANGUE') }} <= 99, {{ dias('domingo') }};
constraint g: {{ volumen('PANGUE') }} >= 1, {{ horas(sobre=('PANGUE', 502)) }};
"""


def test_limits_of_load_blocks(tmp_path: Path) -> None:
    """Whole blocks, no ramps, the mean of 7 days, the first phase."""
    source = _own(tmp_path / "mine.tampl", _FORMS_OF_BLOCKS)
    rep = add_instructions(_system(), _blocks(7), tmp_path, source)
    text = (tmp_path / "mine.pampl").read_text()
    rows = {
        m[1]: " ".join(m[0].split())
        for m in re.finditer(r"^constraint (\w+)[^;]*;", text, re.M)
    }
    assert list(rows) == ["a", "c", "d", "g"]
    assert rows["a"].endswith(">= 9, for(stage in {1..2}, block in {4..5, 12..13});")
    assert "sum{b in stage} dur[b]" in rows["c"]
    assert rows["c"].endswith(
        ">= 7 * (24 * 65), for(stage in {1..2}, block in {8, 16});"
    )
    assert rows["d"].endswith("<= 60, for(stage in {1..2}, block in {8, 16});")
    assert rows["g"].endswith("for(stage in {1}, block in {1..8});")
    assert set(_left_out(rep)) == {"b", "e", "f"}
    assert rep is not None
    assert rep["instructions"][0]["forms"] == {
        **{k: {"bloques": "approximate"} for k in "acdg"},
        **{k: {"bloques": "not applied"} for k in "bef"},
    }


def test_limits_of_a_typical_day(tmp_path: Path) -> None:
    """The blocks are in order: 82 MW/h over 3 h, not from the last to the first."""
    plain = _blocks(7)
    stages = tuple(
        replace(st, chronological=True, period_hours=24.0) for st in plain.stages
    )
    layout = replace(plain, stages=stages)
    source = _own(tmp_path / "mine.tampl", _FORMS_OF_BLOCKS)
    rep = add_instructions(_system(), layout, tmp_path, source)
    assert _written(rep) == ["a", "b", "c", "d", "g"]
    text = (tmp_path / "mine.pampl").read_text()
    assert "<= 3 * (82), for(stage in {1..2}, block in {2..6, 10..14});" in text
    assert rep is not None
    assert rep["instructions"][0]["forms"]["b"] == {"tipica": "approximate"}


def test_hours_and_load_blocks_in_one_file(tmp_path: Path) -> None:
    system = _system()
    source = _own(tmp_path / "mine.tampl", _FORMS_OF_BLOCKS)
    rep = add_instructions(system, _layout(datetime(2026, 6, 6)), tmp_path, source)
    # 48 hours and two blocks of 12 hours: the daily mean twice
    assert _written(rep) == ["a", "b", "c", "c_1d", "d", "e", "f", "g"]
    with pytest.raises(ValueError, match="instructions-stages"):
        add_instructions(system, _blocks(1), tmp_path, source, stages="month")


def test_a_limit_for_each_kind_of_stage(tmp_path: Path) -> None:
    flow = "constraint {}: {{{{ caudal('PANGUE') }}}} >= {}, {{{{ {} }}}};"
    source = _own(
        tmp_path / "mine.tampl",
        flow.format("a", 40, "horas(etapas='cronologica')")
        + "\n"
        + flow.format("b", 30, "horas(etapas='bloques')")
        + "\n"
        + flow.format("c", 20, "dias(etapas='bloques')"),
    )
    add_instructions(_system(), _layout(datetime(2026, 6, 6)), tmp_path, source)
    text = (tmp_path / "mine.pampl").read_text()
    assert re.findall(r"^constraint (\w)[^;]*in (\{.*\})\);", text, re.M) == [
        ("a", "{1..48}"),
        ("b", "{49..50}"),
        ("c", "{50}"),
    ]
    _own(source, flow.format("a", 40, "horas(etapas='uc')"))
    with pytest.raises(ValueError, match="is not one of"):
        add_instructions(_system(), _blocks(1), _dir(tmp_path / "x"), source)


def test_only_while_a_plant_is_available(tmp_path: Path) -> None:
    """Without power in ANTUCO in the second stage, the row stays in the first."""
    limit = "constraint a: {{ caudal('PANGUE') }} >= 40, "
    source = _own(tmp_path / "mine.tampl", limit + "{{ horas(disponible='ANTUCO') }};")
    system = _system()
    first = _dir(tmp_path / "first")
    units = [g for g in system["generator_array"] if "ANTUCO" in g["name"]]
    for unit in units:
        unit["pmax"] = "pmax"
    _dir(first / "Generator")
    pd.DataFrame(
        [
            {"uid": g["uid"], "block": b, "value": 100.0 * (b <= 8)}
            for g in units
            for b in range(1, 17)
        ]
    ).to_parquet(first / "Generator" / "pmax.parquet")
    add_instructions(system, _blocks(7), first, source)
    text = (first / "mine.pampl").read_text()
    assert text.count("for(stage in {1}, block in {1..8});") == 1
    system.pop("user_constraint_files")
    for unit in units:
        unit["pmax"] = 0.0
    rep = add_instructions(system, _blocks(7), _dir(tmp_path / "out"), source)
    assert _left_out(rep) == {"a": "no block of the case has it"}
    system.pop("user_constraint_files", None)
    for unit in units:
        unit["pmax"] = [0.0, 5.0]
    rep = add_instructions(system, _blocks(7), _dir(tmp_path / "some"), source)
    assert _written(rep) == ["a"]


def test_the_block_version_writes_them_again(tmp_path: Path) -> None:
    """The blocks and the dates come from the block-hour map of the case."""
    layout = _blocks(7)
    source = _own(tmp_path / "mine.tampl", _FORMS_OF_BLOCKS)
    system = _system()
    add_instructions(system, layout, tmp_path, source)
    before = (tmp_path / "mine.pampl").read_text()
    sim = {
        "block_array": [{"uid": k} for k in range(1, 17)],
        "stage_array": [
            {"uid": k + 1, "first_block": 8 * k, "count_block": 8} for k in range(2)
        ],
        "phase_array": [{"first_stage": k, "count_stage": 1} for k in range(2)],
    }
    write_block_hour_map(layout, tmp_path / "map.parquet")
    hour_map = pd.read_parquet(tmp_path / "map.parquet")
    file = tmp_path / "mine.pampl"
    rewrite_instructions(system, sim, hour_map, file)
    assert file.read_text() == before
    assert system["user_constraint_files"] == ["mine.pampl"]
    _own(source, _CAP, hasta="2026-02-01")
    rewrite_instructions(system, sim, hour_map, file)
    assert system["user_constraint_files"] == []


def _own(path: Path, body: str, **fields: Any) -> Path:
    """A file with one instruction."""
    given = {
        "id": "x",
        "descripcion": "d",
        "fuente": "f",
        "fecha": "2026-01-01",
        "desde": "2026-01-01",
        **fields,
    }
    args = ", ".join(f"{k}={v!r}" for k, v in given.items())
    path.write_text(
        f"module mine;\n{{% call instruccion({args}) %}}\n{body}\n{{% endcall %}}\n"
    )
    return path


_CAP = "constraint a: {{ generacion('ANTUCO') }} <= 9, {{ horas() }};"


def _domain(tmp_path: Path, start: datetime, **fields: Any) -> str:
    """The domain of the row, or the reason why it is not written."""
    out = tmp_path / f"case{len(list(tmp_path.iterdir()))}"
    out.mkdir()
    source = _own(out / "mine.tampl", _CAP, **fields)
    rep = add_instructions(_system(), _layout(start), out, source, stages="week")
    if left := _left_out(rep):
        return left["a"]
    return re.findall(r"for\((.*)\)", (out / "mine.pampl").read_text())[0]


def test_days_in_force(tmp_path: Path) -> None:
    start = datetime(2026, 3, 31)
    assert _domain(tmp_path, start) == "stage in {1}"
    assert _domain(tmp_path, start, desde="2026-04-01") == (
        "stage in {1}, block in {25..48}"
    )
    assert _domain(tmp_path, start, hasta="2026-03-31") == (
        "stage in {1}, block in {1..24}"
    )
    assert _domain(tmp_path, start, temporada="12-01..03-31") == (
        "stage in {1}, block in {1..24}"
    )
    assert _domain(tmp_path, start, temporada="04-01..09-30") == (
        "stage in {1}, block in {25..48}"
    )
    assert _domain(tmp_path, start, activa=False) == "turned off"
    assert _domain(tmp_path, start, hasta="2026-02-01") == "not in force in the case"


@pytest.mark.parametrize(
    ("fields", "match"),
    [
        ({"descripcion": " "}, "descripcion is empty"),
        ({"fuente": ""}, "fuente is empty"),
        ({"fecha": "ayer"}, "fecha must be a date"),
        ({"hasta": "2025-01-01"}, "hasta is before desde"),
        ({"temporada": "verano"}, "temporada must be"),
        ({"bloques": "quizás"}, "bloques must start with"),
        ({"temporada": "12-01..02-31"}, "temporada must be a date"),
    ],
)
def test_bad_fields(tmp_path: Path, fields: dict[str, Any], match: str) -> None:
    source = _own(tmp_path / "mine.tampl", _CAP, **fields)
    with pytest.raises(ValueError, match=match):
        add_instructions(_system(), _layout(datetime(2026, 5, 25)), tmp_path, source)


def test_bad_files(tmp_path: Path) -> None:
    layout = _layout(datetime(2026, 5, 25))
    mine = _own(tmp_path / "mine.tampl", _CAP)
    system = _system()
    add_instructions(system, layout, tmp_path, mine)
    with pytest.raises(ValueError, match="already has a file"):
        add_instructions(system, layout, tmp_path, mine)
    cases = {
        "constraint a: {{ potencia('ANTUCO') }} <= 1, {{ horas() }};": "potencia",
        "constraint a: {{ caudal('ANTUCO') }} <= 1;": "has no horas",
        "param x = {{ caudal('NADA') }};": "not in a constraint",
        "param x = {{ volumen_a_cota('PANGUE', 600) }};": "outside of 501",
        "param x = {{ volumen_a_cota('NADA', 6) }};": "no elevation-volume",
        "constraint a: {{ reserva('PANGUE', 'CFP') }} <= 0;": "unknown service",
        "constraint a: {{ caudal('PANGUE') }} <= 1, {{ dias('hoy') }};": "not a day",
    }
    for body, match in cases.items():
        with pytest.raises(ValueError, match=match):
            add_instructions(_system(), layout, tmp_path, _own(mine, body))
    text = _own(mine, _CAP).read_text()
    mine.write_text(text + text.split("\n", 1)[1])
    with pytest.raises(ValueError, match="used twice"):
        add_instructions(_system(), layout, tmp_path, mine)
    mine.write_text("constraint a: 1 <= 2;\n")
    with pytest.raises(ValueError, match="outside of an"):
        add_instructions(_system(), layout, tmp_path, mine)


def _text(tmp_path: Path, system: dict[str, Any], body: str) -> str:
    """The rows of an own file with this body, on two days by hour."""
    source = _own(tmp_path / "mine.tampl", body)
    add_instructions(system, _layout(datetime(2026, 5, 25)), tmp_path, source)
    written = tmp_path / "mine.pampl"
    text = written.read_text(encoding="utf-8")
    written.unlink()
    return text


def test_names_of_other_operators(tmp_path: Path) -> None:
    """State of the units, sum of the reserve, useful volume, gates."""
    system = _system()
    _reserves(system)
    system["commitment_array"] = [
        {"uid": 1, "name": "uc1", "generator": "ANTUCO_U1"},
        {"uid": 2, "name": "uc2", "generator": "ANTUCO_U2"},
    ]
    lakes = system.setdefault("reservoir_array", [])
    lakes += [
        {"uid": 90, "name": "GATED", "junction": "GATED", "emin": 2.0, "emax": 12.0},
        {"uid": 91, "name": "TABLE", "junction": "TABLE", "emin": "t", "emax": 1.0},
        {"uid": 92, "name": "OPEN", "junction": "OPEN"},
    ]
    system["waterway_array"] = [
        {"uid": 9, "name": "gate", "junction_a": "GATED", "junction_b": "sea"}
    ]
    system["generator_array"] += [
        {"uid": 70 + k, "name": n, "bus": 1} for k, n in enumerate(("CHX-H1", "CHX-H2"))
    ]
    rows = {
        "estado('ANTUCO')": "commitment('uc1').status + commitment('uc2').status",
        "partida('ANTUCO_U2')": "commitment('uc2').startup",
        "generacion('CHX')": "generator('CHX-H1').generation + "
        "generator('CHX-H2').generation",
        "caudal('GATED')": "waterway('gate').flow + reservoir('GATED').drain",
        "caudal_previo('GATED')": "waterway('gate').flow_prev",
        "volumen_previo('GATED')": "reservoir('GATED').volume_prev",
        "reserva('ANGOSTURA', 'CPF', sentido='bajada')": "('ang1_cpf').dn",
        "reserva_sistema('CTF')": "reserve_provision('ant_ctf').up",
        "demanda()": "sum(demand(all).load)",
    }
    for name, text in rows.items():
        body = f"constraint a: {{{{ {name} }}}} <= 1, {{{{ horas() }}}};"
        assert text in _text(tmp_path, _copy(system), body), name
    body = "constraint a: {{ volumen('GATED') }} >= {{ volumen_util('GATED', 15) }}, "
    assert ">= 3.5," in _text(tmp_path, _copy(system), body + "{{ horas() }};")
    body = "constraint a: {{ energia_diaria('CHX') }} <= 9, {{ dias() }};"
    assert "sum{b in day} dur[b] * generator('CHX-H1')" in _text(
        tmp_path, _copy(system), body
    )
    for name, reason in {
        "estado('CHX')": "CHX-H1 has no commitment",
        "estado('NADA')": "no plant NADA",
        "energia_diaria('NADA')": "no plant NADA",
        "caudal_previo('NADA')": "no plant NADA",
        "volumen_previo('NADA')": "no reservoir NADA",
        "volumen_util('NADA', 1)": "no reservoir NADA",
        "volumen_util('TABLE', 1)": "emin is not one number",
        "volumen_util('OPEN', 1)": "emax is not one number",
        "reserva_sistema('R5M')": "no such reserve",
    }.items():
        body = f"constraint a: {{{{ {name} }}}} <= 1, {{{{ horas() }}}};"
        assert reason in _text(tmp_path, _copy(system), body), name


def _copy(system: dict[str, Any]) -> dict[str, Any]:
    copy: dict[str, Any] = json.loads(json.dumps(system))
    return copy


def test_days_of_the_week_and_the_first_hour(tmp_path: Path) -> None:
    """25 May 2026 is a Monday."""
    body = "constraint a: {{ caudal('ANTUCO') }} <= 1, {{ horas(6, 8, dia='martes') }};"
    assert "block in {31..32}" in _text(tmp_path, _system(), body)
    body = (
        "constraint a: {{ caudal('ANTUCO') }} - ({{ caudal_previo('ANTUCO') }}) <= 1, "
        "{{ horas(primera=False) }};"
    )
    text = _text(tmp_path, _system(), body)
    assert "{2..48}" in text and "{1..48}" not in text
    for call, match in {
        "horas(dia='hoy')": "not a day of the week",
        "horas()": "sentido 'arriba'",
    }.items():
        way = ", sentido='arriba'" if match.startswith("sentido") else ""
        body = f"constraint a: {{{{ reserva('ANTUCO'{way}) }}}} <= 1, {{{{ {call} }}}};"
        with pytest.raises(ValueError, match=match):
            _text(tmp_path, _system(), body)


def test_volume_at_level() -> None:
    assert volume_at_level("PANGUE", 509.5) == pytest.approx(69.518)
    assert volume_at_level("CANUTILLAR", 235.0) == pytest.approx(681.475)
    assert volume_at_level("CANUTILLAR", 243.0) == pytest.approx(1065.379, abs=1e-3)


def _reserves(system: dict[str, Any]) -> None:
    system["reserve_provision_array"] = [
        {
            "uid": 1,
            "name": "ang1_cpf",
            "generator": 6,
            "reserve_zones": ["CPF_LW", "CPF_RS"],
            "urmax": 10.0,
            "drmax": 10.0,
        },
        {
            "uid": 2,
            "name": "ang2_csf",
            "generator": "ANGOSTURA_U1",
            "reserve_zones": ["CSF_UpMinProvision"],
            "urmax": 10.0,
        },
        {
            "uid": 3,
            "name": "ant_ctf",
            "generator": "ANTUCO_U1",
            "reserve_zones": ["CTF_LW"],
            "urmax": 10.0,
        },
    ]


def test_reserves(tmp_path: Path) -> None:
    system = _system()
    _reserves(system)
    rep = add_instructions(
        system, _layout(datetime(2027, 1, 4)), tmp_path, DEFAULT_FILE, stages="week"
    )
    assert _rows(tmp_path)["cen_angostura_verano_reserva"] == (
        "reserve_provision('ang1_cpf').up + reserve_provision('ang1_cpf').dn"
        " + reserve_provision('ang2_csf').up <= 0,"
        " for(stage in {1}, block in {10..21, 34..45})"
    )
    assert _left_out(rep)["cen_antuco_sin_cpf_csf"].endswith("no such reserve")


@pytest.mark.parametrize(
    ("eini", "below", "over"),
    [(800.0, "", "COLBUN starts the week below 420.5 m"), (900.0, "above", "")],
)
def test_level_at_the_start(tmp_path: Path, eini: float, below: str, over: str) -> None:
    system = _system()
    system["reservoir_array"].append({"uid": 2, "name": "COLBUN", "eini": eini})
    for name, side, m in (("b", "bajo", 418), ("s", "sobre", 420.5)):
        body = (
            "constraint a: {{ volumen('COLBUN') }} >= {{ volumen_a_cota('COLBUN', "
            f"{m}) }}}}, {{{{ horas({side}=('COLBUN', {m})) }}}};"
        )
        out = tmp_path / name
        out.mkdir()
        rep = add_instructions(
            json.loads(json.dumps(system)),
            _layout(datetime(2026, 3, 30)),
            out,
            _own(out / "mine.tampl", body),
            stages="week",
        )
        reason = _left_out(rep).get("a", "")
        assert (
            (below in reason and bool(below) == bool(reason))
            if side == "bajo"
            else (reason == over)
        )


def test_whole_days(tmp_path: Path) -> None:
    body = (
        "constraint a: {{ caudal_diario('PANGUE') }} >= 24 * 65, {{ dias() }};\n"
        "constraint b: {{ caudal_diario('PANGUE') }} >= 1, {{ dias('domingo') }};"
    )
    source = _own(tmp_path / "mine.tampl", body)
    # Saturday 6 and Sunday 7 June 2026, and ten hours of Monday
    add_instructions(
        _system(), _layout(datetime(2026, 6, 6), 58), tmp_path, source, stages="week"
    )
    text = (tmp_path / "mine.pampl").read_text()
    assert "sum{b in day} dur[b] * reservoir('PANGUE').drain >= 24 * 65" in text
    assert re.findall(r"block in (\{[^}]*\})", text) == ["{24, 48}", "{48}"]


def test_block_version_keeps_whole_blocks() -> None:
    """Blocks of 0-6, 6-12, 12-18, 18-24 h against limits by hour."""
    sim = {
        "block_array": [{"uid": h + 1, "duration": 1.0} for h in range(24)],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 24, "chronological": True}
        ],
        "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1}],
    }
    bm = make_block_map(sim, [0, 6, 12, 18], "typical_day", list(range(24)))
    rep = CoarsenReport(breaks=[0, 6, 12, 18])
    flow = "turbine('P').flow"
    text = (
        f"{FILE_MARK}\nmodule m;\n"
        f"constraint all: {flow} >= 4, for(stage in {{1}});\n"
        f"constraint cut: {flow} <= 5, for(stage in {{1}}, block in {{8..18}});\n"
        f"constraint gone: {flow} <= 5, for(stage in {{1}}, block in {{8..10}});\n"
        f"constraint day: sum{{b in day}} dur[b] * {flow} >= 9, "
        "for(stage in {1}, block in {24});\n"
    )
    out = _coarsen_pampl(text, bm, rep)
    assert rep.hour_rows_cut == ["cut"] and rep.hour_rows_off == ["gone", "day"]
    assert f"\nconstraint cut: {flow} <= 5, for(stage in {{1}}, block in {{3}});" in out
    assert "inactive constraint gone" in out and "inactive constraint day" in out
    with pytest.raises(ValueError, match="cuts a week block"):
        _coarsen_pampl(text.split("\n", 1)[1], bm, rep)


def _solve(tmp_path: Path, system: dict[str, Any]) -> None:
    """Two hourly days and a later stage, with a demand that jumps at 9:00."""
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("needs GTOPT_BIN")
    system |= {
        "bus_array": [{"uid": 1, "name": "b"}],
        "demand_array": [
            {
                "uid": 1,
                "name": "d",
                "bus": 1,
                "lmax": [([10.0] * 9 + [700.0] * 15) * 2, [10.0, 10.0]],
            }
        ],
    }
    system["generator_array"].append(
        {"uid": 20, "name": "gas", "bus": 1, "gcost": 90.0, "pmax": 900.0}
    )
    case = {
        "options": {
            "input_directory": ".",
            "input_format": "parquet",
            "output_format": "csv",
            "output_compression": "uncompressed",
            "output_directory": "out",
            "model_options": {"use_single_bus": True, "demand_fail_cost": 1000.0},
        },
        "simulation": {
            "block_array": [
                {"uid": b + 1, "duration": 1.0 if b < 48 else 12.0} for b in range(50)
            ],
            "stage_array": [
                {
                    "uid": 1,
                    "first_block": 0,
                    "count_block": 48,
                    "chronological": True,
                    "month": "january",
                },
                {"uid": 2, "first_block": 48, "count_block": 2, "month": "january"},
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": system,
    }
    (tmp_path / "t.json").write_text(json.dumps(case))
    res = subprocess.run(
        [exe, "t.json"], cwd=tmp_path, capture_output=True, text=True, check=False
    )
    assert res.returncode == 0, res.stdout[-2000:] + res.stderr[-2000:]


def _solution(tmp_path: Path, name: str, uid: int) -> pd.Series:
    """The 48 hourly values of one element."""
    sol = read_stream_pandas(tmp_path / "out", name)
    assert sol is not None, name
    rows = sol[(sol["stage"] == 1) & (sol["uid"] == uid)].set_index("block")["value"]
    return rows.reindex(range(1, 49), fill_value=0.0)


#: One day of Pangue with every form of limit.
_FORMS = """
constraint top: {{ volumen('PANGUE') }} <= {{ volumen_a_cota('PANGUE', 505) }}, {{ horas() }};
constraint low: {{ caudal('PANGUE') }} <= 50, {{ horas(7, 17) }};
constraint day: {{ caudal_diario('PANGUE') }} >= 24 * 300, {{ dias() }};
constraint res: {{ reserva('ANGOSTURA', 'CPF') }} <= 0, {{ horas(9, 21) }};
"""


@pytest.mark.integration
def test_gtopt_solves_every_form(tmp_path: Path) -> None:
    """Volume, daily mean, flow by hour and reserve hold in the solution."""
    system = _system()
    system["flow_array"][0]["discharge"] = 300.0
    _reserves(system)
    system["reserve_zone_array"] = [
        {"uid": k, "name": z, "urreq": 2.0, "urcost": 500.0}
        for k, z in enumerate(("CPF_LW", "CPF_RS", "CSF_UpMinProvision", "CTF_LW"), 1)
    ]
    source = _own(tmp_path / "mine.tampl", _FORMS)
    rep = add_instructions(
        system, _layout(datetime(2026, 5, 25)), tmp_path, source, stages="week"
    )
    assert _written(rep) == ["top", "low", "day", "res"]
    _solve(tmp_path, system)
    volume = _solution(tmp_path, "Reservoir/energy_sol", 1)
    # a limit only: how full the lake gets is free (it depends on the solver)
    assert volume.max() <= volume_at_level("PANGUE", 505) + 1e-4
    flow = sum(_solution(tmp_path, "Turbine/flow_sol", u) for u in (1, 2))
    flow = flow + _solution(tmp_path, "Reservoir/drain_sol", 1)
    hour = pd.Series(range(48), index=flow.index) % 24
    assert flow[hour.between(7, 16)].max() <= 50.0 + 1e-6
    assert flow.groupby(pd.Series(range(48), index=flow.index) // 24).mean().min() >= (
        300.0 - 1e-6
    )
    up = _solution(tmp_path, "ReserveProvision/uprovision_sol", 1)
    assert up[hour.between(9, 20)].max() <= 1e-9 < up[hour < 9].min()


@pytest.mark.integration
def test_gtopt_keeps_the_rules(tmp_path: Path) -> None:
    """Free water and a demand that jumps: the plants climb at their limits."""
    start = datetime(2027, 1, 4)
    system = _system()
    add_instructions(system, _layout(start), tmp_path, DEFAULT_FILE, stages="week")
    _solve(tmp_path, system)
    sol = read_stream_pandas(tmp_path / "out", "Generator/generation_sol")
    assert sol is not None
    power = sol[sol["stage"] == 1].pivot_table(
        index="block", columns="uid", values="value", fill_value=0.0
    )
    power = power.reindex(index=range(1, 49), columns=range(1, 7), fill_value=0.0)
    hour = pd.Series(range(48), index=range(1, 49)) % 24
    late = hour.between(19, 21)
    room = {
        1: pd.Series(50.0, index=hour.index),
        3: late.map({True: 110.0, False: 82.0}),
        5: hour.between(9, 20).map({True: 0.0, False: 1000.0}),
    }
    for unit, limit in room.items():
        climb = (power[unit] + power[unit + 1]).diff().iloc[1:]
        assert (climb <= limit.iloc[1:] + 1e-6).all(), unit
        if unit != 5:
            assert (climb >= limit.iloc[1:] - 1e-6).any(), unit


_FROM_PCP = """param top >= 0, default 1;
constraint cen_starts "starts":
  {{ fila_pcp('Starts', 'startup') }} <= top, {{ horas(20, 15) }};
constraint cen_other "a row that the PCP does not have":
  {{ fila_pcp('Other') }} <= 0, {{ horas() }};
"""


def _pcp_rows(folder: Path) -> dict[str, Any]:
    (folder / "uc_x.pampl").write_text(
        "module x;\n# as in PLEXOS\nconstraint Lines:\n"
        '  line("A->B").flow - 0.5 * line("C->D").flow <= 9, for(stage in 1..1);\n'
        "inactive constraint Other:\n  line('A->B').flow <= 9;\n",
        encoding="utf-8",
    )
    system = _system()
    row = "commitment('u1').startup + commitment('u1').shutdown <= 2"
    system["user_constraint_array"] = [
        {"uid": 1, "name": "Starts", "expression": row, "daily_sum": True},
        {"uid": 2, "name": "Free", "expression": row, "active": False},
    ]
    system["user_constraint_files"] = ["uc_x.pampl"]
    return system


def _again(system: dict[str, Any], file: Path) -> None:
    """The case as it was before *file*, but for the replaced rows."""
    file.unlink()
    system["user_constraint_files"].remove(file.name)


def test_an_instruction_replaces_a_row_of_the_pcp(tmp_path: Path) -> None:
    source = _own(tmp_path / "mine.tampl", _FROM_PCP)
    system, start = _pcp_rows(tmp_path), datetime(2026, 6, 1)
    for _ in range(2):  # the block version writes them again
        rep = add_instructions(system, _layout(start), tmp_path, source)
        assert rep is not None
        (entry,) = rep["instructions"]
        assert entry["rows"] == ["cen_starts"] and entry["replaces"] == ["Starts"]
        assert "no row Other in force" in entry["left_out"]["cen_other"]
        row = system["user_constraint_array"][0]
        assert row["active"] is False
        assert row["description"].count("replaced by the instruction") == 1
        text = (tmp_path / "mine.pampl").read_text(encoding="utf-8")
        assert "commitment('u1').startup <= top" in text and "shutdown" not in text
        _again(system, tmp_path / "mine.pampl")


def test_a_row_of_a_file_is_replaced(tmp_path: Path) -> None:
    body = "constraint cen_lines \"lines\":\n  {{ fila_pcp('Lines') }} <= 5, {{ horas() }};"
    source = _own(tmp_path / "mine.tampl", body)
    system = _pcp_rows(tmp_path)
    for _ in range(2):
        add_instructions(system, _layout(datetime(2026, 6, 1)), tmp_path, source)
        rows = (tmp_path / "uc_x.pampl").read_text(encoding="utf-8")
        assert rows.count("\ninactive constraint Lines:") == 1
        assert rows.count("# replaced by the instruction") == 1
        text = (tmp_path / "mine.pampl").read_text(encoding="utf-8")
        assert 'line("A->B").flow - 0.5 * line("C->D").flow <= 5' in text
        _again(system, tmp_path / "mine.pampl")


def test_a_part_of_the_week_keeps_the_row_of_the_pcp(tmp_path: Path) -> None:
    source = _own(tmp_path / "mine.tampl", _FROM_PCP, hasta="2026-06-01")
    system = _pcp_rows(tmp_path)
    rep = add_instructions(system, _layout(datetime(2026, 6, 1)), tmp_path, source)
    assert rep is not None
    assert rep["instructions"][0]["rows"] and not rep["instructions"][0]["replaces"]
    assert "active" not in system["user_constraint_array"][0]


def test_a_row_of_the_pcp_holds_in_its_week(tmp_path: Path) -> None:
    source = _own(
        tmp_path / "mine.tampl", _FROM_PCP.replace("horas(20, 15)", "horas()")
    )
    add_instructions(_pcp_rows(tmp_path), _blocks(7), tmp_path, source)
    text = (tmp_path / "mine.pampl").read_text(encoding="utf-8")
    assert "for(stage in {1}, block in {1..8})" in text


def test_a_row_without_the_attribute(tmp_path: Path) -> None:
    body = _FROM_PCP.replace("'startup'", "'status'")
    source = _own(tmp_path / "mine.tampl", body)
    rep = add_instructions(
        _pcp_rows(tmp_path), _layout(datetime(2026, 6, 1)), tmp_path, source
    )
    assert rep is not None
    assert "has no status" in rep["instructions"][0]["left_out"]["cen_starts"]


@pytest.mark.parametrize("both", [True, False])
def test_a_group_of_lines_is_replaced(tmp_path: Path, both: bool) -> None:
    """The two rows of PLEXOS are the two limits of one flowgate."""
    body = (
        "constraint cen_up \"up\":\n  {{ fila_pcp('G_pos') }} <= 5, {{ horas() }};\n"
        "constraint cen_down \"down\":\n  {{ fila_pcp('G_neg') }} <= 5, {{ horas() }};"
    )
    if not both:
        body = body.partition("constraint cen_down")[0]
    source = _own(tmp_path / "mine.tampl", body)
    system = _system()
    group = {"uid": 1, "name": "G", "lines": ["A->B", "C->D"], "coefficients": [1, -2]}
    system["flowgate_array"] = [{**group, "min_flow": -9, "max_flow": 9}]
    for _ in range(2):
        add_instructions(system, _layout(datetime(2026, 6, 1)), tmp_path, source)
        text = (tmp_path / "mine.pampl").read_text(encoding="utf-8")
        assert "1 * line('A->B').flow - 2 * line('C->D').flow <= 5" in text
        if both:
            assert "-1 * line('A->B').flow + 2 * line('C->D').flow <= 5" in text
        assert system["flowgate_array"][0].get("active", True) is not both
        _again(system, tmp_path / "mine.pampl")


def test_a_group_of_lines_that_is_off(tmp_path: Path) -> None:
    body = "constraint cen_up \"up\":\n  {{ fila_pcp('G') }} <= 5, {{ horas() }};"
    source = _own(tmp_path / "mine.tampl", body)
    system = _system()
    system["flowgate_array"] = [
        {"uid": 1, "name": "G", "lines": ["A->B"], "max_flow": 9, "active": False}
    ]
    rep = add_instructions(system, _layout(datetime(2026, 6, 1)), tmp_path, source)
    assert rep is not None
    assert "no row G in force" in rep["instructions"][0]["left_out"]["cen_up"]


VAR_BODY = """
param top >= 0, default 25;

var limited binary;
constraint first "Power [MW]":
  {{ generacion('PILMAIQUEN') }} - 100 * limited <= top, {{ horas_uc() }};
constraint second "Power [MW]":
  {{ generacion('RAPEL') }} + 100 * limited <= 100 + top, {{ horas_uc(8, 20) }};
"""


def _with_commitments(system: dict[str, Any], **fields: Any) -> dict[str, Any]:
    name = system["generator_array"][0]["name"]
    unit = {"uid": 1, "name": "uc", "generator": name, "pmin": 12.5, **fields}
    return {**_copy(system), "commitment_array": [unit]}


def _one_plant() -> dict[str, Any]:
    """Two plants of one unit."""
    units = [
        {"uid": k, "name": name, "bus": 1, "gcost": 0.0, "pmax": 100.0}
        for k, name in enumerate(("PILMAIQUEN", "RAPEL"), start=1)
    ]
    return {"name": "t", "generator_array": units}


def test_binary_variables_only_with_commitments(tmp_path: Path) -> None:
    """All the rows of a variable are written, or none of them."""
    system = _one_plant()
    text = _text(tmp_path, _with_commitments(system), VAR_BODY)
    assert "var limited binary;" in text
    assert len(re.findall(r"^constraint", text, re.M)) == 2
    text = _text(tmp_path, _copy(system), VAR_BODY)
    assert not re.search(r"^(var|constraint)", text, re.M)
    assert "the case has no unit commitments" in text
    text = _text(tmp_path, _with_commitments(system), VAR_BODY.replace("RAPEL", "NONE"))
    assert not re.search(r"^(var|constraint)", text, re.M)
    assert "limited: not written (no plant NONE)" in text


@pytest.mark.parametrize(
    ("old", "new", "match"),
    [
        ("horas_uc()", "horas()", "use horas_uc"),
        ("var limited", "var other binary;\nvar limited", "in no constraint"),
    ],
)
def test_bad_variables(tmp_path: Path, old: str, new: str, match: str) -> None:
    with pytest.raises(ValueError, match=match):
        _text(tmp_path, _with_commitments(_one_plant()), VAR_BODY.replace(old, new))


def _row(tmp_path: Path, system: dict[str, Any], term: str, domain: str) -> str:
    body = f'constraint c "x":\n  {{{{ {term} }}}} <= 5, {{{{ {domain} }}}};'
    return _text(tmp_path, _copy(system), body)


def test_demands_lines_and_smallest_power(tmp_path: Path) -> None:
    system = _one_plant()
    system["demand_array"] = [{"uid": 1, "name": "HAE", "bus": 1}]
    system["line_array"] = [{"uid": 1, "name": "L1"}]
    system["flowgate_array"] = [{"uid": 1, "name": "SER", "lines": ["L1"]}]
    for term, good in (
        ("consumo('HAE')", "demand('HAE').load <="),
        ("consumo_previo('HAE')", "demand('HAE').load_prev <="),
        ("intercambio('L1')", "line('L1').flow <="),
        ("intercambio('SER')", "flowgate('SER').flow <="),
        ("consumo('X')", "no demand X"),
        ("intercambio('X')", "no line or flowgate X"),
        ("potencia_minima('RAPEL')", "RAPEL has no commitment"),
    ):
        assert good in _row(tmp_path, system, term, "horas()")
    term = "potencia_minima('" + system["generator_array"][0]["name"] + "')"
    assert "12.5 <= 5" in _row(tmp_path, _with_commitments(system), term, "horas()")
    table = _with_commitments(system, pmin=[[1.0, 2.0]])
    assert "changes in time" in _row(tmp_path, table, term, "horas()")


def test_units_with_a_reserve(tmp_path: Path) -> None:
    system = _one_plant()
    first, second = (g["name"] for g in system["generator_array"])
    system["reserve_provision_array"] = [
        {"uid": 1, "name": "p", "generator": first, "reserve_zones": ["AGC_1"]}
    ]
    body = """{% for u in unidades_con_reserva('AGC') %}
constraint c{{ loop.index }} "x":
  {{ generacion(u) }} <= 5, {{ horas() }};
{% endfor %}"""
    text = _text(tmp_path, _copy(system), body)
    assert first in text and second not in text
    body = "{% for u in unidades('" + second + "') %}# {{ u }}\n{% endfor %}"
    row = 'constraint c "x":\n  {{ generacion(\'' + first + "') }} <= 5, {{ horas() }};"
    assert f"# {second}" in _text(tmp_path, _copy(system), body + row)
    with pytest.raises(ValueError, match="unknown service"):
        _text(tmp_path, _copy(system), "{{ unidades_con_reserva('XYZ') }}")


def test_fuel_of_an_hour_and_of_a_day(tmp_path: Path) -> None:
    system = _one_plant()
    system["fuel_array"] = [{"uid": 7, "name": "GAS"}, {"uid": 8, "name": "OIL"}]
    unit = system["generator_array"][0]
    unit.update(fuel=7, heat_rate=0.01)
    name = unit["name"]
    burn = f"generator('{name}').heat_rate * generator('{name}').generation"
    assert f"  {burn} <= 5" in _row(tmp_path, system, "combustible('GAS')", "horas()")
    day = _row(tmp_path, system, "combustible_diario('GAS')", "dias()")
    assert f"dur[b] * {burn}" in day
    for fuel, why in (("X", "no fuel X"), ("OIL", "no unit burns OIL")):
        assert why in _row(tmp_path, system, f"combustible('{fuel}')", "horas()")
        assert why in _row(tmp_path, system, f"combustible_diario('{fuel}')", "dias()")
    unit["heat_rate"] = None
    text = _row(tmp_path, system, "combustible('GAS')", "horas()")
    assert "has no single heat rate" in text


def test_a_table_is_in_the_case_only_when_a_row_reads_it(tmp_path: Path) -> None:
    system = _one_plant()
    system["reservoir_array"] = [
        {"uid": 1, "name": "FURNAS", "emin": 100.0, "emax": 300.0},
        {"uid": 2, "name": "FLAT", "emin": 100.0, "emax": 100.0},
    ]
    mine = {"uid": 4, "name": "mine", "outputs": []}
    system["operation_table_array"] = [mine]
    name = system["generator_array"][0]["name"]
    body = """{% set top = tabla('band', 'LAKE', 'if(util >= 50, 10, 5)') %}
constraint c "x":
  {{ generacion('PLANT') }} <= {{ top }}, {{ horas() }};""".replace("PLANT", name)
    file = _own(tmp_path / "mine.tampl", body.replace("LAKE", "FURNAS"))
    for k in range(2):  # written again, not twice
        folder = _dir(tmp_path / f"case{k}")
        add_instructions(system, _layout(datetime(2026, 1, 15)), folder, file)
        first, second = system["operation_table_array"]
        assert first == mine
        assert second["uid"] == 5
        assert second["inputs"] == [{"name": "volume", "volume": "FURNAS"}]
        assert second["outputs"][0]["expr"] == "100 * (volume - 100) / 200"
        system.pop("user_constraint_files")
    assert "<= operation_table('band').value" in _text(
        tmp_path, _copy(system), body.replace("LAKE", "FURNAS")
    )
    assert "no useful volume" in _text(
        tmp_path, _copy(system), body.replace("LAKE", "FLAT")
    )
    system["operation_table_array"] = []
    file = _own(tmp_path / "mine.tampl", body.replace("LAKE", "NONE"))
    add_instructions(
        system, _layout(datetime(2026, 1, 15)), _dir(tmp_path / "other"), file
    )
    assert "operation_table_array" not in system
