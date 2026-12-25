"""Unit tests for ``ManqecoParser`` (``plpmanqeco.dat``)."""

from pathlib import Path

import numpy as np
import pytest

from ..manqeco_parser import ManqecoParser

# Layout of the CEN Oct-2026 file (PLP202610_mensual.zip → IPLP.zip),
# trimmed to a few stages; two centrals, one with three upstream inflows.
_TWO = """# Archivo de Caudales Ecologicos
# Numero Centrales con caudal ecologicos
2
# Nombre de central con caudal ecologico
'PALMUCHO'
    # Numero caudales aguas arriba, numero de etapas con restriccion
    1   3
    # Nombres caudales naturales aguas arriba
    'RALCO'
    # Etapa, Caudal minimo [m3/s]
    1   27.10
    2   27.10
    3   27.10
# Nombre de central con caudal ecologico
'ANGOSTURA'
    # Numero caudales aguas arriba, numero de etapas con restriccion
    3   2
    # Nombres caudales naturales aguas arriba
    'RALCO'
    'PANGUE'
    'ANGOSTURA'
    # Etapa, Caudal minimo [m3/s]
    4   90.00
    6   85.50
"""


def _parse(tmp_path: Path, text: str) -> ManqecoParser:
    path = tmp_path / "plpmanqeco.dat"
    path.write_text(text, encoding="ascii")
    parser = ManqecoParser(path)
    parser.parse()
    return parser


def test_parses_centrals_upstream_and_stages(tmp_path: Path) -> None:
    parser = _parse(tmp_path, _TWO)
    assert parser.num_eco_flows == 2
    palmucho = parser.get_eco_flow_by_name("PALMUCHO")
    assert palmucho is not None
    assert palmucho["upstream"] == ["RALCO"]
    np.testing.assert_array_equal(palmucho["stage"], [1, 2, 3])
    np.testing.assert_allclose(palmucho["qmin"], [27.1, 27.1, 27.1])
    angostura = parser.get_eco_flow_by_name("ANGOSTURA")
    assert angostura is not None
    assert angostura["upstream"] == ["RALCO", "PANGUE", "ANGOSTURA"]
    # a partial stage list: only the listed stages carry a minimum
    np.testing.assert_array_equal(angostura["stage"], [4, 6])
    np.testing.assert_allclose(angostura["qmin"], [90.0, 85.5])
    assert angostura["stage"].dtype.kind == "i"
    assert angostura["qmin"].dtype == np.float64


def test_names_keep_case_and_unquote(tmp_path: Path) -> None:
    text = "1\n'B_LaMina'\n1 1\n\"B_LaMina\"\n1 1.5\n"
    parser = _parse(tmp_path, text)
    assert parser.num_eco_flows == 1
    entry = parser.eco_flows[0]
    assert entry["name"] == "B_LaMina"
    assert entry["upstream"] == ["B_LaMina"]
    assert parser.get_eco_flow_by_name("b_lamina") is None


def test_zero_stages_and_zero_upstream(tmp_path: Path) -> None:
    parser = _parse(tmp_path, "1\n'X'\n0 0\n")
    assert parser.num_eco_flows == 1
    entry = parser.eco_flows[0]
    assert entry["upstream"] == []
    assert entry["stage"].size == 0
    assert entry["qmin"].size == 0


def test_zero_centrals(tmp_path: Path) -> None:
    parser = _parse(tmp_path, "# nothing\n0\n")
    assert parser.num_eco_flows == 0


@pytest.mark.parametrize(
    ("text", "match"),
    [
        ("# only comments\n", "empty"),
        ("1\n'X'\n1\n", "NUp NEta"),
        ("1\n'X'\n1 1\n'UP'\n1 -2.0\n", "negative"),
        ("1\n'X'\n2 1\n'UP'\n", "truncated"),
        ("2\n'X'\n0 0\n", "truncated"),
        ("1\n'X'\n0 2\n1 5.0\n", "truncated: 1 of 2"),
    ],
)
def test_malformed_files_raise(tmp_path: Path, text: str, match: str) -> None:
    path = tmp_path / "plpmanqeco.dat"
    path.write_text(text, encoding="ascii")
    with pytest.raises(ValueError, match=match):
        ManqecoParser(path).parse()


def test_missing_file_raises(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError):
        ManqecoParser(tmp_path / "plpmanqeco.dat").parse()
