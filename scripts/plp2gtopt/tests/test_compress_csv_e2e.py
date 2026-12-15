# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: plp2gtopt ``--compress-csv`` writes CSV tables that gtopt
reads, with the same solution as plain CSV.

``plp_hydro_4b`` (SDDP, 3 hydrologies, apertures) is converted with
``-F csv`` three times: ``never`` (plain ``.csv``), ``auto`` (the default:
>= 4 KiB tables as ``.csv.zst``; this case's tables are all smaller, so
it must equal ``never`` byte for byte) and ``always`` (every table
``.csv.zst``, aperture tables included).  The compiled gtopt (HiGHS)
solves each and the costs and generation must agree.
"""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pytest

from gtopt_shared import output_reader as orr
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from plp2gtopt.plp2gtopt import convert_plp_case

_CASE = Path(__file__).parent.parent.parent / "cases" / "plp_hydro_4b"

_NEEDS_GTOPT = pytest.mark.skipif(
    gtopt_binary() is None, reason="compiled gtopt not available (set GTOPT_BIN)"
)


def _convert(tmp_path: Path, mode: str) -> Path:
    out = tmp_path / mode / "hydro_4b"
    out.mkdir(parents=True)
    opts = {
        "input_dir": _CASE,
        "output_dir": out,
        "output_file": out / "hydro_4b.json",
        "hydrologies": "1,2,3",
        "method": "sddp",
        "num_apertures": "3",
        "last_stage": -1,
        "last_time": -1,
        "output_format": "csv",
        "input_format": "csv",
        "compress_csv": mode,
        "model_options": {"use_kirchhoff": False, "use_single_bus": False},
    }
    convert_plp_case(opts)
    return opts["output_file"]


def _tables(case_dir: Path) -> dict[str, str]:
    """``relative path -> codec`` of the case's CSV tables."""
    return {
        str(p.relative_to(case_dir)): ("zst" if p.name.endswith(".zst") else "csv")
        for p in sorted(case_dir.rglob("*.csv*"))
        if p.parent != case_dir and "results" not in p.parts
    }


def _generation(out: Path) -> pa.Table:
    table = orr.open_results(out).read("Generator/generation_sol")
    assert table is not None
    keys = [
        k
        for k in ("scene", "phase", "scenario", "stage", "block", "uid")
        if k in table.column_names
    ]
    return table.sort_by([(k, "ascending") for k in keys])


def test_never_writes_plain_tables(tmp_path: Path) -> None:
    case = _convert(tmp_path, "never")
    codecs = _tables(case.parent)
    assert codecs
    assert set(codecs.values()) == {"csv"}


def test_always_compresses_every_table_including_apertures(tmp_path: Path) -> None:
    case = _convert(tmp_path, "always")
    codecs = _tables(case.parent)
    assert set(codecs.values()) == {"zst"}
    assert any(k.startswith("Flow/") for k in codecs)


def test_auto_keeps_small_tables_plain(tmp_path: Path) -> None:
    auto = _tables(_convert(tmp_path, "auto").parent)
    never = _tables(_convert(tmp_path, "never").parent)
    assert auto == never


@_NEEDS_GTOPT
@pytest.mark.integration
@pytest.mark.parametrize("mode", ["auto", "always"])
def test_same_solution_as_plain_csv(tmp_path: Path, mode: str) -> None:
    gtopt = gtopt_binary()
    assert gtopt is not None
    plain = _convert(tmp_path, "never")
    packed = _convert(tmp_path, mode)
    sets = ("solver_options.deterministic_parallel=true",)
    cost_plain = solve_cost(gtopt, plain, tmp_path / "out_never", sets=sets)
    cost_packed = solve_cost(gtopt, packed, tmp_path / f"out_{mode}", sets=sets)
    assert cost_packed == pytest.approx(cost_plain, rel=1e-9)
    gen_plain = _generation(tmp_path / "out_never")
    gen_packed = _generation(tmp_path / f"out_{mode}")
    assert gen_packed.num_rows == gen_plain.num_rows > 0
    assert gen_packed.column("value").to_pylist() == pytest.approx(
        gen_plain.column("value").to_pylist(), rel=1e-9, abs=1e-9
    )
