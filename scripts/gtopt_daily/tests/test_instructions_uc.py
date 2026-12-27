# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``var`` and ``let`` in the daily instructions, and the names they use."""

from __future__ import annotations

import re
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_daily.builder import write_block_hour_map
from gtopt_daily.calendar import Layout, NewStage
from gtopt_daily.instructions import add_instructions, rewrite_instructions

START = datetime(2026, 6, 1)
LET = "param low >= 0, default 20;\n\nlet {{ minimo_tecnico('PANGUE_U1') }} := low;"
VAR = """var on binary "gives reserve";
constraint a: {{ reserva('PANGUE_U1') }} - {{ reserva_max('PANGUE_U1') }} * on <= 0,
  {{ horas_uc() }};
constraint b: {{ potencia_baja('PANGUE_U1') }} - 80 * on >= 0, {{ horas_uc() }};"""


def _layout(widths: tuple[int, ...] = (1,) * 48) -> Layout:
    """Two days in order, with blocks of some hours, and a day of load blocks."""
    blocks, hour = [], 0
    for w in widths:
        blocks.append(tuple(range(hour, hour + w)))
        hour += w
    end = START + timedelta(hours=hour)
    rest = tuple(tuple(range(hour + 12 * k, hour + 12 * k + 12)) for k in range(2))
    week = NewStage(0, "week", START, end, tuple(blocks), True)
    later = NewStage(1, "later", end, end + timedelta(hours=24), rest, False)
    return Layout(START, START.date(), (week, later), 0)


def _provision(uid: int, unit: str, service: str, **more: Any) -> dict[str, Any]:
    return {
        "uid": uid,
        "name": f"{unit}_{service}",
        "generator": unit,
        "reserve_zones": [f"{service}_RS"],
        "urmax": 30.0,
        "drmax": 10.0,
        **more,
    }


def _system() -> dict[str, Any]:
    """PANGUE with two units, and a machine with two fuels in one commitment."""
    names = ["PANGUE_U1", "PANGUE_U2", "GAS_A", "GAS_B"]
    return {
        "generator_array": [
            {"uid": k, "name": n, "bus": 1, "pmax": 100.0 * k}
            for k, n in enumerate(names, start=1)
        ],
        "commitment_array": [
            {"uid": 1, "name": "uc_1", "generator": "PANGUE_U1", "pmin": 80.0},
            {"uid": 2, "name": "uc_2", "generator": 2, "pmin": 80.0},
            {
                "uid": 3,
                "name": "uc_cfg_GAS",
                "members": [
                    {"generator": n, "name": f"uc_{n}", "pmin": 50.0} for n in names[2:]
                ],
            },
        ],
        "reserve_provision_array": [
            _provision(1, "PANGUE_U1", "CPF"),
            _provision(2, "PANGUE_U1", "CSF"),
            _provision(3, "GAS_A", "CSF"),
            _provision(4, "GAS_B", "CSF", urmax=50.0),
        ],
    }


def _own(path: Path, body: str, **fields: Any) -> Path:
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


def _run(
    tmp_path: Path,
    body: str,
    system: dict[str, Any] | None = None,
    layout: Layout | None = None,
    stages: str = "all",
    **fields: Any,
) -> tuple[str, dict[str, Any]]:
    """The text that the build writes, and the report of the instruction."""
    source = _own(tmp_path / "mine.tampl", body, **fields)
    system = system or _system()
    system.pop("user_constraint_files", None)  # of the run before
    rep = add_instructions(system, layout or _layout(), tmp_path, source, stages)
    assert rep is not None
    text = (tmp_path / "mine.pampl").read_text(encoding="utf-8")
    (tmp_path / "mine.pampl").unlink()
    return text, rep["instructions"][0]


def test_a_lower_minimum(tmp_path: Path) -> None:
    system = _system()
    text, entry = _run(tmp_path, LET, system)
    assert "let commitment('uc_1').pmin := low;" in text
    assert entry["lets"] == ["commitment('uc_1').pmin"]
    # in force everywhere: no row; the file is in the case with the `let` alone
    assert not entry["rows"] and not entry["left_out"]
    assert system["user_constraint_files"] == ["mine.pampl"]


