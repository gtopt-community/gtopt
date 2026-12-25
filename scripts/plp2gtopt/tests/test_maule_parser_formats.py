# -*- coding: utf-8 -*-

"""plpmaulen.dat: legacy and CEN 2026-10 formats.

Fixtures:

* legacy: ``scripts/cases/plp_min_irrigation/plpmaulen.dat`` (a CEN
  base file verbatim);
* 2026-10: ``fixtures/plp_2026-10/plpmaulen.dat`` (CEN Programación
  Mensual Oct 2026, unchanged; see ``fixtures/plp_2026-10/SOURCES.txt``).

The 2026-10 layout of the widened lines and of the five trailing blocks
is inferred from the file and its comments: the public CEN65
``LeeMaule`` (genpdmaule.f) stops after ``CostoEmbalsar``.
"""

from __future__ import annotations

import json
import logging
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from gtopt_shared.testing.planning_json import load_case_system

from plp2gtopt.maule_parser import MauleParser, _fortran_bool
from plp2gtopt.maule_writer import MauleWriter
from plp2gtopt.plp_parser import PLPParser

_TESTS = Path(__file__).resolve().parent
_LEGACY_CASE = _TESTS.parents[1] / "cases" / "plp_min_irrigation"
_LEGACY = _LEGACY_CASE / "plpmaulen.dat"
_FIX_2026 = _TESTS / "fixtures" / "plp_2026-10"
_NEW = _FIX_2026 / "plpmaulen.dat"

_LOGGER = "plp2gtopt.maule_parser"


def _parse(path: Path) -> MauleParser:
    parser = MauleParser(path)
    parser.parse()
    return parser


def _text(path: Path) -> str:
    return path.read_bytes().decode("latin-1")


def _write(tmp_path: Path, text: str, name: str = "plpmaulen.dat") -> Path:
    out = tmp_path / name
    out.write_bytes(text.encode("latin-1"))
    return out


def _warnings(caplog: pytest.LogCaptureFixture) -> list[str]:
    return [
        r.getMessage()
        for r in caplog.records
        if r.name == _LOGGER and r.levelno == logging.WARNING
    ]


# ---------------------------------------------------------------------------
# Fortran list-directed logicals
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("token", "expected"),
    [
        ("T", True),
        ("t", True),
        (".TRUE.", True),
        ("TRUE", True),
        (".T", True),
        ("F", False),
        ("f", False),
        (".FALSE.", False),
    ],
)
def test_fortran_bool(token: str, expected: bool) -> None:
    assert _fortran_bool(token) is expected


def test_fortran_bool_rejects_garbage() -> None:
    with pytest.raises(ValueError, match="Fortran logical"):
        _fortran_bool("1")


# ---------------------------------------------------------------------------
# Legacy format
# ---------------------------------------------------------------------------


