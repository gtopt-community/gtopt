"""Branch tests of :class:`plp2gtopt._writer_hydro.HydroMixin` helpers.

Small in-memory parser stand-ins drive the helpers through their
fallback / skip paths: cut water values with odd stage data, the default
water-fail value, the reservoir-name audit file, the water-rights
fragment, waterway anchors, hoya-intermedia stage means and the Maule
flow references.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

from plp2gtopt import _writer_hydro
from plp2gtopt.gtopt_writer import GTOptWriter


def _writer(parsed: dict[str, Any] | None = None) -> GTOptWriter:
    return GTOptWriter(SimpleNamespace(parsed_data=parsed or {}))  # type: ignore[arg-type]


class _Planos:
    def __init__(self, values: dict[str, float] | None) -> None:
        self.values = values

    def lower_bound_water_value_by_reservoir(
        self, num_scenarios: int | None = None
    ) -> dict[str, float]:
        assert num_scenarios is None
        if self.values is None:
            raise AttributeError("old fixture")
        return dict(self.values)


# ── _build_cut_water_values ───────────────────────────────────────────


def _cut_values(w: GTOptWriter) -> dict[str, float]:
    return w._build_cut_water_values()  # pylint: disable=protected-access


def test_cut_water_values_without_planos_or_helper() -> None:
    assert not _cut_values(_writer())
    assert not _cut_values(_writer({"planos_parser": _Planos(None)}))


@pytest.mark.parametrize(
    ("stages", "expected"),
    [
        ([{"discount_factor": 0.5}], 20.0),  # un-discounted: 10 / 0.5
        ([{"discount_factor": 1.0}], 10.0),
        ([{"discount_factor": 0.0}], 10.0),
        ([{"discount_factor": "n/a"}], 10.0),
        ([{"discount_factor": None}], 10.0),
        ([{}], 10.0),
    ],
)
def test_cut_water_values_simulation_discount(
    stages: list[dict[str, Any]], expected: float
) -> None:
    w = _writer({"planos_parser": _Planos({"LAJA": 10.0})})
    w.planning["simulation"]["stage_array"] = stages
    assert _cut_values(w) == {"LAJA": pytest.approx(expected)}


@pytest.mark.parametrize(
    ("stage_parser", "expected"),
    [
        (None, 10.0),  # no stage parser at all: raw values
        (SimpleNamespace(stages=[]), 10.0),  # parser without stages
        (SimpleNamespace(), 10.0),  # parser missing the attribute
        (SimpleNamespace(stages=[{"discount_factor": 0.25}]), 40.0),
    ],
)
def test_cut_water_values_stage_parser_fallback(
    stage_parser: Any, expected: float
) -> None:
    parsed: dict[str, Any] = {"planos_parser": _Planos({"LAJA": 10.0})}
    if stage_parser is not None:
        parsed["stage_parser"] = stage_parser
    w = _writer(parsed)
    w.planning["simulation"]["stage_array"] = []
    assert _cut_values(w) == {"LAJA": pytest.approx(expected)}


# ── apply_default_water_fail ───────────────────────────────────────────


def test_default_water_fail_non_positive_default(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(_writer_hydro, "default_water_fail_value", lambda _v: 0.0)
    w = _writer()
    rsv = [{"name": "A", "efin_cost": 5.0}, {"name": "B", "efin": 10.0}]
    w.planning["system"]["reservoir_array"] = rsv
    w.apply_default_water_fail()
    assert "efin_cost" not in rsv[1]


def test_default_water_fail_patches_only_unpriced_with_efin(
    caplog: pytest.LogCaptureFixture,
) -> None:
    w = _writer()
    rsv: list[dict[str, Any]] = [
        {"name": "A", "efin": 10.0, "efin_cost": 7.0},
        {"name": "B", "efin": 3.0},
        {"name": "C", "efin": 0.0},  # no terminal volume: free is fine
        {"name": "D", "efin": 2.0, "efin_cost": 0.0},  # zero price: patched
        {"name": "E", "efin": "big"},  # not a number: untouched
    ]
    w.planning["system"]["reservoir_array"] = rsv
    with caplog.at_level(logging.INFO):
        w.apply_default_water_fail()
    costs = {r["name"]: r.get("efin_cost") for r in rsv}
    assert costs["A"] == 7.0 and costs["B"] == costs["D"]
    assert costs["B"] is not None and costs["B"] >= 7.0
    assert costs["C"] is None and costs["E"] is None
    assert "applied to 2 un-priced reservoir(s)" in caplog.text


# ── reservoir names / water-rights fragment / anchors ─────────────────


def test_reservoir_names_with_audit_file(tmp_path: Path) -> None:
    w = _writer()
    w.planning["system"]["reservoir_array"] = [{"name": "LAJA"}, {"name": ""}]
    assert w._reservoir_names() == {"LAJA"}  # pylint: disable=protected-access
    assert w._reservoir_names(tmp_path) == {"LAJA"}  # pylint: disable=protected-access

    audit = tmp_path / "ror_promoted.json"
    audit.write_text(
        json.dumps({"promoted": [{"name": "ROR1"}, {"name": ""}, "bad", {}]}),
        encoding="utf-8",
    )
    names = w._reservoir_names(tmp_path)  # pylint: disable=protected-access
    assert names == {"LAJA", "ROR1"}

    audit.write_text("{ broken", encoding="utf-8")
    assert w._reservoir_names(tmp_path) == {"LAJA"}  # pylint: disable=protected-access


def test_dump_water_rights_fragment(tmp_path: Path) -> None:
    dump = GTOptWriter._dump_water_rights_fragment  # pylint: disable=protected-access
    assert dump("laja", {}, tmp_path) is None
    path = dump(
        "laja",
        {
            "user_constraint_file": "laja.pampl",
            "flow_right_array": [{"name": "fr1"}],
            "volume_right_array": [{"name": "vr1"}],
            "note": "scalar member",
        },
        tmp_path,
    )
    assert path == tmp_path / "laja_water_rights.json"
    doc = json.loads(path.read_text(encoding="utf-8"))
    assert doc == {
        "system": {
            "user_constraint_files": ["laja.pampl"],
            "flow_right_array": [{"name": "fr1"}],
            "volume_right_array": [{"name": "vr1"}],
            "note": "scalar member",
        }
    }


def test_merge_entities_appends_and_aggregates() -> None:
    w = _writer()
    w.planning["system"]["flow_right_array"] = [{"name": "old"}]
    w._merge_entities(  # pylint: disable=protected-access
        {
            "flow_right_array": [{"name": "new"}],
            "user_constraint_file": "a.pampl",
            "scalar": 3,
        }
    )
    w._merge_entities({"user_constraint_file": "b.pampl"})  # pylint: disable=protected-access
    system = w.planning["system"]
    assert [f["name"] for f in system["flow_right_array"]] == ["old", "new"]
    assert system["user_constraint_files"] == ["a.pampl", "b.pampl"]
    assert system["scalar"] == 3


def test_anchor_waterway_fmax() -> None:
    w = _writer()
    w.planning["system"]["waterway_array"] = [
        {"name": "W_SCALAR", "fmax": 120},
        {"name": "W_SCHED", "fmax": "fmax_sched"},
        {"name": "W_BOOL", "fmax": True},
    ]
    fmax = w._anchor_waterway_fmax  # pylint: disable=protected-access
    assert fmax("waterway('W_SCALAR').flow") == 120.0
    assert fmax("waterway('W_SCHED').flow") is None
    assert fmax("waterway('W_BOOL').flow") is None
    assert fmax("waterway('MISSING').flow") is None
    assert fmax("turbine('T').flow") is None


# ── hoya-intermedia stage means and Maule flow references ─────────────


class _Aflce:
    def __init__(self, flows: dict[str, dict[str, Any]]) -> None:
        self.flows = flows

    def get_flow_by_name(self, name: str) -> dict[str, Any] | None:
        return self.flows.get(name)


_BLOCKS = SimpleNamespace(
    blocks=[
        {"number": 1, "stage": 1, "duration": 1.0},
        {"number": 2, "stage": 1, "duration": 3.0},
        {"number": 3, "stage": 2, "duration": 0.0},  # zero-length stage
    ]
)
_FLOWS = {
    # two hydrology columns per block
    "ABANICO": {"num_hydrologies": 2, "block": [1, 2, 3], "flow": [[4, 8], [8, 16], [1, 1]]},
    "ANTUCO": {"block": [1], "flow": [[2]]},  # one column, block 1 only
}  # fmt: skip


def _hoya_writer(scenarios: list[dict[str, Any]]) -> GTOptWriter:
    w = _writer({"aflce_parser": _Aflce(_FLOWS), "block_parser": _BLOCKS})
    w.planning["simulation"]["scenario_array"] = scenarios
    return w


def test_hoya_means_unavailable() -> None:
    means = GTOptWriter._hoya_inter_stage_means  # pylint: disable=protected-access
    assert means(_writer(), ["ABANICO"]) is None
    w = _hoya_writer([])
    assert means(w, []) is None
    assert means(w, ["UNKNOWN"]) is None
    empty = _writer(
        {"aflce_parser": _Aflce(_FLOWS), "block_parser": SimpleNamespace(blocks=[])}
    )
    assert means(empty, ["ABANICO"]) is None


def test_hoya_means_single_and_multi_scenario() -> None:
    names = ["ABANICO", "ANTUCO"]
    # no scenarios: first column; stage 1 = (1*(4+2) + 3*8) / 4
    w = _hoya_writer([])
    assert w._hoya_inter_stage_means(names) == [  # pylint: disable=protected-access
        pytest.approx(7.5),
        0.0,
    ]
    # one scenario on the second column (0-based 1); ANTUCO has one column only
    w = _hoya_writer([{"uid": 1, "hydrology": 1}])
    assert w._hoya_inter_stage_means(names) == [  # pylint: disable=protected-access
        pytest.approx((1 * (8 + 2) + 3 * 16) / 4),
        0.0,
    ]
    # several scenarios; an out-of-range / missing hydrology is clamped;
    # scenarios read from another directory are not forward scenarios
    w = _hoya_writer(
        [
            {"uid": 1, "hydrology": 0},
            {"uid": 2, "hydrology": 9},
            {"uid": 3},
            {"uid": 4, "hydrology": 1, "input_directory": "other"},
        ]
    )
    res = w._hoya_inter_stage_means(names)  # pylint: disable=protected-access
    assert isinstance(res, dict)
    assert res["first"] == [pytest.approx(7.5), 0.0]
    assert [s[0] for s in res["by_scenario"]] == [
        pytest.approx(7.5),
        pytest.approx(14.5),
        pytest.approx(7.5),
    ]


def test_inject_maule_flow_refs(caplog: pytest.LogCaptureFixture) -> None:
    w = _hoya_writer([])
    system = w.planning["system"]
    system["flow_array"] = [
        {"name": "Invernada"},
        {"name": "Maule"},
        {"name": "ABANICO"},
    ]
    system["reservoir_array"] = [
        {"name": "OTHER", "eini": 1.0},
        {"name": "MAULE", "eini": 1500},
    ]
    system["reservoir_seepage_array"] = [
        {"name": "s_other", "reservoir": "X"},
        {"name": "s_inv", "reservoir": "INVERNADA"},
    ]
    system["waterway_array"] = [
        {"name": "COLBUN_extrac_0_a", "fmax": 1.0},
        {"name": "COLBUN_extrac_1_b", "fmax": 25},
    ]
    cfg: dict[str, Any] = {
        "central_invernada": "INVERNADA",
        "central_maule": "MAULE",
        "central_colbun": "COLBUN",
        "idx_extrac_colbun_425": 2,
        "intermediate_basins": ["ABANICO", "NOFLOW"],
    }
    with caplog.at_level(logging.WARNING):
        w._inject_maule_flow_refs(cfg)  # pylint: disable=protected-access
    assert cfg["inflow_ref_invernada"] == "Invernada"
    assert cfg["inflow_ref_maule"] == "Maule"
    assert cfg["v_ini_maule"] == 1500.0
    assert cfg["seepage_ref_invernada"] == "s_inv"
    assert cfg["extraction_ref_425"] == "COLBUN_extrac_1_b"
    assert cfg["qmax_425"] == 25.0
    assert cfg["hoya_flow_refs"] == ["ABANICO"]
    assert "NOFLOW" in caplog.text
    assert cfg["q_hoya_inter_maule"][0] == pytest.approx((4 + 3 * 8) / 4)
    assert "q_afl_invernada" not in cfg  # no aflce entry for INVERNADA


def test_inject_maule_flow_refs_minimal() -> None:
    w = _writer()
    system = w.planning["system"]
    system["reservoir_array"] = [{"name": "MAULE", "eini": "sched"}]
    system["waterway_array"] = [{"name": "C_extrac_0_x", "fmax": "sched"}]
    cfg: dict[str, Any] = {
        "central_maule": "MAULE",
        "central_colbun": "C",
        "idx_extrac_colbun_425": 1,
    }
    w._inject_maule_flow_refs(cfg)  # pylint: disable=protected-access
    assert cfg["extraction_ref_425"] == "C_extrac_0_x"
    for key in (
        "inflow_ref_invernada",
        "inflow_ref_maule",
        "v_ini_maule",
        "seepage_ref_invernada",
        "qmax_425",
        "q_hoya_inter_maule",
    ):
        assert key not in cfg
    assert cfg["hoya_flow_refs"] == []


# ── Maule agreements 2025 (Colbún data) ────────────────────────────────


def _agreements_writer(tmp_path: Path, path: bool = True) -> GTOptWriter:
    w = _hoya_writer([])
    if path:
        agreements = tmp_path / "maule_agreements.json"
        agreements.write_text(json.dumps({"note": "test"}), encoding="utf-8")
        # pylint: disable-next=attribute-defined-outside-init
        w._water_rights_options = {"maule_agreements": str(agreements)}
    return w


def test_maule_agreements_off_without_file(tmp_path: Path) -> None:
    """maule_savings = none (plp model / --maule-savings-agreement off)."""
    w = _agreements_writer(tmp_path, path=False)
    cfg: dict[str, Any] = {"central_colbun": "COLBUN", "irrigation_model": "plp"}
    w._inject_maule_agreements_2025(cfg)  # pylint: disable=protected-access
    assert cfg == {"central_colbun": "COLBUN", "irrigation_model": "plp"}


def test_maule_agreements_builtin_without_file(tmp_path: Path) -> None:
    """Agreement model, no file: the built-in A25 data."""
    w = _agreements_writer(tmp_path, path=False)
    cfg: dict[str, Any] = {"central_colbun": "COLBUN"}
    w._inject_maule_agreements_2025(cfg)  # pylint: disable=protected-access
    sav = cfg["agreements"]["savings_2025"]
    assert sav["enabled"] is True
    assert sav["max_volume"] == 250
    assert sav["deficit_caps"]["trigger_volume"] == 800
    assert sav["deficit_caps"]["above_trigger"] == "convenio"


def test_maule_agreements_colbun_scalar_data(tmp_path: Path) -> None:
    w = _agreements_writer(tmp_path)
    system = w.planning["system"]
    system["reservoir_array"] = [
        {"name": "OTHER", "emax": 1.0},
        {
            "name": "COLBUN",
            "junction": "J_COLBUN",
            "emax": "emax_sched",  # a Parquet column: capacity is used
            "capacity": 1490.0,
            "spillway_cost": 1.0,
            "spillway_capacity": -300.0,  # <= 0: no spill column
            "eini": 1200,
        },
    ]
    system["reservoir_seepage_array"] = [
        {"name": "seep_other", "reservoir": "X"},
        {"name": "seep_colbun", "reservoir": "COLBUN", "slope": 0.01, "constant": 2},
    ]
    cfg: dict[str, Any] = {"central_colbun": "COLBUN", "central_maule": "ABANICO"}
    w._inject_maule_agreements_2025(cfg)  # pylint: disable=protected-access
    assert cfg["agreements"] == {"note": "test"}
    assert cfg["colbun_junction"] == "J_COLBUN"
    assert cfg["colbun_vmax"] == 1490.0
    assert cfg["colbun_has_spill"] is False
    assert cfg["colbun_spill_fmax"] == 300.0
    assert cfg["colbun_eini"] == 1200.0
    assert cfg["colbun_seepage_ref"] == "seep_colbun"
    assert cfg["colbun_seepage_segments"] == [
        {"volume": 0.0, "slope": 0.01, "constant": 2.0}
    ]
    assert cfg["q_afl_maule"][0] == pytest.approx((4 + 3 * 8) / 4)


def test_maule_agreements_colbun_spill_variants(tmp_path: Path) -> None:
    w = _agreements_writer(tmp_path)
    system = w.planning["system"]
    rsv: dict[str, Any] = {"name": "COLBUN", "spill_junction": "J_SEA", "fmax": -50}
    system["reservoir_array"] = [rsv]
    system["reservoir_seepage_array"] = [
        {
            "name": "seep_colbun",
            "reservoir": "COLBUN",
            "segments": [
                {"volume": 0, "slope": 0.01, "constant": 1},
                {"volume": 500, "slope": 0.02},
            ],
        }
    ]
    cfg: dict[str, Any] = {"central_colbun": "COLBUN", "colbun_vmax": 9.0}
    w._inject_maule_agreements_2025(cfg)  # pylint: disable=protected-access
    assert cfg["colbun_has_spill"] is True  # a spill junction is a spill
    assert cfg["colbun_spill_fmax"] == 50.0  # fmax fallback, absolute value
    assert cfg["colbun_vmax"] == 9.0  # never over a value already given
    for key in ("colbun_junction", "colbun_eini", "q_afl_maule"):
        assert key not in cfg
    assert cfg["colbun_seepage_segments"][1] == {
        "volume": 500.0,
        "slope": 0.02,
        "constant": 0.0,
    }

    # spillway cost with no capacity at all: the drain column exists
    rsv.clear()
    rsv.update({"name": "COLBUN", "spillway_cost": 1.0})
    cfg = {"central_colbun": "COLBUN"}
    w._inject_maule_agreements_2025(cfg)  # pylint: disable=protected-access
    assert cfg["colbun_has_spill"] is True and "colbun_spill_fmax" not in cfg


def test_expand_lng_merges_terminals(monkeypatch: pytest.MonkeyPatch) -> None:
    import gtopt_expand.lng_expand as lng  # pylint: disable=import-outside-toplevel

    seen: dict[str, Any] = {}

    def fake_expand(
        cfg: dict[str, Any],
        num_stages: int,
        stage_block_durations: list[list[float]],
        allow_venting: bool,
    ) -> dict[str, Any]:
        seen.update(
            cfg=cfg,
            num_stages=num_stages,
            durations=stage_block_durations,
            allow_venting=allow_venting,
        )
        return {"lng_terminal_array": [{"name": "T1"}, {"name": "T2"}]}

    monkeypatch.setattr(lng, "expand_lng", fake_expand)
    w = _writer()
    w.planning["simulation"]["block_array"] = [
        {"uid": 1, "duration": 5.0},
        {"uid": 2, "duration": 19.0},
        {"uid": 3, "duration": 168.0},
        {"uid": 4, "duration": 24.0},
    ]
    w.planning["simulation"]["stage_array"] = [
        {"uid": 1, "first_block": 0, "count_block": 2},
        {"uid": 2, "first_block": 2, "count_block": 1},
        {"uid": 3, "first_block": 3, "count_block": -1},
    ]
    w._expand_lng({"terminals": []})  # pylint: disable=protected-access
    assert seen == {
        "cfg": {"terminals": []},
        "num_stages": 3,
        "durations": [[5.0, 19.0], [168.0], [24.0]],
        "allow_venting": False,
    }
    names = [t["name"] for t in w.planning["system"]["lng_terminal_array"]]
    assert names == ["T1", "T2"]

    # --legacy-profile cen (plp_legacy) keeps PLP's priced vent.
    w2 = _writer()
    w2._expand_lng(  # pylint: disable=protected-access
        {"terminals": []}, allow_venting=True
    )
    assert seen["allow_venting"] is True


def test_lng_linked_generator_gcost_is_creg_over_rendim() -> None:
    """PLP prices an LNG-linked central at CReg / Rendim (genpdgnl.f:363)."""
    w = _writer()
    w.planning["simulation"]["stage_array"] = [{"uid": 1}]
    w.planning["system"]["generator_array"] = [
        {"uid": 1, "name": "CC_GNL", "gcost": "gcost"},  # plpcosce schedule
        {"uid": 2, "name": "OTHER", "gcost": 80.0},
    ]
    cfg = {
        "terminals": [
            {
                "number": 1,
                "name": "T",
                "vmax": 1000.0,
                "vini": 500.0,
                "cgnl": 0.0,
                "cver": 0.0,
                "creg": 3.0,
                "calm": 0.0,
                "gnlren": 1.5,
                "generators": [
                    {"name": "CC_GNL", "efficiency": 0.5},
                    {"name": "MISSING", "efficiency": 0.5},
                ],
                "deliveries": [],
            }
        ]
    }
    w._expand_lng(cfg)  # pylint: disable=protected-access
    gens = {g["name"]: g for g in w.planning["system"]["generator_array"]}
    assert gens["CC_GNL"]["gcost"] == pytest.approx(6.0)  # 3.0 / 0.5 $/MWh
    assert gens["OTHER"]["gcost"] == 80.0


@pytest.mark.parametrize(
    ("rsv", "expected"),
    [
        (
            {"name": "CIPRESES", "spill_junction": "B_C_Isla"},
            "reservoir('CIPRESES').drain",
        ),
        ({"name": "CIPRESES", "spillway_cost": 0.0}, "reservoir('CIPRESES').drain"),
        ({"name": "CIPRESES", "spillway_cost": 0.0, "spillway_capacity": 0}, None),
        ({"name": "CIPRESES"}, None),
        ({"name": "OTHER", "spill_junction": "J"}, None),
    ],
)
def test_reservoir_drain_ref(rsv: dict[str, Any], expected: str | None) -> None:
    """Invernada spill reference for invernada_relaxation = elastic."""
    w = _hoya_writer([])
    w.planning["system"]["reservoir_array"] = [rsv]
    assert w._reservoir_drain_ref("CIPRESES") == expected  # pylint: disable=protected-access