@pytest.mark.parametrize(
    ("fields", "stages", "domain"),
    [
        # the second day and the load blocks keep the old minimum
        ({"hasta": "2026-06-01"}, "all", "stage in 1..2, block in 25..50"),
        # the load blocks have no instruction
        ({}, "week", "stage in {2}, block in 49..50"),
    ],
)
def test_the_old_minimum_stays_out_of_its_days(
    tmp_path: Path, fields: dict[str, Any], stages: str, domain: str
) -> None:
    text, entry = _run(tmp_path, LET, stages=stages, **fields)
    assert entry["rows"] == ["x_PANGUE_U1_antes_1"]
    row = text.partition("constraint x_PANGUE_U1_antes_1")[2]
    assert (
        "generator('PANGUE_U1').generation - reserve_provision('PANGUE_U1_CPF').dn"
        " - reserve_provision('PANGUE_U1_CSF').dn - 80 * commitment('uc_1').status"
        " >= 0"
    ) in row
    found = re.search(r"for\(stage in (.*), block in (.*)\);", row)
    want = re.fullmatch(r"stage in (.*), block in (.*)", domain)
    assert found is not None and want is not None

    def numbers(text: str) -> set[int]:
        low, _, high = text.strip("{}").partition("..")
        return set(range(int(low), int(high or low) + 1))

    assert [numbers(g) for g in found.groups()] == [numbers(g) for g in want.groups()]


def _set(system: dict[str, Any], key: str, item: int, **fields: Any) -> dict[str, Any]:
    system[key][item].update(fields)
    return system


@pytest.mark.parametrize(
    ("system", "fields", "reason"),
    [
        (_set(_system(), "commitment_array", 0, pmin=13.3), {}, "already 13.3 MW"),
        (
            _set(
                _system(),
                "commitment_array",
                0,
                pmin=[[80.0] * 24 + [10.0] * 24, [80.0] * 2],
            ),
            {},
            "lower in some hours",
        ),
        (_set(_system(), "generator_array", 0, pmin=60.0), {}, "Generator.pmin"),
        (_set(_system(), "generator_array", 0, pmax=0.0), {}, "no power in the week"),
        ({**_system(), "commitment_array": []}, {}, "PANGUE_U1 has no commitment"),
        (_system(), {"desde": "2026-06-03"}, "not in force in the week"),
        (_system(), {"activa": False}, "turned off"),
    ],
)
def test_no_lower_minimum(
    tmp_path: Path, system: dict[str, Any], fields: dict[str, Any], reason: str
) -> None:
    text, entry = _run(tmp_path, LET, system, **fields)
    assert not re.search("^let ", text, re.M) and not entry["lets"]
    assert reason in next(iter(entry["left_out"].values()))
    assert "user_constraint_files" not in system


@pytest.mark.parametrize(
    ("unit", "reason"),
    [("GAS_A", "a fuel of a configuration"), ("RALCO_U1", "no plant RALCO_U1")],
)
def test_no_minimum_of(tmp_path: Path, unit: str, reason: str) -> None:
    _, entry = _run(tmp_path, LET.replace("PANGUE_U1", unit))
    assert reason in entry["left_out"]["let low"]


def test_a_minimum_in_a_table(tmp_path: Path) -> None:
    (tmp_path / "Commitment").mkdir()
    pd.DataFrame(
        {"uid": 1, "block": range(1, 51), "value": [80.0] * 24 + [90.0] * 26}
    ).to_parquet(tmp_path / "Commitment" / "pmin.parquet")
    system = _set(_system(), "commitment_array", 0, pmin="pmin")
    text, entry = _run(tmp_path, LET, system, desde="2026-06-02", hasta="2026-06-02")
    assert entry["lets"] and len(entry["rows"]) == 2
    assert "80 * commitment('uc_1').status" in text
    assert "90 * commitment('uc_1').status" in text


def test_a_variable(tmp_path: Path) -> None:
    text, entry = _run(tmp_path, VAR)
    assert entry["vars"] == ["on"] and entry["rows"] == ["a", "b"]
    assert 'var on binary "gives reserve";' in text
    assert " - 80 * on <= 0" in text  # CPF 30 + 10 and CSF 30 + 10
    assert "block in {1..48}" in text and "49" not in text