class TestLegacyFormat:
    """The pre-2026 file parses as before; the new fields are absent."""

    def test_values(self, caplog: pytest.LogCaptureFixture) -> None:
        caplog.set_level(logging.WARNING, logger=_LOGGER)
        cfg = _parse(_LEGACY).config
        assert cfg["v_der_elect_anu_max"] == pytest.approx(250.0)
        assert cfg["v_comp_elec_max"] == pytest.approx(350.0)
        assert cfg["descuenta_elec_armerillo"] is True
        assert cfg["econ_inver_costo"] == pytest.approx(0.1)
        assert cfg["costo_embalsar"] == pytest.approx(1500.0)
        assert cfg["costo_no_embalsar"] == pytest.approx(1000.0)
        assert _warnings(caplog) == []

    def test_new_fields_absent(self) -> None:
        cfg = _parse(_LEGACY).config
        for key in (
            "v_der_elect_anu_min",
            "descuenta_rebalses_armerillo",
            "limite_derechos_elec",
            "econ_inver_activas",
        ):
            assert cfg[key] is None, key
        assert cfg["extended_blocks"] == []
        assert cfg["unknown_trailing_lines"] == []
        for key in (
            "pct_perdida_retiro",
            "acuerdo_optim_activo",
            "v_umbral_septiembre",
            "pct_riego_bajo_umbral",
            "v_ahorro_colbun_ini",
            "valor_riego_ahorro",
            "factor_devolucion_max",
            "mod_devolucion_ahorro",
        ):
            assert key not in cfg, key
        assert all("loss_percentage" not in d for d in cfg["districts"])

    def test_without_costo_embalsar_line(self, tmp_path: Path) -> None:
        text = _text(_LEGACY)
        cut = text.index("# Costo regla")
        cfg = _parse(_write(tmp_path, text[:cut])).config
        assert cfg["econ_inver_costo"] == pytest.approx(0.1)
        assert cfg["costo_embalsar"] == pytest.approx(1500.0)
        assert cfg["costo_no_embalsar"] == pytest.approx(1000.0)
        assert cfg["penalizador_1"] == pytest.approx(1500.0)

    def test_unreadable_costo_embalsar_line_uses_defaults(self, tmp_path: Path) -> None:
        text = _text(_LEGACY)
        cut = text.index("# Costo regla")
        path = _write(tmp_path, text[:cut] + "# Costo regla\nabc def\n")
        cfg = _parse(path).config
        assert cfg["costo_embalsar"] == pytest.approx(1500.0)
        assert cfg["costo_no_embalsar"] == pytest.approx(1000.0)

    def test_single_costo_embalsar_value(self, tmp_path: Path) -> None:
        text = _text(_LEGACY)
        cut = text.index("# Costo regla")
        path = _write(tmp_path, text[:cut] + "# Costo regla\n1200\n")
        cfg = _parse(path).config
        assert cfg["costo_embalsar"] == pytest.approx(1200.0)
        assert cfg["costo_no_embalsar"] == pytest.approx(1000.0)

    def test_two_field_embalsa_line(self, tmp_path: Path) -> None:
        """NoDesembInv is optional (genpdmaule.f IOSTAT fallback)."""
        text = _text(_NEW).replace("250 T   F", "250 T")
        cfg = _parse(_write(tmp_path, text)).config
        assert cfg["caudal_min_embalsa"] == pytest.approx(250.0)
        assert cfg["flag_embalsa_1"] is True
        assert cfg["flag_embalsa_2"] is False

    def test_non_neutral_unmodelled_field_warns(
        self, tmp_path: Path, caplog: pytest.LogCaptureFixture
    ) -> None:
        """AnoModQRiegoRes != 0 changes PLP but not gtopt: report it."""
        text = _text(_LEGACY)
        marker = "(0 -> desactiv"
        head, tail = text.split(marker, 1)
        line_end = tail.index("\n")
        first, rest = tail[line_end + 1 :].split("\n", 1)
        assert first.strip() == "0"
        patched = head + marker + tail[: line_end + 1] + "2\n" + rest
        caplog.set_level(logging.WARNING, logger=_LOGGER)
        cfg = _parse(_write(tmp_path, patched)).config
        assert cfg["ano_mod_auto"] == 2
        msgs = _warnings(caplog)
        assert len(msgs) == 1
        assert "not modelled" in msgs[0]
        assert "ano_mod_auto=2" in msgs[0]


# ---------------------------------------------------------------------------
# 2026-10 format
# ---------------------------------------------------------------------------


