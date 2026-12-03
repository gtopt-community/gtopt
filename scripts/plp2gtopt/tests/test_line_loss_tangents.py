"""Unit tests: PLP loss tramos -> tangent_signed_flow tangent count.

PLP ``plpcnfli.dat`` Num.Tramos (``LinNFlu``) is the number of flow tramos
PER DIRECTION (``leecnfli.f``); losses are modelled only when the global
FPerdTram flag and the per-line Mod.Perd. flag are both true.  plp2gtopt
maps them onto gtopt's per-line ``loss_segments`` / ``use_line_losses``.
"""

from __future__ import annotations

import argparse
import typing
from pathlib import Path

import pytest

from plp2gtopt.line_parser import LineParser
from plp2gtopt.line_writer import (
    DEFAULT_LINE_LOSSES_PWL,
    DEFAULT_LOSS_TANGENTS,
    DEFAULT_SINGLE_TRAMO_SEGMENTS,
    LineWriter,
    loss_segments_for,
    parse_loss_tangents,
    parse_single_tramo_segments,
)
from plp2gtopt.main import build_options, make_parser

TSF = "tangent_signed_flow"


def _line(number: int, name: str, *, lossy: bool, tramos: int, r: float = 2.0):
    return {
        "number": number,
        "name": name,
        "operational": 1,
        "bus_a": 1,
        "bus_b": number + 1,
        "voltage": 220.0,
        "r": r,
        "x": 10.0,
        "tmax_ab": 150.0,
        "tmax_ba": 120.0,
        "mod_perdidas": lossy,
        "num_sections": tramos,
    }


class _MockLineParser:  # pylint: disable=too-few-public-methods
    loss_allocation_mode = "split"

    def __init__(self, data, fperdtram: bool = True):
        self._data = data
        self.loss_modeling_enabled = fperdtram

    def get_all(self):
        return self._data


def _writer(tmp_path: Path, data, *, mode=TSF, fperdtram=True, **extra):
    parser: typing.Any = _MockLineParser(data, fperdtram)
    options: dict = {"output_dir": tmp_path, "model_options": {}, **extra}
    if mode is not None:
        options["model_options"]["line_losses_mode"] = mode
    return LineWriter(parser, options=options)


@pytest.mark.parametrize(
    ("mode", "spec", "tramos", "expected"),
    [
        (TSF, "tramos", 3, 3),
        (TSF, "tramos", 5, 5),
        (TSF, "double", 3, 6),
        (TSF, 8, 3, 8),
        ("piecewise_direct", "tramos", 3, 3),
        ("piecewise_direct", "double", 3, 3),
        ("piecewise_direct", 8, 3, 3),
        (None, "double", 4, 4),
        ("bidirectional", "tramos", 2, 2),
    ],
)
def test_loss_segments_for(mode, spec, tramos, expected):
    """Only tangent_signed_flow re-maps the count; others keep Num.Tramos."""
    assert loss_segments_for(mode, tramos, spec) == expected


def test_parse_loss_tangents_valid():
    """Symbolic policies (case-insensitive) and integers >= 2 are accepted."""
    assert parse_loss_tangents("tramos") == "tramos"
    assert parse_loss_tangents(" DOUBLE ") == "double"
    assert parse_loss_tangents("6") == 6
    assert parse_loss_tangents("2") == 2


@pytest.mark.parametrize("bad", ["1", "0", "-3", "many", "3.5", ""])
def test_parse_loss_tangents_invalid(bad):
    """Integers < 2 and unknown words are rejected with ArgumentTypeError."""
    with pytest.raises(argparse.ArgumentTypeError):
        parse_loss_tangents(bad)