@pytest.mark.parametrize(
    ("system", "fields", "reason"),
    [
        ({**_system(), "reserve_provision_array": []}, {}, "no such reserve"),
        ({**_system(), "commitment_array": []}, {}, "has no unit commitments"),
        (_system(), {"desde": "2026-06-03"}, "no block of the case"),
        (_system(), {"activa": False}, "turned off"),
    ],
)
def test_no_variable_without_all_its_rows(
    tmp_path: Path, system: dict[str, Any], fields: dict[str, Any], reason: str
) -> None:
    text, entry = _run(tmp_path, VAR, system, **fields)
    assert not re.search("^(var|constraint) ", text, re.M)
    assert not entry["vars"] and not entry["rows"]
    assert set(entry["left_out"]) == {"a", "b"}
    assert reason in entry["left_out"]["a"]


def test_no_variable_without_an_hourly_week(tmp_path: Path) -> None:
    week, later = _layout().stages
    plain = NewStage(0, "week", week.start, week.end, week.blocks, False)
    layout = Layout(START, START.date(), (plain, later), 0)
    text, entry = _run(tmp_path, f"{VAR}\n{LET}", layout=layout)
    assert not re.search("^(var|let|constraint) ", text, re.M)
    assert set(entry["left_out"].values()) == {"the case has no hourly week"}


@pytest.mark.parametrize(
    ("body", "match"),
    [
        (VAR.replace("horas_uc", "horas"), "use horas_uc"),
        ("var on binary;\n" + VAR.partition("\n")[2].replace("* on", ""), "no constr"),
        ("let commitment('uc_1').pmin := 3;", "must be minimo_tecnico"),
        (LET.replace(":= low", ":= high"), "not a number nor a param"),
    ],
)
def test_bad_statements(tmp_path: Path, body: str, match: str) -> None:
    with pytest.raises(ValueError, match=match):
        _run(tmp_path, body)


def _value(tmp_path: Path, text: str, system: dict[str, Any] | None = None) -> str:
    """What the build writes for a name, or the reason why it writes nothing."""
    body = f"constraint a: {{{{ {text} }}}} <= 1, {{{{ horas() }}}};"
    out, entry = _run(tmp_path, body, system)
    if entry["left_out"]:
        return entry["left_out"]["a"]
    return out.partition("constraint a: ")[2].partition(" <= 1")[0]


@pytest.mark.parametrize(
    ("text", "want"),
    [
        ("potencia_max('PANGUE')", "300"),
        # the fuels of a machine do not run together
        ("potencia_max('GAS_*')", "400"),
        ("potencia_max('OTHER')", "no plant OTHER"),
        ("reserva_max('PANGUE_U1', 'CPF')", "40"),
        ("reserva_max('PANGUE_U1', 'CPF', sentido='subida')", "30"),
        ("reserva_max('GAS_*', 'CSF')", "60"),
        ("reserva_max('PANGUE_U2')", "PANGUE_U2 gives no such reserve in the week"),
        (
            "estado('GAS_*')",
            "commitment('uc_GAS_A').status + commitment('uc_GAS_B').status",
        ),
        ("estado('PANGUE')", "commitment('uc_1').status + commitment('uc_2').status"),
        ("estado_previo('PANGUE_U1')", "commitment('uc_1').status_prev"),
        ("detencion('PANGUE_U2')", "commitment('uc_2').shutdown"),
        ("detencion('GAS_A')", "GAS_A is a fuel of a configuration: only estado()"),
        ("generacion('OIL_*')", "no unit OIL_* with power in the week"),
        (
            "potencia_alta('PANGUE_U1', 'CSF')",
            "generator('PANGUE_U1').generation + reserve_provision('PANGUE_U1_CSF').up",
        ),
        ("potencia_baja('PANGUE_U2')", "generator('PANGUE_U2').generation"),
    ],
)
def test_names(tmp_path: Path, text: str, want: str) -> None:
    got = _value(tmp_path, text)
    if "_prev" not in text:
        assert got == want
    else:  # it needs the hour before
        assert want in got or got == "its kind of stage cannot have it"


