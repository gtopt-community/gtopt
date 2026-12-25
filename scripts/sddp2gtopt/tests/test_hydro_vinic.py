"""``chidro`` ``VInic`` is read per its ``tini`` type in the ``.dat`` parser.

PSR ``chidro`` ``VInic`` is per-unit of the useful volume unless the
``tini`` column says 1 (elevation [m], read on the cota–vol curve).  The
IEEE DataPort "Brazilian Generation Expansion Planning Data" lists carry no
``tini`` column and give fractions (TUCURUI ``VInic`` 0.8861), which the
parser used to interpolate as an elevation of 0.89 m — clamping the initial
volume to ``VMin``.  The Guatemalan AMM files carry ``tini`` = 1 and real
elevations, which must keep working.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from sddp2gtopt.dat_parsers import HydroParser

# Columns of the real PSR header (0-based starts of each label).
_HEADER_HEAD = (
    " NUM ...Nombre... .PV. .VAA .TAA #Uni Tipo ....Pot .FPMed. .QMin.. "
    ".QMax.. .VMin.. .VMax.. .VInic."
)
_COTA = ((371, 378, 379, 386), (387, 394, 395, 402), (403, 410, 411, 418))


def _row(  # noqa: PLR0913  # pylint: disable=too-many-arguments
    vmin: float,
    vmax: float,
    vinic: float,
    curve: list[tuple[float, float]],
    tini: int | None,
    *,
    width: int = 520,
) -> str:
    buf = [" "] * width

    def put_right(val: object, end: int) -> None:
        s = f"{val}"
        buf[end - len(s) : end] = list(s)

    put_right(275, 4)
    buf[5:12] = list("TUCURUI")
    put_right(8535.0, 50)
    put_right(0.506316, 58)
    put_right(14626.0, 74)
    put_right(vmin, 82)
    put_right(vmax, 90)
    put_right(vinic, 98)
    for (c0, c1, v0, v1), (cota, vol) in zip(_COTA, curve):
        put_right(cota, c1)
        put_right(vol, v1)
        del c0, v0
    if tini is not None:
        put_right(tini, 515)
    return "".join(buf).rstrip() + "\n"


def _header(with_tini: bool) -> str:
    buf = list(_HEADER_HEAD.ljust(520))
    labels = {371: ".Cota1.", 379: ".Vol1..", 387: ".Cota2.", 395: ".Vol2.."}
    labels.update({403: ".Cota3.", 411: ".Vol3.."})
    if with_tini:
        labels[511] = "tini"
    for pos, lab in labels.items():
        buf[pos : pos + len(lab)] = list(lab)
    return "".join(buf).rstrip() + "\n"


_CURVE = [(51.0, 11293.0), (63.3248, 25716.3), (73.4, 50275.0)]


def _parse(tmp_path: Path, text: str) -> float:
    path = tmp_path / "chidro.dat"
    path.write_text(text, encoding="latin-1")
    plants = HydroParser(path).parse()
    assert len(plants) == 1
    return plants[0].eini


def test_vinic_without_tini_is_per_unit_of_useful_volume(tmp_path: Path) -> None:
    """DataPort Brazil: no ``tini`` column, VInic 0.8861 is a fraction."""
    eini = _parse(
        tmp_path, _header(False) + _row(11293.0, 50275.0, 0.8861, _CURVE, None)
    )
    assert eini == pytest.approx(11293.0 + 0.8861 * (50275.0 - 11293.0))
    assert eini > 11293.0  # was clamped to VMin before the fix


def test_vinic_tini_zero_is_per_unit(tmp_path: Path) -> None:
    eini = _parse(tmp_path, _header(True) + _row(11293.0, 50275.0, 0.5, _CURVE, 0))
    assert eini == pytest.approx(11293.0 + 0.5 * (50275.0 - 11293.0))


def test_vinic_tini_one_is_elevation_on_cota_curve(tmp_path: Path) -> None:
    """Guatemala AMM: ``tini`` = 1, VInic an elevation in metres."""
    eini = _parse(tmp_path, _header(True) + _row(11293.0, 50275.0, 68.3624, _CURVE, 1))
    # 68.3624 m is halfway between 63.3248 m and 73.4 m on the curve.
    assert eini == pytest.approx(0.5 * (25716.3 + 50275.0), rel=1e-4)


def test_vinic_tini_one_bang_header(tmp_path: Path) -> None:
    """A ``!``-led header still exposes the ``tini`` column."""
    hdr = "!" + _header(True)[1:]
    eini = _parse(tmp_path, hdr + _row(11293.0, 50275.0, 73.4, _CURVE, 1))
    assert eini == pytest.approx(50275.0)


def test_vinic_per_unit_is_clamped(tmp_path: Path) -> None:
    assert _parse(tmp_path, _header(False) + _row(10.0, 110.0, 1.7, _CURVE, None)) == (
        pytest.approx(110.0)
    )