class TestFormat2026:
    """CEN Oct-2026 plpmaulen.dat (the file that crashed the parser)."""

    def test_widened_lines(self) -> None:
        cfg = _parse(_NEW).config
        # VDerElectAnuMax: first value is the max (list-directed READ)
        assert cfg["v_der_elect_anu_max"] == pytest.approx(120.0)
        assert cfg["v_der_elect_anu_min"] == pytest.approx(90.0)
        # "T   T   T" used to read as False (whole-line compare)
        assert cfg["descuenta_elec_armerillo"] is True
        assert cfg["descuenta_rebalses_armerillo"] is True
        assert cfg["limite_derechos_elec"] is True
        # Economias Invernada: 4th field "Activas"
        assert cfg["econ_inver_uso_reserva"] is False
        assert cfg["econ_inver_acumulables"] is False
        assert cfg["econ_inver_costo"] == pytest.approx(0.1)
        assert cfg["econ_inver_activas"] is False

    def test_changed_values(self) -> None:
        cfg = _parse(_NEW).config
        assert cfg["v_reserva_extraord"] == pytest.approx(170.0)
        assert cfg["v_reserva_ordinaria"] == pytest.approx(460.0)
        assert cfg["v_comp_elec_max"] == pytest.approx(120.0)
        assert cfg["v_cota_425"] == pytest.approx(979.46)
        assert cfg["valor_riego_maule"] == pytest.approx(500.0)
        assert cfg["costo_riego_ns_res105"] == pytest.approx(400.0)
        assert cfg["costo_embalsar"] == pytest.approx(1500.0)
        assert cfg["costo_no_embalsar"] == pytest.approx(1000.0)
        assert cfg["mod_elec_reserva"] == [100.0] * 5 + [0.0] * 7

    def test_trailing_blocks(self) -> None:
        cfg = _parse(_NEW).config
        assert cfg["extended_blocks"] == [
            "district_losses",
            "optim_agreement",
            "pct_riego_bajo_umbral",
            "savings",
            "savings_return_modulation",
        ]
        losses = [0.0, 6.8, 0.48, 0.0, 0.0, 6.65, 100.0]
        assert cfg["pct_perdida_retiro"] == pytest.approx(losses)
        assert [d["loss_percentage"] for d in cfg["districts"]] == pytest.approx(losses)
        assert cfg["acuerdo_optim_activo"] is True
        assert cfg["v_umbral_septiembre"] == pytest.approx(800.0)
        assert cfg["pct_riego_bajo_umbral"] == pytest.approx(
            [30, 20, 20, 20, 20, 30, 50, 65, 85, 85, 75, 50]
        )
        assert cfg["v_ahorro_colbun_ini"] == pytest.approx(0.0)
        assert cfg["valor_riego_ahorro"] == pytest.approx(550.0)
        assert cfg["factor_devolucion_max"] == pytest.approx(1.2)
        assert cfg["mod_devolucion_ahorro"] == pytest.approx([0.0] * 8 + [100.0] * 4)
        assert cfg["unknown_trailing_lines"] == []

    def test_warnings_report_unmodelled_fields(
        self, caplog: pytest.LogCaptureFixture
    ) -> None:
        caplog.set_level(logging.WARNING, logger=_LOGGER)
        _parse(_NEW)
        msgs = _warnings(caplog)
        assert len(msgs) == 2
        assert "v_der_elect_anu_min=90.0" in msgs[0]
        assert "descuenta_rebalses_armerillo=True" in msgs[0]
        assert "limite_derechos_elec=True" in msgs[0]
        assert "econ_inver_activas" not in msgs[0]  # F is neutral
        assert "savings agreement" in msgs[1]
        assert "savings_return_modulation" in msgs[1]

    def test_item_carries_new_fields(self) -> None:
        parser = _parse(_NEW)
        items = parser.get_all()
        assert len(items) == 1
        assert items[0]["name"] == "maule_convention"
        assert items[0]["factor_devolucion_max"] == pytest.approx(1.2)
        json.dumps(items[0])  # the data model stays JSON-serialisable

    def test_block_without_comment_is_positional(self, tmp_path: Path) -> None:
        text = _text(_NEW)
        start = text.index("# Porcentajes de perdida")
        end = text.index("\n", start)
        cfg = _parse(_write(tmp_path, text[:start] + text[end + 1 :])).config
        assert cfg["pct_perdida_retiro"][-1] == pytest.approx(100.0)
        assert len(cfg["extended_blocks"]) == 5

    def test_partial_trailing_blocks(self, tmp_path: Path) -> None:
        text = _text(_NEW)
        cut = text.index("# Porcentajes de riego mensuales bajo")
        cfg = _parse(_write(tmp_path, text[:cut])).config
        assert cfg["extended_blocks"] == ["district_losses", "optim_agreement"]
        assert "pct_riego_bajo_umbral" not in cfg

    def test_short_block_raises(self, tmp_path: Path) -> None:
        text = _text(_NEW).replace("0   550    1.2", "0   550")
        with pytest.raises(ValueError, match="needs 3 value"):
            _parse(_write(tmp_path, text))

    def test_short_line_raises(self, tmp_path: Path) -> None:
        text = _text(_NEW).replace("30 10 0 0 0 20 50 90 100 100 80 30", "30 10", 1)
        with pytest.raises(ValueError, match="PRiegoMaule needs 12"):
            _parse(_write(tmp_path, text))

    def test_writer_builds_from_2026_config(self) -> None:
        """The agreement transform accepts the 2026-10 config unchanged."""
        writer = MauleWriter(_parse(_NEW).config)
        data = writer.to_json_dict()
        assert data["flow_right_array"]
        assert data["volume_right_array"]