def test_a_unit_out_of_service_has_no_status(tmp_path: Path) -> None:
    system = _set(_system(), "generator_array", 0, pmax=0.0)
    del system["commitment_array"][0]
    assert _value(tmp_path, "estado('PANGUE')", system) == "commitment('uc_2').status"
    got = _value(tmp_path, "estado('PANGUE_U1')", system)
    assert got == "PANGUE_U1 has no power in the week"
    got = _value(tmp_path, "potencia_max('PANGUE_U1')", system)
    assert got == "PANGUE_U1 has no power in the week"


def test_limits_of_the_reserve(tmp_path: Path) -> None:
    """Never more than the power; the services share it when the case says so."""
    system = _set(_system(), "generator_array", 0, pmax=25.0)
    assert _value(tmp_path, "reserva_max('PANGUE_U1')", system) == "70"
    for p in system["reserve_provision_array"]:
        p["shared_headroom"] = True
    assert _value(tmp_path, "reserva_max('PANGUE_U1')", system) == "25"
    system["generator_array"][0]["pmax"] = 0.0
    for p in system["reserve_provision_array"]:
        p["urmax"] = p["drmax"] = 0.01
    got = _value(tmp_path, "reserva_max('PANGUE_U1')", system)
    assert got == "PANGUE_U1 gives no such reserve in the week"
    del system["generator_array"][0]["pmax"]
    assert "has no pmax" in _value(tmp_path, "potencia_max('PANGUE_U1')", system)


def _hours(tmp_path: Path, limits: str, layout: Layout | None = None) -> str:
    system = _system()
    # out of service from 06:00 to 12:00 of the first day
    system["generator_array"][1]["pmax"] = [
        [200.0] * 6 + [0.0] * 6 + [200.0] * 36,
        [200.0] * 2,
    ]
    body = f"constraint a: {{{{ generacion('PANGUE_U1') }}}} <= 1, {{{{ {limits} }}}};"
    text, entry = _run(tmp_path, body, system, layout)
    if entry["left_out"]:
        return entry["left_out"]["a"]
    return re.findall(r"block in (\S+)\);", text)[0]


def test_hours(tmp_path: Path) -> None:
    assert _hours(tmp_path, "horas(fuera='PANGUE_U2')") == "{7..12}"
    out = _hours(tmp_path, "horas(fuera='PANGUE_U1')")
    assert out == "no block of the case has it"
    # a plant that is not in the case is not out of service
    assert _hours(tmp_path, "horas(fuera='X')") == "no block of the case has it"
    assert _hours(tmp_path, "horas_uc(primera=False)") == "{2..48}"


def test_only_blocks_of_one_hour(tmp_path: Path) -> None:
    layout = _layout((1,) * 24 + (3,) * 7 + (1,) * 3)
    system = _system()
    body = (
        "constraint a: {{ generacion('PANGUE_U1') }} <= 1, "
        "{{ horas_uc(por_hora=True) }};"
    )
    text, _ = _run(tmp_path, body, system, layout)
    # block 32 follows a block of three hours
    assert "block in {1..24, 33..34}" in text


def test_the_block_version(tmp_path: Path) -> None:
    """``coarsen`` writes them again for longer blocks in order."""
    system = _system()
    source = _own(tmp_path / "mine.tampl", f"{LET}\n{VAR}", hasta="2026-06-01")
    fine = _layout()
    add_instructions(system, fine, tmp_path, source)
    layout = _layout((3,) * 16)
    write_block_hour_map(layout, tmp_path / "map.parquet")
    sim = {
        "block_array": [{"uid": k} for k in range(1, 19)],
        "stage_array": [
            {"uid": 1, "first_block": 0, "count_block": 16, "chronological": True},
            {"uid": 2, "first_block": 16, "count_block": 2},
        ],
        "phase_array": [{"first_stage": k, "count_stage": 1} for k in range(2)],
    }
    hour_map = pd.read_parquet(tmp_path / "map.parquet")
    file = tmp_path / "mine.pampl"
    (entry,) = rewrite_instructions(system, sim, hour_map, file)
    text = file.read_text(encoding="utf-8")
    assert entry["vars"] == ["on"] and entry["lets"] == ["commitment('uc_1').pmin"]
    assert "block in {1..8}" in text and "block in {9..18}" in text
    # a version without commitments loses them all, and leaves the case
    system["commitment_array"] = []
    rewrite_instructions(system, sim, hour_map, file)
    assert system["user_constraint_files"] == []
