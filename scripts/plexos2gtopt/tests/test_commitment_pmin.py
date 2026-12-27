# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Machine minimums: the Infotécnica builder
(:mod:`plexos2gtopt.infotecnica_pmin`, recorded fixtures, no network) and
``--commitment-pmin-table`` (:mod:`plexos2gtopt._commitment_pmin`)."""

from __future__ import annotations

import io
import json
import logging
import urllib.error
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import _commitment_pmin as cp
from plexos2gtopt import infotecnica_pmin as ip

FIX = Path(__file__).parent / "fixtures" / "infotecnica"

GENERAL = "11.1.7 Potencia mínima técnica"
AMBIENTAL = "Mínimo técnico acorde a normativa ambiental"
QMIN = "13.1.9 Caudal mínimo de turbinación"
QMAX = "13.1.8 Caudal máximo de turbinación"
PNOM = "11.1.36 Potencia nominal de la turbina hidráulica"


def _sheet(rows: dict[str, Any]) -> dict[str, Any]:
    """A fake sheet from ``{concept: valor_texto}``."""
    return {
        str(i): {"nombre_concepto": k, "valor_texto": v, "valor_numerico": None}
        for i, (k, v) in enumerate(rows.items())
    }


def _units() -> list[dict[str, Any]]:
    return json.loads((FIX / "unidades-generadoras.json").read_text(encoding="utf-8"))


# ---------------------------------------------------------------------------
# machine_min
# ---------------------------------------------------------------------------


def test_11_1_7_wins_over_the_turbine_estimate() -> None:
    m = ip.machine_min(
        "U1", 1, _sheet({GENERAL: "9"}), _sheet({QMIN: "35", QMAX: "64,3"}), 0.55
    )
    assert m.pmin_mw == pytest.approx(9.0)
    assert m.source.startswith("11.1.7")


def test_qmin_times_production_factor_last_resort() -> None:
    m = ip.machine_min("U1", 1, None, _sheet({QMIN: "35", QMAX: "64,3"}), 0.55)
    assert m.pmin_mw == pytest.approx(19.25)
    assert "production factor" in m.source
    assert "last resort" in m.note


def test_qmin_times_pnom_over_qmax() -> None:
    m = ip.machine_min("U1", 1, None, _sheet({QMIN: "7", QMAX: "25", PNOM: "85,43"}))
    assert m.pmin_mw == pytest.approx(85.43 * 7 / 25)


def test_pnom_from_general_sheet() -> None:
    m = ip.machine_min(
        "U1",
        1,
        _sheet({"11.1.4 Potencia máxima bruta": "10"}),
        _sheet({QMIN: "1", QMAX: "4"}),
    )
    assert m.pmin_mw == pytest.approx(2.5)


@pytest.mark.parametrize(
    ("turbine", "why"),
    [
        (None, "Qmin missing"),
        (_sheet({QMIN: "Sin información", QMAX: "4"}), "not a number"),
        (_sheet({QMIN: "10", QMAX: "10"}), "data error"),
        (_sheet({QMIN: "1"}), "no Qmax"),
    ],
)
def test_no_11_1_7_and_no_turbine_estimate_unresolved_never_ambiental(
    turbine: dict[str, Any] | None, why: str
) -> None:
    general = _sheet({AMBIENTAL: "99"})
    m = ip.machine_min("U1", 1, general, turbine)
    assert m.pmin_mw is None
    assert m.source == "unresolved"
    assert why in m.note


def test_unresolved_without_numeric_11_1_7() -> None:
    m = ip.machine_min("U1", 1, _sheet({AMBIENTAL: "5", GENERAL: "1 / 2"}), None)
    assert m.pmin_mw is None
    assert m.source == "unresolved"


def test_ficha_value() -> None:
    assert ip.ficha_value(_sheet({AMBIENTAL: "5"}), "11.1.7") is None
    assert ip.ficha_value({"x": "not a row"}, "11.1.7") is None
    assert ip.ficha_value(None, "11.1.7") is None
    row = {"r": {"nombre_concepto": GENERAL, "valor_numerico": 4.0}}
    assert ip.ficha_value(row, "11.1.7") == 4.0


def test_central_pmin_and_numbers() -> None:
    def mk(v: float | None) -> ip.MachineMin:
        return ip.MachineMin("u", 1, v, "s")

    assert ip.central_pmin([mk(0.0), mk(3.0), mk(2.0)]) == 2.0
    assert ip.central_pmin([mk(0.0), mk(None)]) == 0.0
    assert ip.central_pmin([mk(None)]) is None
    assert ip.parse_number("19,8") == 19.8
    assert ip.parse_number(4) == 4.0
    assert ip.parse_number(True) is None
    assert ip.parse_number("1,92 (SEGÚN CUADRO)") is None


def test_normalize_names() -> None:
    assert ip.normalize_name("HP CHAPIQUIÑA") == "CHAPIQUINA"
    assert ip.normalize_name("HP LAJA I") == ip.normalize_name("LAJA_I")
    assert ip.normalize_name("HP FLORIDA II") == "FLORIDA_2"
    assert ip.normalize_name("PFV ALMEYDA") == ip.normalize_name("ALMEYDA_FV")
    assert ip.normalize_name("HORNITOS_CH") == "HORNITOS"
    assert ip.normalize_name("PMGD PFV HORNITOS") == "HORNITOS"


# ---------------------------------------------------------------------------
# build_table on the recorded fixtures
# ---------------------------------------------------------------------------


def test_build_table_from_recorded_fixtures() -> None:
    rows, unmatched, unresolved = ip.build_table(
        ["QUILLECO", "CHIBURGO", "HORNITOS_CH", "ABANICO", "ALMEYDA_FV", "NOPE"],
        _units(),
        FIX,
        production_factors={"QUILLECO": 0.55},
        gen_types={"HORNITOS_CH": "renewable:hydro"},
    )
    by = {r.generator: r for r in rows}
    assert by["QUILLECO"].pmin_mw == pytest.approx(18.8)  # 11.1.7 over Qmin
    assert by["CHIBURGO"].pmin_mw == pytest.approx(3.64)  # 11.1.7
    assert by["HORNITOS_CH"].pmin_mw == 0.0
    assert by["ABANICO"].pmin_mw == 0.0
    assert by["ALMEYDA_FV"].pmin_mw == pytest.approx(0.759)  # solar: 11.1.7
    assert "api-infotecnica.coordinador.cl" in by["QUILLECO"].source
    assert unmatched == ["NOPE"]
    assert not unresolved


def test_ambiguous_central_name_unmatched_without_type() -> None:
    _rows, unmatched, _ = ip.build_table(["HORNITOS_CH"], _units(), FIX)
    assert unmatched == ["HORNITOS_CH"]


def test_name_map_central_and_units(tmp_path: Path) -> None:
    nm = tmp_path / "map.csv"
    nm.write_text(
        "generator,central,units\nQ_SPLIT,,HP QUILLECO U2\nCHI,HP CHIBURGO,\n,x,\n",
        encoding="utf-8",
    )
    names = ip.read_name_map(nm)
    assert sorted(names) == ["CHI", "Q_SPLIT"]
    rows, unmatched, _ = ip.build_table(
        ["Q_SPLIT", "CHI"], _units(), FIX, name_map=names
    )
    assert [r.generator for r in rows] == ["Q_SPLIT", "CHI"]
    assert "QUILLECO U2" in rows[0].source
    assert not unmatched


def test_unresolved_when_sheet_missing_offline(tmp_path: Path) -> None:
    units = [{"id": 999, "central_nombre": "HP NADA", "nombre": "HP NADA U1"}]
    _rows, _unmatched, unresolved = ip.build_table(["NADA"], units, tmp_path)
    assert unresolved == ["NADA"]


def test_cached_ficha_fetches_and_caches(tmp_path: Path) -> None:
    urls: list[str] = []

    def _fetch(url: str) -> Any:
        urls.append(url)
        return {"r": {"nombre_concepto": GENERAL, "valor_texto": "2"}}

    first = ip.cached_ficha(5, ip.GENERAL, tmp_path, _fetch)
    again = ip.cached_ficha(5, ip.GENERAL, tmp_path, _fetch)
    assert first == again
    assert urls == [ip.ficha_url(5, ip.GENERAL)]
    assert (tmp_path / "u5.json").exists()


class _Resp(io.BytesIO):
    def __enter__(self) -> _Resp:
        return self

    def __exit__(self, *_a: object) -> None:
        return None


def test_http_fetcher(monkeypatch: pytest.MonkeyPatch) -> None:
    seen: list[Any] = []

    def _open(req: Any, timeout: int) -> _Resp:
        seen.append((req.get_header("User-agent"), timeout))
        if "404" in req.full_url:
            raise urllib.error.HTTPError(req.full_url, 404, "nf", None, None)  # type: ignore[arg-type]
        if "500" in req.full_url:
            raise urllib.error.HTTPError(req.full_url, 500, "x", None, None)  # type: ignore[arg-type]
        return _Resp(b'{"a": 1}')

    sleeps: list[float] = []
    monkeypatch.setattr(ip.urllib.request, "urlopen", _open)
    monkeypatch.setattr(ip.time, "sleep", sleeps.append)
    get = ip.http_fetcher()
    assert get("https://x/ok") == {"a": 1}
    assert get("https://x/404") is None
    with pytest.raises(urllib.error.HTTPError):
        get("https://x/500")
    with pytest.raises(ValueError, match="https"):
        get("file:///etc/passwd")
    assert seen[0][0] == ip.USER_AGENT
    assert sleeps
    assert all(s <= ip.MIN_DELAY_S for s in sleeps)


def test_planning_targets_and_main(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    planning = {
        "system": {
            "generator_array": [
                {"uid": 1, "name": "QUILLECO", "type": "renewable:hydro"},
                {"uid": 2, "name": "SOLAR"},
            ],
            "commitment_array": [
                {"name": "uc_QUILLECO", "generator": "QUILLECO"},
                {"name": "uc_SOLAR", "generator": "SOLAR"},
            ],
            "inertia_provision_array": [
                {"generator": "QUILLECO"},
                {"generator": "SOLAR"},
            ],
            "turbine_array": [
                {"generator": "QUILLECO", "production_factor": 0.55},
                {"generator": "X", "production_factor": [[1.0]]},
            ],
        }
    }
    targets, factors, types = ip.planning_targets(planning)
    assert targets == ["QUILLECO"]
    assert factors == {"QUILLECO": 0.55}
    assert types == {"QUILLECO": "renewable:hydro"}
    pfile = tmp_path / "p.json"
    pfile.write_text(json.dumps(planning), encoding="utf-8")
    out = tmp_path / "out.csv"
    cache = ["--cache-dir", str(FIX), "--offline", "-o", str(out)]
    assert ip.main(["--planning", str(pfile), *cache]) == 0
    table = cp.read_commitment_pmin_table(out)
    assert table["QUILLECO"].pmin_mw == pytest.approx(18.8)
    with caplog.at_level(logging.INFO):
        rc = ip.main(
            [
                "--generators",
                "CHIBURGO, NOPE",
                "--units-json",
                str(FIX / "unidades-generadoras.json"),
                *cache,
            ]
        )
    assert rc == 0
    assert "unmatched name(s) (NOPE)" in caplog.text


def test_main_units_list_fetch_or_error(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    out = ["-o", str(tmp_path / "o.csv")]
    with pytest.raises(SystemExit):
        ip.main(["--generators", "A", "--cache-dir", str(tmp_path), "--offline", *out])
    monkeypatch.setattr(ip, "http_fetcher", lambda: lambda _url: [])
    assert ip.main(["--generators", "A", "--cache-dir", str(tmp_path), *out]) == 0
    assert (tmp_path / "unidades-generadoras.json").read_text() == "[]"


# ---------------------------------------------------------------------------
# --commitment-pmin-table
# ---------------------------------------------------------------------------


def _write(tmp_path: Path, text: str) -> Path:
    p = tmp_path / "t.csv"
    p.write_text(text, encoding="utf-8")
    return p


def test_read_table_and_errors(tmp_path: Path) -> None:
    t = cp.read_commitment_pmin_table(
        _write(tmp_path, "generator,pmin_mw,source,note\nA,1.5,src,n\n,3,,\n")
    )
    assert t == {"A": cp.PminEntry(1.5, "src", "n")}
    with pytest.raises(ValueError, match="missing column"):
        cp.read_commitment_pmin_table(_write(tmp_path, "gen,x\n"))
    with pytest.raises(ValueError, match="not a number"):
        cp.read_commitment_pmin_table(_write(tmp_path, "generator,pmin_mw\nA,x\n"))
    with pytest.raises(ValueError, match="< 0"):
        cp.read_commitment_pmin_table(_write(tmp_path, "generator,pmin_mw\nA,-1\n"))


def _pl() -> dict[str, Any]:
    return {
        "simulation": {"stage_array": [{"count_block": 3}]},
        "system": {
            "generator_array": [
                {
                    "uid": 1,
                    "name": "H",
                    "pmax": [[10.0, 1.0, 10.0]],
                    "type": "renewable:hydro",
                },
                {"uid": 2, "name": "R", "pmax": 50.0, "type": "renewable:hydro"},
                {"uid": 3, "name": "U", "pmax": 50.0, "type": "renewable:hydro"},
                {"uid": 4, "name": "M", "pmax": 50.0, "type": "renewable:hydro"},
                {"uid": 5, "name": "Z", "pmax": 50.0, "type": "renewable:hydro"},
                {"uid": 6, "name": "P", "pmax": 50.0, "type": "renewable:hydro"},
            ],
            "commitment_array": [
                {
                    "uid": 1,
                    "name": "uc_H",
                    "generator": "H",
                    "relax": True,
                    "initial_status": 0.0,
                    "fixed_status": [[1.0, 1.0, -1.0]],
                    "type": "commitment",
                },
                {"uid": 2, "name": "uc_R", "generator": 2, "initial_status": 0.0},
                {"uid": 3, "name": "uc_U", "generator": "U", "initial_status": 0.0},
                {"uid": 4, "name": "uc_M", "generator": "M", "pmin": 2.0},
                {"uid": 5, "name": "uc_Z", "generator": "Z"},
                {"uid": 6, "name": "uc_P", "generator": "P"},
            ],
            "inertia_provision_array": [{"generator": "H"}, {"generator": "M"}],
            "reserve_provision_array": [{"generator": 2}, {"generator": "Z"}, {}],
            "user_constraint_array": [
                {"name": "inertia", "expression": 'commitment("uc_P").status >= 0'}
            ],
        },
    }


def _table() -> dict[str, cp.PminEntry]:
    return {
        "H": cp.PminEntry(3.0, "Infotécnica X", "u1"),
        "R": cp.PminEntry(1.0),
        "U": cp.PminEntry(1.0),
        "M": cp.PminEntry(9.0),
        "Z": cp.PminEntry(0.0),
        "P": cp.PminEntry(0.5),
        "GONE": cp.PminEntry(1.0),
    }


def test_apply_table_fills_only_inertia_sscc_without_msl(
    caplog: pytest.LogCaptureFixture,
) -> None:
    pl = _pl()
    with caplog.at_level(logging.INFO):
        rep = cp.apply_commitment_pmin_table(pl, _table(), small_pmin_mw=0.0)
    cmts = {c["name"]: c for c in pl["system"]["commitment_array"]}
    # pmin placed before fixed_status (writer order); the ON pin released
    # on block 2 where pmax 1 < 3.
    assert list(cmts["uc_H"]) == [
        "uid",
        "name",
        "generator",
        "relax",
        "initial_status",
        "pmin",
        "fixed_status",
        "type",
    ]
    assert cmts["uc_H"]["fixed_status"] == [[1.0, -1.0, -1.0]]
    assert cmts["uc_R"]["pmin"] == 1.0  # reserve provider (by uid)
    assert cmts["uc_P"]["pmin"] == 0.5  # read by a user constraint
    assert "pmin" not in cmts["uc_U"]  # no inertia / SSCC
    assert cmts["uc_M"]["pmin"] == 2.0  # PLEXOS MSL kept
    assert "pmin" not in cmts["uc_Z"]  # machine min 0
    assert rep.released_on_blocks == 1
    assert rep.zero == ["Z"]
    assert not rep.small
    assert rep.unused == {
        "U": "provides no inertia / SSCC",
        "M": "PLEXOS Min Stable Level kept",
        "GONE": "no commitment in the case",
    }
    assert "pmin = 3 MW from Infotécnica X (u1)" in caplog.text


def test_small_machine_minimum_not_filled(caplog: pytest.LogCaptureFixture) -> None:
    """A machine minimum below the threshold (default 2 MW) is treated as 0:
    the unit stays with commitment minimum 0 (declared available)."""
    pl = _pl()
    with caplog.at_level(logging.INFO):
        rep = cp.apply_commitment_pmin_table(pl, _table())
    cmts = {c["name"]: c for c in pl["system"]["commitment_array"]}
    assert rep.small == {"R": (50.0, 1.0), "P": (50.0, 0.5)}
    assert "pmin" not in cmts["uc_R"]
    assert "pmin" not in cmts["uc_P"]
    assert cmts["uc_H"]["pmin"] == 3.0
    assert "2 unit(s) with a small machine minimum not filled" in caplog.text
    # The PLEXOS MSL unit is never touched by the exception.
    assert cmts["uc_M"]["pmin"] == 2.0


@pytest.mark.parametrize(
    ("gtype", "filled"),
    [
        ("renewable:hydro", True),
        ("thermal", True),
        ("thermal:gas", True),
        ("renewable:solar", False),
        ("renewable:wind", False),
        ("renewable:geothermal", False),
        (None, False),
    ],
)
def test_fill_only_hydro_and_thermal(gtype: str | None, filled: bool) -> None:
    pl = _pl()
    gen = pl["system"]["generator_array"][1]
    gen.pop("type")
    if gtype is not None:
        gen["type"] = gtype
    rep = cp.apply_commitment_pmin_table(pl, {"R": cp.PminEntry(5.0)})
    assert ("uc_R" in rep.filled) is filled
    if not filled:
        assert "--commitment-pmin-technologies hydro,thermal" in rep.unused["R"]


def test_technology_option() -> None:
    assert cp.parse_technologies(None) == cp.DEFAULT_TECHNOLOGIES
    assert cp.parse_technologies("Hydro, solar") == {"hydro", "solar"}
    assert cp.parse_technologies("hydro,all") is None
    with pytest.raises(ValueError, match="empty"):
        cp.parse_technologies(" , ")
    assert cp.generator_technology({"type": "thermal:gas"}) == "thermal"
    assert cp.generator_technology({"type": "renewable:wind"}) == "wind"
    assert cp.generator_technology({"type": "thermal"}) == "thermal"
    assert cp.generator_technology({}) == "unknown"
    assert cp.fill_eligible(None, None)
    assert not cp.fill_eligible(None)
    pl = _pl()
    pl["system"]["generator_array"][1]["type"] = "renewable:solar"
    rep = cp.apply_commitment_pmin_table(
        pl, {"R": cp.PminEntry(5.0)}, technologies=None
    )
    assert "uc_R" in rep.filled


def test_apply_table_empty_inputs() -> None:
    assert not cp.apply_commitment_pmin_table(
        {"system": {}}, {"A": cp.PminEntry(1)}
    ).filled
    assert not cp.apply_commitment_pmin_table(_pl(), {}).filled


def test_helpers() -> None:
    entry: dict[str, Any] = {"fixed_status": [[1.0, 1.0]]}
    assert cp._release_on_pins(entry, None, 3.0) == 0  # noqa: SLF001
    assert cp._release_on_pins(entry, [[1.0]], 3.0) == 0  # noqa: SLF001
    assert cp._release_on_pins({}, [[1.0, 1.0]], 3.0) == 0  # noqa: SLF001
    assert cp._with_pmin({"a": 1}, 2.0) == {"a": 1, "pmin": 2.0}  # noqa: SLF001
    assert cp.peak_pmax(None, [2]) == float("inf")
    assert cp.peak_pmax({"pmax": "file"}, [2]) == float("inf")
    assert cp.peak_pmax({"pmax": 3.0}, [2]) == 3.0


def test_must_run_is_released_below_the_minimum() -> None:
    """ON all week, but some blocks cannot reach the new minimum."""
    entry: dict[str, Any] = {"name": "u", "must_run": True, "type": "x"}
    assert cp._release_on_pins(entry, [[3.0, 1.6, 0.8]], 2.45) == 2  # noqa: SLF001
    assert entry == {"name": "u", "fixed_status": [[1.0, -1.0, -1.0]], "type": "x"}
    assert list(entry) == ["name", "fixed_status", "type"]
    # Enough capacity everywhere: must_run stays.
    entry = {"must_run": True}
    assert cp._release_on_pins(entry, [[3.0, 2.45]], 2.45) == 0  # noqa: SLF001
    assert entry == {"must_run": True}
    # Several stages, one of them short of capacity.
    entry = {"must_run": True}
    assert cp._release_on_pins(entry, [[3.0], [1.0]], 2.0) == 1  # noqa: SLF001
    assert entry == {"fixed_status": [[1.0], [-1.0]]}
    # must_run false forces nothing.
    assert cp._release_on_pins({"must_run": False}, [[1.0]], 2.0) == 0  # noqa: SLF001


# ---------------------------------------------------------------------------
# Documented minimums (priority 1)
# ---------------------------------------------------------------------------


def test_shipped_documented_csv() -> None:
    doc = cp.read_documented_pmin(cp.DEFAULT_DOCUMENTED)
    assert doc["PALMUCHO"].pmin_mw == 15.0
    assert doc["QUELTEHUES"].pmin_mw == pytest.approx(0.7)  # U1/U2 0, U3 0.7
    assert doc["PULLINQUE"].pmin_mw == 0.0
    assert doc["LOS_MOLLES"].pmin_mw == 2.0  # U1 2, U2 3
    assert "api-infotecnica.coordinador.cl" in doc["LAJA_I"].source
    assert "LOS_MOLLES U2 3" in doc["LOS_MOLLES"].note


def test_documented_reader_errors_and_names(tmp_path: Path) -> None:
    assert cp.documented_generator("LAJA_I U2") == "LAJA_I"
    assert cp.documented_generator("EL_PASO_U3") == "EL_PASO"
    assert cp.documented_generator("PALMUCHO") == "PALMUCHO"
    ok = _write(tmp_path, "unit,pmin_mw\nA U1,1\n,2\n")
    assert cp.read_documented_pmin(ok)["A"].pmin_mw == 1.0
    with pytest.raises(ValueError, match="missing column"):
        cp.read_documented_pmin(_write(tmp_path, "gen,x\n"))
    with pytest.raises(ValueError, match="not a number"):
        cp.read_documented_pmin(_write(tmp_path, "unit,pmin_mw\nA,x\n"))
    with pytest.raises(ValueError, match="< 0"):
        cp.read_documented_pmin(_write(tmp_path, "unit,pmin_mw\nA,-1\n"))


def test_documented_overrides_table() -> None:
    merged = cp.with_documented(
        {"A": cp.PminEntry(1.0), "B": cp.PminEntry(2.0)}, {"B": cp.PminEntry(5.0)}
    )
    assert merged == {"A": cp.PminEntry(1.0), "B": cp.PminEntry(5.0)}


def test_build_table_documented_first(tmp_path: Path) -> None:
    doc = cp.read_documented_pmin(
        _write(tmp_path, "unit,pmin_mw,source,url\nQUILLECO U1,7,MT report,https://x\n")
    )
    rows, _unmatched, _ = ip.build_table(["QUILLECO"], _units(), FIX, documented=doc)
    assert rows[0].pmin_mw == 7.0
    assert rows[0].source.startswith("documented: MT report")
    out = tmp_path / "o.csv"
    args = ["--generators", "QUILLECO", "--cache-dir", str(FIX), "--offline"]
    assert ip.main([*args, "--documented", "none", "-o", str(out)]) == 0
    assert cp.read_commitment_pmin_table(out)["QUILLECO"].pmin_mw == 18.8