def test_default_k8_on_every_lossy_line(tmp_path):
    """Default policy: K = 8 (4 per direction) on every lossy line,
    whatever its PLP Num.Tramos (paired with line_losses_pwl = centered)."""
    data = [
        _line(1, "a", lossy=True, tramos=3),
        _line(2, "b", lossy=True, tramos=5),
        _line(3, "c", lossy=True, tramos=1),
    ]
    out = {ln["name"]: ln for ln in _writer(tmp_path, data).to_json_array()}
    assert out["a"]["loss_segments"] == 8
    assert out["b"]["loss_segments"] == 8
    # Num.Tramos = 1 -> --single-tramo-segments (default K = 8 (4 per
    # direction)) instead of PLP's single-tramo secant; losses on.
    assert out["c"]["loss_segments"] == DEFAULT_SINGLE_TRAMO_SEGMENTS == 8
    assert all(ln["use_line_losses"] is True for ln in out.values())
    assert DEFAULT_LOSS_TANGENTS == 8


def test_double_gives_k_twice_tramos(tmp_path):
    """'double' (the previous default): K = 2 x PLP Num.Tramos, one tangent
    per PLP tramo per flow direction, per line (counts may differ)."""
    data = [
        _line(1, "a", lossy=True, tramos=3),
        _line(2, "b", lossy=True, tramos=5),
    ]
    out = {
        ln["name"]: ln
        for ln in _writer(tmp_path, data, loss_tangents="double").to_json_array()
    }
    assert out["a"]["loss_segments"] == 6
    assert out["b"]["loss_segments"] == 10


def test_tramos_policy_gives_k_equal_tramos(tmp_path):
    """'tramos' -> K = Num.Tramos (the smallest LP)."""
    data = [_line(1, "a", lossy=True, tramos=3), _line(2, "b", lossy=True, tramos=5)]
    out = _writer(tmp_path, data, loss_tangents="tramos").to_json_array()
    assert [ln["loss_segments"] for ln in out] == [3, 5]


def test_double_policy_and_fixed_k(tmp_path):
    """'double' -> 2 x Num.Tramos; an integer -> that K on every PWL line."""
    data = [_line(1, "a", lossy=True, tramos=3), _line(2, "b", lossy=True, tramos=4)]
    dbl = _writer(tmp_path, data, loss_tangents="double").to_json_array()
    assert [ln["loss_segments"] for ln in dbl] == [6, 8]
    fixed = _writer(tmp_path, data, loss_tangents=4).to_json_array()
    assert [ln["loss_segments"] for ln in fixed] == [4, 4]


def test_piecewise_direct_keeps_tramos(tmp_path):
    """PLP-replication mode keeps the per-direction Num.Tramos verbatim."""
    data = [_line(1, "a", lossy=True, tramos=3)]
    out = _writer(
        tmp_path, data, mode="piecewise_direct", loss_tangents="double"
    ).to_json_array()
    assert out[0]["loss_segments"] == 3


def test_plp_lossless_lines_stay_lossless(tmp_path):
    """Mod.Perd. = F -> use_line_losses false and no loss_segments."""
    data = [
        _line(1, "lossy", lossy=True, tramos=3),
        _line(2, "nolossR", lossy=False, tramos=3, r=4.0),
        _line(3, "nolossR0", lossy=False, tramos=1, r=0.0),
    ]
    out = {ln["name"]: ln for ln in _writer(tmp_path, data).to_json_array()}
    assert out["lossy"]["use_line_losses"] is True
    for name in ("nolossR", "nolossR0"):
        assert out[name]["use_line_losses"] is False
        assert "loss_segments" not in out[name]


def test_global_fperdtram_false_disables_all(tmp_path):
    """FPerdTram = F (plpcnfli.dat header) -> every line lossless."""
    data = [_line(1, "a", lossy=True, tramos=3), _line(2, "b", lossy=True, tramos=2)]
    out = _writer(tmp_path, data, fperdtram=False).to_json_array()
    assert all(ln["use_line_losses"] is False for ln in out)
    assert all("loss_segments" not in ln for ln in out)


def test_parser_without_fperdtram_defaults_on(tmp_path):
    """A parser lacking loss_modeling_enabled keeps PLP's default (on)."""

    class _Bare:  # pylint: disable=too-few-public-methods
        loss_allocation_mode = "receiver"

        def get_all(self):
            return [_line(1, "a", lossy=True, tramos=3)]

    bare: typing.Any = _Bare()
    writer = LineWriter(
        bare,
        options={"output_dir": tmp_path, "model_options": {"line_losses_mode": TSF}},
    )
    out = writer.to_json_array()
    assert out[0]["use_line_losses"] is True
    assert out[0]["loss_segments"] == DEFAULT_LOSS_TANGENTS == 8