# ---------------------------------------------------------------------------
# Unknown trailing blocks
# ---------------------------------------------------------------------------


class TestUnknownTrailingBlocks:
    """Data beyond the known blocks is reported, never dropped silently."""

    def test_unknown_block_after_2026_blocks(
        self, tmp_path: Path, caplog: pytest.LogCaptureFixture
    ) -> None:
        extra = "\n# Bloque futuro X\n1 2 3\n  \n4 5 6\n# Otro bloque Y\n7\n"
        path = _write(tmp_path, _text(_NEW) + extra)
        caplog.set_level(logging.WARNING, logger=_LOGGER)
        cfg = _parse(path).config
        assert len(cfg["extended_blocks"]) == 5
        assert cfg["unknown_trailing_lines"] == ["1 2 3", "4 5 6", "7"]
        unknown = [m for m in _warnings(caplog) if "unknown trailing block" in m]
        assert len(unknown) == 2
        assert "'Bloque futuro X'" in unknown[0]
        assert "'Otro bloque Y'" in unknown[1]

    def test_unknown_block_without_comment(
        self, tmp_path: Path, caplog: pytest.LogCaptureFixture
    ) -> None:
        path = _write(tmp_path, _text(_NEW) + "42\n")
        caplog.set_level(logging.WARNING, logger=_LOGGER)
        cfg = _parse(path).config
        assert cfg["unknown_trailing_lines"] == ["42"]
        unknown = [m for m in _warnings(caplog) if "unknown trailing block" in m]
        assert unknown and "(no comment line)" in unknown[0]

    def test_unexpected_label_stops_block_scan(
        self, tmp_path: Path, caplog: pytest.LogCaptureFixture
    ) -> None:
        """A renamed/reordered block is not misread as a known one."""
        text = _text(_NEW).replace(
            "# Acuerdo Optimizacion Distribucion Aguas", "# Nuevo parametro Z", 1
        )
        caplog.set_level(logging.WARNING, logger=_LOGGER)
        cfg = _parse(_write(tmp_path, text)).config
        assert cfg["extended_blocks"] == ["district_losses"]
        assert "acuerdo_optim_activo" not in cfg
        unknown = [m for m in _warnings(caplog) if "unknown trailing block" in m]
        assert len(unknown) == 4
        assert "Nuevo parametro Z" in unknown[0]
        assert len(cfg["unknown_trailing_lines"]) == 4

    def test_legacy_file_with_unknown_tail(
        self, tmp_path: Path, caplog: pytest.LogCaptureFixture
    ) -> None:
        path = _write(tmp_path, _text(_LEGACY) + "# Something new\nT 5\n")
        caplog.set_level(logging.WARNING, logger=_LOGGER)
        cfg = _parse(path).config
        assert cfg["extended_blocks"] == []
        msgs = _warnings(caplog)
        assert len(msgs) == 1
        assert "'Something new'" in msgs[0]


