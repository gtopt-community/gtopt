# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cross-converter consistency.

Every forward converter is run on its tiny synthetic (or vendored public)
input, and the planning it produces must

* use only keys of gtopt's C++ JSON contract (no unknown, deprecated or
  naming-dialect keys): :func:`gtopt_shared.json_contracts.find_schema_problems`;
* respect the unit-commitment ``pmin`` convention (a committed unit's
  minimum stable output on ``Commitment.pmin``, never a positive
  ``Generator.pmin``): :func:`gtopt_shared.system_builder.committed_pmin_violations`;
* carry a non-empty system and simulation skeleton.

The converters that need a subprocess (``plp2gtopt``, ``sddp2gtopt``,
``plexos2gtopt``) run as ``python -m``; the others are called in-process.
"""

from __future__ import annotations

import json
from collections.abc import Callable
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.json_contracts import find_schema_problems
from gtopt_shared.system_builder import committed_pmin_violations
from gtopt_shared.testing.roundtrip import run_module

SCRIPTS = Path(__file__).resolve().parents[2]
REPO = SCRIPTS.parent

Builder = Callable[[Path], dict[str, Any]]


def _load(path: Path) -> dict[str, Any]:
    data: dict[str, Any] = json.loads(path.read_text(encoding="utf-8"))
    return data


def _run(module: str, *args: str | Path) -> None:
    proc = run_module(module, *args)
    assert proc.returncode == 0, f"{module} failed:\n{proc.stderr[-3000:]}"


# -- one builder per converter -------------------------------------------------


def _plp(tmp: Path) -> dict[str, Any]:
    case_json = tmp / "plp.json"
    _run(
        "plp2gtopt",
        "-i",
        SCRIPTS / "cases" / "plp_min_2bus",
        "-o",
        tmp / "plp",
        "-f",
        case_json,
    )
    return _load(case_json)


def _sddp(tmp: Path) -> dict[str, Any]:
    out = tmp / "sddp"
    _run("sddp2gtopt", "-i", SCRIPTS / "sddp2gtopt" / "tests" / "data" / "case_min",
         "-o", out)  # fmt: skip
    return _load(out / "sddp.json")


def _plexos(tmp: Path) -> dict[str, Any]:
    out = tmp / "p118"
    bundle = SCRIPTS / "plexos2gtopt" / "tests" / "data" / "plexos_coad"
    _run(
        "plexos2gtopt",
        bundle / "118-Bus.xml.xz",
        "-o",
        out,
        "--horizon-mode",
        "plexos",
        "--block-layout",
        "1",
        "--line-losses-mode",
        "none",
    )
    return _load(out / "118-Bus.json")


def _pp(tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    import pandapower.networks as pn

    # pylint: disable-next=import-outside-toplevel
    from pp2gtopt.convert import convert

    return convert(tmp / "case9.json", net=pn.case9(), name="case9")


def _psse(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from psse2gtopt.gtopt_writer import build_planning
    from psse2gtopt.raw_parser import parse_raw  # pylint: disable=C0415

    raw = SCRIPTS / "psse2gtopt" / "tests" / "data" / "ieee14.raw"
    return build_planning(parse_raw(raw), name="ieee14")


def _pf(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from pf2gtopt.dgs_reader import read_dgs
    from pf2gtopt.gtopt_writer import WriterOptions, build_planning  # pylint: disable=C0415
    from pf2gtopt.network import extract_network  # pylint: disable=C0415

    dgs = SCRIPTS / "pf2gtopt" / "tests" / "data" / "synthetic.dgs"
    return build_planning(
        extract_network(read_dgs(dgs)), WriterOptions(name="synthetic")
    )[0]


def _opendss(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from opendss2gtopt.convert import build_planning
    from opendss2gtopt.dss_parser import parse_dss  # pylint: disable=C0415
    from opendss2gtopt.network import build_network  # pylint: disable=C0415

    dss = SCRIPTS / "opendss2gtopt" / "tests" / "data" / "tiny_feeder.dss"
    return build_planning(build_network(parse_dss(dss)), name="tiny")


def _gasnet(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from gasnet2gtopt.common import BuildOptions
    from gasnet2gtopt.native import build_native  # pylint: disable=C0415

    desc = _load(SCRIPTS / "gasnet2gtopt" / "cases" / "tiny_plant.gasnet.json")
    planning, _meta = build_native(desc, BuildOptions())
    return planning


def _cucdata(tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from cucdata2gtopt._converter import CaseOptions, build_case
    from cucdata2gtopt._reader import read_workbook  # pylint: disable=C0415
    from cucdata2gtopt.tests._synthetic import make_workbook  # pylint: disable=C0415

    data = read_workbook(make_workbook(tmp / "CUC_test.xlsx"))
    return build_case(data, CaseOptions(system=39))


def _tcheby(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from tcheby2gtopt.convert import convert
    from tcheby2gtopt.library import caso2emb_system  # pylint: disable=C0415
    from tcheby2gtopt.timegrid import TimeGrid  # pylint: disable=C0415

    sysm, sim = caso2emb_system()
    return convert(sysm, TimeGrid("point", sim.stages, nodes=24), sim).planning


def _almeida(tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from almeida2gtopt.convert import convert
    from almeida2gtopt.reader import read_inflows, read_system  # pylint: disable=C0415
    from almeida2gtopt.tests.conftest import (  # pylint: disable=C0415
        SYSTEM_M3S,
        inflow_text,
    )

    (tmp / "TOY2.txt").write_bytes(SYSTEM_M3S.encode("latin-1"))
    (tmp / "inflows_TOY2.txt").write_text(inflow_text(), encoding="utf-8")
    sysm = read_system(tmp / "TOY2.txt")
    return convert(sysm, read_inflows(tmp / "inflows_TOY2.txt")).planning


def _sienna_reserves(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from sienna2gtopt._reserves import build_reserves

    return build_reserves(_load(REPO / "tools" / "sienna_goldens" / "reserves_uc.json"))


def _rts(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from rtsgmlc2gtopt._converter import Conversion, RtsGen, to_gtopt_json

    gen = RtsGen(
        name="g",
        bus_id=1,
        unit_type="CT",
        fuel_kind="Gas",
        pmax=10.0,
        pmin=0.0,
        vom=1.0,
        fuel_price_per_mmbtu=1.055,
        heat_rate_gj_per_mwh=2.0,
        combustion_tco2_per_gj=0.05,
        pollutant_combustion={"co2": 0.05},
    )
    conv = Conversion(
        day=1,
        n_hours=2,
        bus_count=1,
        gen_count=1,
        line_count=0,
        total_load_mw=[3.0, 5.0],
        generators=[gen],
    )
    return to_gtopt_json(conv)


def _nrel118(tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from nrel2gtopt._converter import build_case, convert
    from nrel2gtopt.tests.test_converter import (  # pylint: disable=C0415
        write_mini_dataset,
    )

    conversion = convert(write_mini_dataset(tmp / "cache"), hours=(0, 24))
    planning, _summary = build_case(conversion, tmp / "nrel" / "nrel.json")
    return planning


def _mpdist(_tmp: Path) -> dict[str, Any]:
    # pylint: disable-next=import-outside-toplevel
    from mpdist2gtopt.build import build_planning
    from mpdist2gtopt.matpower import parse_case  # pylint: disable=C0415
    from mpdist2gtopt.tests.conftest import ring_text  # pylint: disable=C0415

    return build_planning(parse_case(ring_text(), "ring"))


CONVERTERS: dict[str, Builder] = {
    "plp2gtopt": _plp,
    "sddp2gtopt": _sddp,
    "plexos2gtopt": _plexos,
    "pp2gtopt": _pp,
    "psse2gtopt": _psse,
    "pf2gtopt": _pf,
    "opendss2gtopt": _opendss,
    "gasnet2gtopt": _gasnet,
    "cucdata2gtopt": _cucdata,
    "tcheby2gtopt": _tcheby,
    "almeida2gtopt": _almeida,
    "mpdist2gtopt": _mpdist,
    "sienna2gtopt": _sienna_reserves,
    "rtsgmlc2gtopt": _rts,
    "nrel2gtopt": _nrel118,
}


@pytest.fixture(name="planning", params=sorted(CONVERTERS), scope="module")
def fixture_planning(
    request: pytest.FixtureRequest, tmp_path_factory: pytest.TempPathFactory
) -> dict[str, Any]:
    name = str(request.param)
    return CONVERTERS[name](tmp_path_factory.mktemp(name))


def test_output_uses_only_contract_keys(planning: dict[str, Any]) -> None:
    # Round-trip through JSON so numpy scalars etc. are plain values.
    problems = find_schema_problems(json.loads(json.dumps(planning, default=str)))
    assert not problems, "\n".join(str(p) for p in problems)


def test_commitment_pmin_on_commitment(planning: dict[str, Any]) -> None:
    system = planning.get("system", {})
    assert not committed_pmin_violations(
        system.get("generator_array", []) or [],
        system.get("commitment_array", []) or [],
    )


def test_has_system_and_simulation(planning: dict[str, Any]) -> None:
    assert planning.get("system"), "empty system"
    sim = planning.get("simulation", {})
    assert sim.get("block_array"), "no blocks"
    assert sim.get("stage_array"), "no stages"