_CNFLI = """# plpcnfli.dat
# Num.Lineas   Modela Perdidas  Perd.en.ERM   Ang. de Ref.
         2          {fperd}             'M'         1000.d0
# Nombre  F.Max.A-B  F.Max.B-A  Barra A  Barra B  Tension  R  X  Mod.Perd.  Num.Tramos  Operativa
'L1'  150.0  150.0  1  2  220.0  2.000  10.000  T  3  T
'L2'  100.0  100.0  2  3  220.0  1.000  10.000  F  4  T
"""


@pytest.mark.parametrize(("fperd", "lossy_l1"), [("T", True), ("F", False)])
def test_real_parser_round_trip(tmp_path, fperd, lossy_l1):
    """plpcnfli.dat -> LineParser -> LineWriter honours both loss flags."""
    path = tmp_path / "plpcnfli.dat"
    path.write_text(_CNFLI.format(fperd=fperd), encoding="utf-8")
    parser = LineParser(path)
    parser.parse()
    writer = LineWriter(
        parser,
        options={"output_dir": tmp_path, "model_options": {"line_losses_mode": TSF}},
    )
    out = {ln["name"]: ln for ln in writer.to_json_array()}
    assert out["L1"]["use_line_losses"] is lossy_l1
    assert ("loss_segments" in out["L1"]) is lossy_l1
    if lossy_l1:
        assert out["L1"]["loss_segments"] == DEFAULT_LOSS_TANGENTS
    assert out["L2"]["use_line_losses"] is False


def test_cli_loss_tangents_reaches_options():
    """--loss-tangents is parsed and threaded into the converter options."""
    parser = make_parser()
    args = parser.parse_args(["/tmp/plp_x", "--loss-tangents", "tramos"])
    assert args.loss_tangents == "tramos"
    assert build_options(args)["loss_tangents"] == "tramos"
    args = parser.parse_args(["/tmp/plp_x"])
    assert args.loss_tangents == 8
    assert build_options(args)["loss_tangents"] == 8
    args = parser.parse_args(["/tmp/plp_x", "--loss-tangents", "double"])
    assert build_options(args)["loss_tangents"] == "double"
    args = parser.parse_args(["/tmp/plp_x", "--loss-tangents", "7"])
    assert build_options(args)["loss_tangents"] == 7
    with pytest.raises(SystemExit):
        parser.parse_args(["/tmp/plp_x", "--loss-tangents", "1"])


@pytest.mark.parametrize(
    ("mode", "single", "expected"),
    [
        (TSF, 4, 4),
        (TSF, 8, 8),
        (TSF, 1, 1),
        # per-direction modes: K total -> ceil(K / 2) per direction
        ("piecewise", 6, 3),
        ("piecewise", 8, 4),
        ("piecewise", 7, 4),
        ("bidirectional", 8, 4),
        ("piecewise", 1, 1),
        (None, 8, 4),  # gtopt's default mode (adaptive) is per direction
        # PLP replication keeps PLP's single secant
        ("piecewise_direct", 4, 1),
    ],
)
def test_single_tramo_segments(tmp_path, mode, single, expected):
    """Num.Tramos = 1 lines: --single-tramo-segments, explicit always."""
    data = [
        _line(1, "one", lossy=True, tramos=1),
        _line(2, "three", lossy=True, tramos=3),
    ]
    out = {
        ln["name"]: ln
        for ln in _writer(
            tmp_path, data, mode=mode, single_tramo_segments=single
        ).to_json_array()
    }
    assert out["one"]["loss_segments"] == expected
    # Num.Tramos >= 2 lines are unaffected
    assert out["three"]["loss_segments"] == loss_segments_for(
        mode, 3, DEFAULT_LOSS_TANGENTS
    )


def test_parse_single_tramo_segments():
    """Integers >= 1 are accepted, anything else is rejected."""
    assert parse_single_tramo_segments("1") == 1
    assert parse_single_tramo_segments(" 8 ") == 8
    for bad in ("0", "-2", "x", "2.5"):
        with pytest.raises(argparse.ArgumentTypeError):
            parse_single_tramo_segments(bad)


