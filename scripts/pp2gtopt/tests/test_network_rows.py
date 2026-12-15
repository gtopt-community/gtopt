"""pp2gtopt writes the network fingerprint rows of its SOURCE network.

``diff_network_rows`` of those rows and of the case gtopt reads
(``planning_network_rows``) is empty with ``--ac`` (every AC datum kept).
"""

import json
from pathlib import Path

import pandapower.networks as pn
import pytest

from gtopt_check_fingerprint._network import diff_network_rows, load_network_rows
from gtopt_check_fingerprint._planning_rows import planning_network_rows
from pp2gtopt.convert import convert, load_network
from pp2gtopt.network_rows import source_network_rows

_FIXTURES = Path(__file__).parent / "fixtures"


def _diff(tmp_path: Path, net, ac: bool = True) -> list:
    out = tmp_path / "c.json"
    convert(out, net=net, name="c", solver_type="monolithic", ac=ac)
    src = load_network_rows(tmp_path / "c.network_rows.json").rows
    case = planning_network_rows(json.loads(out.read_text()))
    assert len(src) == len(case)
    return diff_network_rows(src, case, rel_tol=1e-8, abs_tol=1e-12)


@pytest.mark.parametrize("case", ["pglib_opf_case30_ieee.m", "p5_mini.m"])
def test_matpower_source_rows_same(tmp_path: Path, case: str) -> None:
    pytest.importorskip("matpowercaseframes")
    assert not _diff(tmp_path, load_network(_FIXTURES / case))


def test_pandapower_source_rows_same(tmp_path: Path) -> None:
    # pandapower's own case9 (to_ppc path: lines with c_nf, no trafos)
    assert not _diff(tmp_path, pn.case9())


def test_dc_case_drops_ac_data(tmp_path: Path) -> None:
    """Without --ac the case has no bus kV / charging: the diff says so."""
    pytest.importorskip("matpowercaseframes")
    fields = {
        d.field
        for d in _diff(tmp_path, load_network(_FIXTURES / "p5_mini.m"), ac=False)
    }
    assert {"kv", "b"} <= fields


def test_dropped_branch_is_warned(caplog: pytest.LogCaptureFixture) -> None:
    net = pn.case9()
    with caplog.at_level("WARNING"):
        rows = source_network_rows(net, [("line", 0)])
    assert sum(r.kind == "ac" for r in rows) == 1
    assert "8 in-service source branch(es)" in caplog.text
