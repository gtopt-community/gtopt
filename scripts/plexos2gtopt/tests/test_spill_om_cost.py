# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plexos2gtopt writes ``model_options.spill_om_cost`` (default 0.1 USD/hm3)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from plexos2gtopt import aemo_isp as isp_mod
from plexos2gtopt import aemo_isp_expansion as exp
from plexos2gtopt import main as main_module
from plexos2gtopt.entities import BundleSpec, PlexosCase
from plexos2gtopt.gtopt_writer import build_options, build_planning, write_planning
from plexos2gtopt.main import make_parser
from plexos2gtopt.tests.test_cli_and_loader import _make_dir_bundle


def test_build_options_default_and_override() -> None:
    bundle = BundleSpec(bundle_name="b")
    mo = build_options(bundle)["model_options"]
    assert mo["spill_om_cost"] == pytest.approx(0.1)
    mo = build_options(bundle, spill_om_cost=0.0)["model_options"]
    assert mo["spill_om_cost"] == 0.0


@pytest.mark.parametrize("value", [None, 0.5, 0.0])
def test_generated_json(tmp_path: Path, value: float | None) -> None:
    case = PlexosCase(bundle=BundleSpec(bundle_name="b"))
    planning = build_planning(case, name="b", spill_om_cost=value)
    path = tmp_path / "b.json"
    write_planning(planning, path)
    mo = json.loads(path.read_text())["options"]["model_options"]
    assert mo["spill_om_cost"] == pytest.approx(0.1 if value is None else value)


def test_parser_flag() -> None:
    parser = make_parser()
    assert parser.parse_args(["-i", "x"]).spill_om_cost == pytest.approx(0.1)
    args = parser.parse_args(["-i", "x", "--spill-om-cost", "0"])
    assert args.spill_om_cost == 0.0
    with pytest.raises(SystemExit):
        parser.parse_args(["-i", "x", "--spill-om-cost", "-1"])


@pytest.mark.parametrize(
    ("flags", "expected"), [([], 0.1), (["--spill-om-cost", "0.3"], 0.3)]
)
def test_main_threads_flag_to_options(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    flags: list[str],
    expected: float,
) -> None:
    seen: list[dict] = []

    def _fake(opts: dict) -> int:
        seen.append(opts)
        return 0

    monkeypatch.setattr(main_module, "convert_plexos_bundle", _fake)
    main_module.main([str(_make_dir_bundle(tmp_path)), *flags])
    assert seen[0]["spill_om_cost"] == pytest.approx(expected)


def test_aemo_isp_parsers() -> None:
    # pylint: disable=protected-access
    args = isp_mod._parse_args(["x.xml", "-s", "2027-01-18", "-o", "o"])
    assert args.spill_om_cost == pytest.approx(0.1)
    args = exp._parse_args(["x.xml", "-o", "o", "--spill-om-cost", "0"])
    assert args.spill_om_cost == 0.0
