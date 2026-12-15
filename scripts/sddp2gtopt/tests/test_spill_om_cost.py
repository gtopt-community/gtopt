# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""sddp2gtopt writes ``model_options.spill_om_cost`` (default 0.1 USD/hm3)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from sddp2gtopt import main as main_mod
from sddp2gtopt.sddp2gtopt import convert_sddp_case
from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

_DATA = Path(__file__).parent / "data"


def _expected(value: float | None) -> float:
    return 0.1 if value is None else value


@pytest.mark.parametrize("value", [None, 0.5, 0.0])
def test_block_case_model_options(value: float | None) -> None:
    planning, _sink = build_sddp_planning(
        load_sddp_block_case(_DATA / "sddp_block_case"),
        name="t",
        spill_om_cost=value,
    )
    mo = planning["options"]["model_options"]
    assert mo["spill_om_cost"] == pytest.approx(_expected(value))


@pytest.mark.parametrize("value", [None, 0.0])
def test_psrclasses_case_json(tmp_path: Path, value: float | None) -> None:
    out = tmp_path / "case0"
    out.mkdir()
    opts = {
        "input_dir": _DATA / "case0",
        "output_dir": out,
        "output_file": out / "case0.json",
        "name": "case0",
        "spill_om_cost": value,
    }
    convert_sddp_case(opts)
    mo = json.loads(opts["output_file"].read_text())["options"]["model_options"]
    assert mo["spill_om_cost"] == pytest.approx(_expected(value))


@pytest.mark.parametrize(
    ("flags", "expected"), [([], 0.1), (["--spill-om-cost", "0"], 0.0)]
)
def test_cli_threads_flag(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    flags: list[str],
    expected: float,
) -> None:
    seen: list[dict] = []
    monkeypatch.setattr(main_mod, "convert_sddp_case", lambda o: seen.append(o) or 0)
    main_mod.main(["-i", str(tmp_path), *flags])
    assert seen[0]["spill_om_cost"] == pytest.approx(expected)


@pytest.mark.integration
def test_block_case_cli_end_to_end(tmp_path: Path) -> None:
    out = tmp_path / "out"
    main_mod.main(
        [str(_DATA / "sddp_block_case"), "-o", str(out), "--spill-om-cost", "0.3"]
    )
    mo = json.loads((out / "out.json").read_text())["options"]["model_options"]
    assert mo["spill_om_cost"] == pytest.approx(0.3)