# ---------------------------------------------------------------------------
# Unsupported PLP files
# ---------------------------------------------------------------------------


_MANQECO = """# Archivo de Caudales Ecologicos
# Numero Centrales con caudal ecologicos
1
# Nombre de central con caudal ecologico
'B_LaMina'
    # Numero caudales aguas arriba, numero de etapas con restriccion
    1   2
    # Nombres caudales naturales aguas arriba
    'B_LaMina'
    # Etapa, Caudal minimo [m3/s]
    1   1.5
    2   1.5
"""


def _copy_legacy_case(dst: Path) -> Path:
    src = dst / "plp"
    src.mkdir()
    for dat in _LEGACY_CASE.glob("*.dat"):
        shutil.copy(dat, src / dat.name)
    return src


def test_plpmanqeco_is_parsed_by_default(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """: plpmanqeco.dat is read, no 'not supported' warning."""
    src = _copy_legacy_case(tmp_path)
    (src / "plpmanqeco.dat").write_text(_MANQECO, encoding="ascii")
    caplog.set_level(logging.WARNING, logger="plp2gtopt.plp_parser")
    parser = PLPParser({"input_dir": src})
    parser.parse_all()
    assert not [r for r in caplog.records if r.name == "plp2gtopt.plp_parser"]
    (entry,) = parser.parsed_data["manqeco_parser"].eco_flows
    assert entry["name"] == "B_LaMina"
    assert entry["upstream"] == ["B_LaMina"]


def test_plpmanqeco_drop_mode_warns_and_ignores(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    src = _copy_legacy_case(tmp_path)
    (src / "plpmanqeco.dat").write_text(_MANQECO, encoding="ascii")
    caplog.set_level(logging.WARNING, logger="plp2gtopt.plp_parser")
    parser = PLPParser({"input_dir": src, "eco_flow_mode": "drop"})
    parser.parse_all()
    msgs = [r.getMessage() for r in caplog.records if r.name == "plp2gtopt.plp_parser"]
    assert len(msgs) == 1
    assert "plpmanqeco.dat" in msgs[0]
    assert "--eco-flow-mode drop" in msgs[0]
    assert "manqeco_parser" not in parser.parsed_data


def test_unsupported_file_is_reported(
    tmp_path: Path, caplog: pytest.LogCaptureFixture, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A file listed in UNSUPPORTED_PLP_FILES is warned about, never silent."""
    src = _copy_legacy_case(tmp_path)
    (src / "plpfuture.dat").write_text("1\n", encoding="ascii")
    monkeypatch.setattr(
        "plp2gtopt.plp_parser.UNSUPPORTED_PLP_FILES",
        (("plpfuture.dat", "something new", "not modelled yet"),),
    )
    caplog.set_level(logging.WARNING, logger="plp2gtopt.plp_parser")
    PLPParser({"input_dir": src}).parse_all()
    msgs = [r.getMessage() for r in caplog.records if r.name == "plp2gtopt.plp_parser"]
    assert len(msgs) == 1
    assert "plpfuture.dat" in msgs[0]
    assert "not supported" in msgs[0]
    assert "not modelled yet" in msgs[0]


def test_no_unsupported_warning_without_file(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    src = _copy_legacy_case(tmp_path)
    caplog.set_level(logging.WARNING, logger="plp2gtopt.plp_parser")
    PLPParser({"input_dir": src}).parse_all()
    assert not [r for r in caplog.records if r.name == "plp2gtopt.plp_parser"]


# ---------------------------------------------------------------------------
# End to end: plp2gtopt on the 2026-10 agreement files
# ---------------------------------------------------------------------------


def _convert_2026(tmp_path: Path) -> tuple[Path, subprocess.CompletedProcess[str]]:
    """Convert plp_min_irrigation with the 2026-10 Maule + Laja files."""
    src = _copy_legacy_case(tmp_path)
    for name in ("plpmaulen.dat", "plplajam.dat"):
        shutil.copy(_FIX_2026 / name, src / name)
    (src / "plpmanqeco.dat").write_text(_MANQECO, encoding="ascii")
    out = tmp_path / "case"
    res = subprocess.run(
        [
            sys.executable,
            "-m",
            "plp2gtopt.main",
            str(src),
            "-o",
            str(out),
            "--expand-water-rights",
        ],
        capture_output=True,
        text=True,
        timeout=300,
        check=False,
    )
    assert res.returncode == 0, f"plp2gtopt failed:\n{res.stdout}\n{res.stderr}"
    return out, res


@pytest.fixture(scope="module", name="converted_2026")
def _converted_2026_fixture(
    tmp_path_factory: pytest.TempPathFactory,
) -> tuple[Path, subprocess.CompletedProcess[str]]:
    return _convert_2026(tmp_path_factory.mktemp("maule2026"))


class TestEndToEnd2026:
    """plp2gtopt converts the CEN Oct-2026 agreement files."""

    def test_conversion_reports_warnings(self, converted_2026) -> None:
        _, res = converted_2026
        log = res.stdout + res.stderr
        assert "savings agreement" in log
        assert "v_der_elect_anu_min" in log
        assert "ecological flow of 'B_LaMina'" in log
        assert "unknown trailing block" not in log

    def test_maule_entities_use_2026_values(self, converted_2026) -> None:
        out, _ = converted_2026
        # gtopt's view: the agreements live in their own fragments
        system = load_case_system(out / f"{out.name}.json")
        names = {fr["name"] for fr in system.get("flow_right_array", [])}
        assert "maule_resolucion_105" in names
        vrights = {vr["name"]: vr for vr in system.get("volume_right_array", [])}
        elec = [vr for n, vr in vrights.items() if "elec" in n and "anu" in n]
        assert elec, sorted(vrights)
        assert elec[0]["emax"] == pytest.approx(120.0)

    def test_armerillo_discounts_electric_rights(self, converted_2026) -> None:
        """DescGastoElecArmr = T now reaches the IQA105 row (was False)."""
        out, _ = converted_2026
        pampl = "\n".join(p.read_text("utf-8") for p in out.rglob("*maule*.pampl"))
        assert "maule_armerillo_105" in pampl
        assert "- qmne - qmoe" in pampl


# The converter's default method (a four-level cascade) runs its full
# iteration budget on this case (~200 s); five SDDP iterations over all
# 12 stages and both scenarios (~1 s) prove the same thing: every phase
# LP of the converted case solves.  The full default run stays in the
# slow tier (nightly).
_SOLVE_2026_FAST = ("--set", "method=sddp", "--set", "sddp_options.max_iterations=5")


@pytest.mark.integration
@pytest.mark.parametrize(
    "extra_args",
    [
        pytest.param(_SOLVE_2026_FAST, id="sddp-5-iterations"),
        pytest.param((), id="converter-default", marks=pytest.mark.slow),
    ],
)
def test_2026_case_solves(
    converted_2026, gtopt_bin: str, extra_args: tuple[str, ...]
) -> None:
    """The converted 2026-10 case solves to optimality with gtopt."""
    out, _ = converted_2026
    res = subprocess.run(
        [gtopt_bin, f"{out.name}.json", *extra_args],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, f"gtopt failed:\n{res.stdout}\n{res.stderr}"
    planning = json.loads((out / "results" / "planning.json").read_text("utf-8"))
    assert planning["system"]["volume_right_array"]