def test_single_tramo_segments_cli_default_and_override():
    """The CLI default is 8 and --single-tramo-segments reaches the options."""
    parser = make_parser()
    args = parser.parse_args(["/tmp/plp_x"])
    assert build_options(args)["single_tramo_segments"] == 8
    args = parser.parse_args(["/tmp/plp_x", "--single-tramo-segments", "1"])
    assert build_options(args)["single_tramo_segments"] == 1
    with pytest.raises(SystemExit):
        parser.parse_args(["/tmp/plp_x", "--single-tramo-segments", "0"])


def test_single_tramo_default_8_total_same_as_other_lines(tmp_path):
    """CLI defaults: a Num.Tramos = 1 line gets K = 8 (4 per direction) in
    total, the same K as a Num.Tramos >= 2 line (design decision)."""
    opts = build_options(make_parser().parse_args(["/tmp/plp_x"]))
    assert opts["model_options"]["line_losses_mode"] == TSF
    data = [
        _line(1, "one", lossy=True, tramos=1),
        _line(2, "three", lossy=True, tramos=3),
    ]
    out = {
        ln["name"]: ln
        for ln in _writer(
            tmp_path,
            data,
            single_tramo_segments=opts["single_tramo_segments"],
            loss_tangents=opts["loss_tangents"],
        ).to_json_array()
    }
    # tangent_signed_flow: loss_segments counts pieces in total.
    assert out["one"]["loss_segments"] == 8
    assert out["one"]["loss_segments"] == out["three"]["loss_segments"]
    # 4 per direction under a per-direction mode.
    per_dir = {
        ln["name"]: ln
        for ln in _writer(
            tmp_path,
            data,
            mode="piecewise",
            single_tramo_segments=opts["single_tramo_segments"],
        ).to_json_array()
    }
    assert per_dir["one"]["loss_segments"] == 4


def test_cli_help_states_total_and_per_direction():
    """Each count option's help says whether K is total or per direction."""
    text = " ".join(make_parser().format_help().split())
    for flag in ("--loss-tangents", "--single-tramo-segments"):
        start = text.rindex(flag + " ")
        assert "K = 8 (4 per direction)" in text[start : start + 900], flag
    start = text.rindex("--loss-secant-segments ")
    assert "PER DIRECTION" in text[start : start + 900]


def test_cli_line_losses_pwl_default_centered():
    """Generated cases default to line_losses_pwl = centered under TSF."""
    parser = make_parser()
    opts = build_options(parser.parse_args(["/tmp/plp_x"]))
    assert opts["model_options"]["line_losses_mode"] == TSF
    assert opts["model_options"]["line_losses_pwl"] == DEFAULT_LINE_LOSSES_PWL
    assert DEFAULT_LINE_LOSSES_PWL == "centered"


@pytest.mark.parametrize("pwl", ["tangent", "secant", "centered"])
def test_cli_line_losses_pwl_choices(pwl):
    """Every PWL shape is reachable; the old LP is tangent + double."""
    parser = make_parser()
    args = parser.parse_args(
        ["/tmp/plp_x", "--line-losses-pwl", pwl, "--loss-tangents", "double"]
    )
    opts = build_options(args)
    assert opts["model_options"]["line_losses_pwl"] == pwl
    assert opts["loss_tangents"] == "double"


def test_cli_line_losses_pwl_rejects_unknown():
    with pytest.raises(SystemExit):
        make_parser().parse_args(["/tmp/plp_x", "--line-losses-pwl", "lower"])


@pytest.mark.parametrize(
    "argv",
    [
        ["--line-losses-mode", "piecewise_direct"],
        ["--line-losses-mode", "piecewise"],
        ["--plp-legacy"],
    ],
)
def test_cli_line_losses_pwl_only_under_tsf(argv):
    """Other loss modes ignore the PWL shape, so it is not emitted."""
    opts = build_options(make_parser().parse_args(["/tmp/plp_x", *argv]))
    assert "line_losses_pwl" not in opts["model_options"]
