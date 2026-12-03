# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Structural reserve classification, AUX batteries, orphan pruning.

Unit tests on synthetic PLEXOS tables (:class:`UcKit`), one per kind of
row: battery reserve rows (reserve by structure) and battery / plant rows
that only count reserve headroom (operational), auxiliary batteries
(structural detection, never by name) and the decision variables a
``--pampl-uc-off`` selection leaves without a user.
"""

from __future__ import annotations

import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import parsers as P
from plexos2gtopt._reserve_structure import (
    AUX_BATTERY_MODES,
    AUX_MIN_CAPACITY_MWH,
    RESERVE_CLASSIFICATION_MODES,
    ConstraintTerm,
    aux_mixed_constraints,
    aux_only_constraints,
    constraint_terms,
    detect_aux_batteries,
    is_reserve_structure,
    reserve_structure_names,
)
from plexos2gtopt.entities import PlexosCase, UserConstraintSpec
from plexos2gtopt.gtopt_writer import (
    filter_user_constraints,
    prune_orphan_decision_variables,
    uc_selected,
    write_user_constraint_pampl,
)
from plexos2gtopt.main import make_parser
from plexos2gtopt.plexos2gtopt import structural_uc_families
from plexos2gtopt.tests.cov_parsers_kit import bundle
from plexos2gtopt.tests.test_cov_parsers_uc import UcKit
from plexos2gtopt.uc_families import uc_family

RRP = "Regulation Raise Reserve Provision Coefficient"
RLP = "Regulation Lower Reserve Provision Coefficient"


class _Pcp(UcKit):
    """A mini system: one battery with its auxiliary twin."""

    def __init__(self) -> None:
        super().__init__()
        self.n1 = self.obj("Node", "N1")
        self.n2 = self.obj("Node", "N2")
        self.bat = self.battery("B1", self.n1, 200.0)
        self.aux = self.battery("B1_TWIN", self.n1, 99999.0, category="STORE AUX")
        self.plant = self.obj("Generator", "PV1")
        self.rsv = self.obj("Reserve", "R_DN_B")
        self.dv = self.obj("Decision Variable", "SWITCH_X")

    def battery(
        self, name: str, node: int, capacity: float, *, category: str | None = None
    ) -> int:
        oid = self.obj("Battery", name, category=category)
        self.sysprop("Battery", oid, "Capacity", capacity)
        self.rel("Battery", oid, "Node", node, coll_name="Nodes")
        return oid

    def row(self, name: str, *terms: tuple[str, int, str, float]) -> None:
        con = self.con(name)
        for cls, oid, prop, val in terms:
            self.term(cls, oid, con, prop, val)

    def terms(self) -> dict[str, tuple[ConstraintTerm, ...]]:
        return constraint_terms(self.reset_indexes())


def _rows(k: _Pcp) -> None:
    """Every kind of battery / reserve row (see the module doc)."""
    b, a, g = k.bat, k.aux, k.plant
    k.row(
        "SOC_UP_B1",
        ("Battery", b, "Energy Coefficient", -0.98),
        ("Battery", b, RRP, 1.0),
    )
    k.row(
        "SOC_DN_B1",
        ("Battery", b, "Energy Coefficient", 1.0),
        ("Battery", b, RLP, 0.98),
    )
    k.row(
        "B1_DEPLOY_DN",
        ("Reserve", k.rsv, "Provision Coefficient", 0.3),
        ("Battery", a, "Generation Coefficient", -1.0),
    )
    k.row("B1_DEPLOY_UP", ("Battery", a, "Load Coefficient", -1.0))
    k.row(
        "B1_MIN_RESERVE",
        ("Battery", b, "Reserve Units Coefficient", 5.0),
        ("Battery", b, "Reserve Provision Coefficient", -1.0),
    )
    k.row(
        "CC_NO_SHUTDOWN",
        ("Generator", g, "Units Shutdown Coefficient", 1.0),
        ("Generator", g, "Reserve Units Coefficient", 1.0),
    )
    # NOT reserve: battery charge only from the plant.
    k.row(
        "B1_CHARGE_FROM_PLANT",
        ("Battery", b, "Load Coefficient", 1.0),
        ("Generator", g, "Generation Coefficient", -1.0),
    )
    # NOT reserve: shared-connection switch that also counts reserve headroom.
    k.row(
        "B1_SHARED_SWITCH",
        ("Battery", b, "Generation Coefficient", 1.0),
        ("Battery", b, RRP, 1.0),
        ("Decision Variable", k.dv, "Value Coefficient", -100000.0),
    )
    # NOT reserve: plant + battery export cap, SD_* security, comparison rows.
    k.row(
        "PLANT_B1_EXPORT",
        ("Generator", g, "Generation Coefficient", 1.0),
        ("Battery", b, "Generation Coefficient", 1.0),
    )
    line = k.obj("Line", "L1")
    k.row(
        "SD_1_PLANT",
        ("Line", line, "Flow Coefficient", 1.0),
        ("Generator", g, RRP, 1.0),
    )
    k.row("Contingency_Comparison", ("Decision Variable", k.dv, "x", 1.0))
    # NOT reserve: reservoir volume (CFRS_*) and unit counts without
    # Reserve Units (UNIT_PRIORITY).
    sto = k.obj("Storage", "RES")
    k.row(
        "HYDRO_HEADROOM",
        ("Generator", g, RRP, 1.0),
        ("Storage", sto, "End Volume Coefficient", -1.0),
    )
    k.row(
        "UNIT_PRIORITY",
        ("Generator", g, "Units Generating Coefficient", -200.0),
        ("Generator", g, "Replacement Reserve Provision Coefficient", 1.0),
    )


_RESERVE = {
    "SOC_UP_B1",
    "SOC_DN_B1",
    "B1_DEPLOY_DN",
    "B1_DEPLOY_UP",
    "B1_MIN_RESERVE",
    "CC_NO_SHUTDOWN",
}
_NOT_RESERVE = {
    "B1_CHARGE_FROM_PLANT": "operational",
    "B1_SHARED_SWITCH": "operational",
    "PLANT_B1_EXPORT": "operational",
    "SD_1_PLANT": "security",
    "Contingency_Comparison": "comparison",
    "HYDRO_HEADROOM": "operational",
    "UNIT_PRIORITY": "operational",
}


# --------------------------------------------------------------------------
# classification
# --------------------------------------------------------------------------


def test_structural_reserve_rows() -> None:
    """Battery reserve rows are reserve by structure; the rest are not."""
    k = _Pcp()
    _rows(k)
    terms = k.terms()
    found = reserve_structure_names(terms, frozenset({"B1_TWIN"}))
    assert found == _RESERVE
    for name in _NOT_RESERVE:
        assert not is_reserve_structure(terms[name], frozenset({"B1_TWIN"})), name


def test_deployment_rows_need_the_aux_set() -> None:
    """Without the AUX set the twin's Generation term is real dispatch."""
    k = _Pcp()
    _rows(k)
    terms = k.terms()
    assert not is_reserve_structure(terms["B1_DEPLOY_DN"])
    assert not is_reserve_structure(terms["B1_DEPLOY_UP"])
    assert is_reserve_structure(terms["SOC_UP_B1"])


@pytest.mark.parametrize("name", sorted(_RESERVE))
def test_family_of_battery_reserve_rows(name: str) -> None:
    assert uc_family(name, "reserve") == "reserve"


@pytest.mark.parametrize(("name", "family"), sorted(_NOT_RESERVE.items()))
def test_family_of_non_reserve_rows(name: str, family: str) -> None:
    """No structural hint: the name rules (fallback) decide."""
    assert uc_family(name, None) == family
    assert uc_family(name) == family


def test_structural_hint_keeps_earlier_families() -> None:
    """config_exclusivity / gas_offtake / commitment win over the hint."""
    assert uc_family("CC1_Uniq", "reserve") == "config_exclusivity"
    assert uc_family("Gas_MaxOpDay", "reserve") == "gas_offtake"
    assert uc_family("X_starting", "reserve") == "commitment"
    assert uc_family("SD_1", "reserve") == "reserve"
    assert uc_family("reserve_units_G_le_status", "") == "operational"


def test_constraint_terms_skip_zero_system_and_dangling() -> None:
    k = _Pcp()
    con = k.con("Z")
    k.term("Generator", k.plant, con, "Generation Coefficient", 0.0)
    k.mem("Generator", "Constraint", 9999, con, coll_name="Constraints")
    terms = k.terms()
    assert "Z" not in terms
    kit = UcKit()
    kit.db.classes_by_name.pop("Constraint")
    assert constraint_terms(kit.db) == {}


def _ru_case(*ucs: UserConstraintSpec) -> tuple[UserConstraintSpec, ...]:
    return P.stamp_structural_families(ucs, frozenset({"MIN_UNITS_RULE"}))


def test_reserve_units_rows_follow_their_users(
    caplog: pytest.LogCaptureFixture,
) -> None:
    """Linking rows are reserve only when every user row is reserve."""
    ref_g = 'decision_variable("reserve_units_G").value'
    ref_h = 'decision_variable("reserve_units_H").value'
    with caplog.at_level(logging.INFO, logger=P.logger.name):
        out = {
            u.name: u.family
            for u in _ru_case(
                UserConstraintSpec("MIN_UNITS_RULE", f"1 * {ref_g} >= 3"),
                UserConstraintSpec("PlantMix", f"1 * {ref_h} >= 0"),
                UserConstraintSpec(
                    "reserve_units_G_le_status",
                    f'1 * {ref_g} - 1 * commitment("uc_G").status <= 0',
                ),
                UserConstraintSpec(
                    "reserve_units_G_gate_provision_G_up",
                    f'1 * reserve_provision("provision_G").up - 5 * {ref_g} <= 0',
                ),
                UserConstraintSpec(
                    "reserve_units_H_le_status",
                    f'1 * {ref_h} - 1 * commitment("uc_H").status <= 0',
                ),
                UserConstraintSpec(
                    "reserve_units_K_le_status",
                    'decision_variable("reserve_units_K").value <= 1',
                ),
                UserConstraintSpec("Other", "1 * x <= 0", family="security"),
            )
        }
    assert out == {
        "MIN_UNITS_RULE": "reserve",
        "PlantMix": "",
        "reserve_units_G_le_status": "reserve",
        "reserve_units_G_gate_provision_G_up": "reserve",
        "reserve_units_H_le_status": "",
        "reserve_units_K_le_status": "reserve",
        "Other": "security",
    }
    assert "reserve-classification" in caplog.text


def test_stamp_nothing_logs_nothing(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.INFO, logger=P.logger.name):
        out = P.stamp_structural_families(
            (UserConstraintSpec("A", "1 * x <= 0"),), frozenset()
        )
    assert out[0].family == ""
    assert "reserve-classification" not in caplog.text


# --------------------------------------------------------------------------
# auxiliary batteries
# --------------------------------------------------------------------------


def _aux_kit() -> _Pcp:
    k = _Pcp()
    _rows(k)
    # Signature AUX: no category, sentinel capacity at a real battery node,
    # member only of a reserve row.
    sig = k.battery("B2_STORE", k.n1, 99999.0)
    k.row(
        "B2_DEPLOY_DN",
        ("Reserve", k.rsv, "Provision Coefficient", 0.3),
        ("Battery", sig, "Generation Coefficient", -1.0),
    )
    # Sentinel capacity alone (no real battery at its node): not AUX.
    k.battery("BIG_ALONE", k.n2, 99999.0)
    # Sentinel capacity at a real node but in a dispatch row: not AUX.
    big = k.battery("BIG_DISPATCH", k.n1, AUX_MIN_CAPACITY_MWH)
    k.row("BIG_CAP", ("Battery", big, "Generation Coefficient", 1.0))
    # Named like an AUX but none of the structure: not AUX.
    k.battery("B3_AUX", k.n1, 10.0)
    # Real objects with AUX in the name.
    k.obj("Generator", "AUX_HYDRO_1")
    k.obj("Line", "N1->N1_Aux_D")
    k.obj("Company", "COMPANYAUX")
    return k


def test_detect_aux_batteries_structural_only() -> None:
    k = _aux_kit()
    found = detect_aux_batteries(k.db, k.terms(), P._battery_bus_map(k.db))
    assert set(found) == {"B1_TWIN", "B2_STORE"}
    assert found["B1_TWIN"] == "category 'STORE AUX'"
    assert found["B2_STORE"].startswith("signature")
    for real in ("AUX_HYDRO_1", "N1->N1_Aux_D", "COMPANYAUX"):
        assert real not in found
    assert "B3_AUX" not in found


@pytest.mark.parametrize(
    ("category", "aux"),
    [("STORE AUX", True), ("aux", True), ("X_AUX", True), ("AUXILIAR", False)],
)
def test_aux_category_word(category: str, aux: bool) -> None:
    k = UcKit()
    k.obj("Battery", "B", category=category)
    assert bool(detect_aux_batteries(k.db, {}, {})) is aux


def test_aux_only_and_mixed_constraints() -> None:
    k = _aux_kit()
    aux = frozenset({"B1_TWIN", "B2_STORE"})
    k.row(
        "MIXED",
        ("Battery", k.aux, "Generation Coefficient", 1.0),
        ("Generator", k.plant, "Generation Coefficient", 1.0),
    )
    terms = k.terms()
    assert aux_only_constraints(terms, aux) == {
        "B1_DEPLOY_DN",
        "B1_DEPLOY_UP",
        "B2_DEPLOY_DN",
    }
    assert aux_mixed_constraints(terms, aux) == {"MIXED"}


def test_extract_batteries_aux_names(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """``aux_names`` replaces the ``*_AUX`` name filter."""
    k = _aux_kit()
    db = k.reset_indexes()
    legacy = {b.name for b in P.extract_batteries(db, bundle(tmp_path))}
    assert "B3_AUX" not in legacy  # the old name filter
    assert "B1_TWIN" in legacy and "B2_STORE" in legacy  # it misses these
    with caplog.at_level(logging.WARNING, logger=P.logger.name):
        drop = {
            b.name
            for b in P.extract_batteries(
                db, bundle(tmp_path), aux_names=frozenset({"B1_TWIN", "B2_STORE"})
            )
        }
    assert "B1_TWIN" not in drop and "B2_STORE" not in drop
    assert "B3_AUX" in drop
    assert "B3_AUX" in caplog.text


def test_aux_battery_plan(caplog: pytest.LogCaptureFixture) -> None:
    k = _aux_kit()
    k.row(
        "MIXED",
        ("Battery", k.aux, "Generation Coefficient", 1.0),
        ("Generator", k.plant, "Generation Coefficient", 1.0),
    )
    terms = k.terms()
    aux = frozenset({"B1_TWIN", "B2_STORE"})
    with caplog.at_level(logging.INFO, logger=P.logger.name):
        skip = P._aux_battery_plan(k.db, terms, aux, "drop")
    assert set(skip) == {
        "B1_DEPLOY_DN",
        "B1_DEPLOY_UP",
        "B2_DEPLOY_DN",
    }
    assert "--plexos-aux-batteries drop" in skip["B1_DEPLOY_DN"]
    assert "MIXED" in caplog.text
    assert "2 of 6 PLEXOS Battery" in caplog.text
    caplog.clear()
    with caplog.at_level(logging.INFO, logger=P.logger.name):
        assert P._aux_battery_plan(k.db, terms, aux, "keep") == {}
    assert "aux-batteries keep" in caplog.text
    assert P._aux_battery_plan(k.db, terms, frozenset(), "drop") == {}


def test_check_no_aux_battery_refs() -> None:
    ok = (UserConstraintSpec("A", 'battery("B1").discharge <= 0'),)
    P.check_no_aux_battery_refs(ok, frozenset({"B1_TWIN"}))
    P.check_no_aux_battery_refs(ok, frozenset())
    # A provision name that merely contains the AUX name is not a reference.
    P.check_no_aux_battery_refs(
        (UserConstraintSpec("P", 'reserve_provision("p_B1_TWIN_gen").up <= 0'),),
        frozenset({"B1_TWIN"}),
    )
    bad = (UserConstraintSpec("B", 'battery("B1_TWIN").discharge <= 0'),)
    with pytest.raises(ValueError, match="B1_TWIN|B"):
        P.check_no_aux_battery_refs(bad, frozenset({"B1_TWIN"}))


def test_extract_case_rejects_unknown_aux_mode(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="aux_batteries"):
        P.extract_case(bundle(tmp_path), aux_batteries="maybe")


# --------------------------------------------------------------------------
# writer: selection by structural family + orphan pruning
# --------------------------------------------------------------------------


def _ucs() -> list[dict[str, Any]]:
    return [
        {
            "name": "SOC_UP_B1",
            "expression": 'battery("B1").energy - 1 * decision_variable("D1") <= 0',
        },
        {
            "name": "B1_CHARGE_FROM_PLANT",
            "expression": 'battery("B1").charge - decision_variable("D2") <= 0',
        },
        {
            "name": "Requirement_Provision",
            "expression": 'decision_variable("D1") + decision_variable("D3") = 0',
        },
    ]


_FAMS = {"SOC_UP_B1": "reserve"}


def test_uc_selected_uses_structural_family() -> None:
    uc = _ucs()[0]
    assert uc_selected(uc)
    assert uc_selected(uc, off=frozenset({"reserve"}))
    assert not uc_selected(uc, off=frozenset({"reserve"}), families=_FAMS)
    assert uc_selected(uc, only=frozenset({"reserve"}), families=_FAMS)
    assert not uc_selected(uc, only=frozenset({"reserve"}))


def test_filter_and_pampl_with_families(tmp_path: Path) -> None:
    kept = filter_user_constraints(_ucs(), off=frozenset({"reserve"}), families=_FAMS)
    assert [u["name"] for u in kept] == ["B1_CHARGE_FROM_PLANT"]
    files, rem = write_user_constraint_pampl(_ucs(), tmp_path, families=_FAMS)
    assert sorted(files) == ["uc_operational.pampl", "uc_reserve.pampl"]
    assert not rem
    assert "SOC_UP_B1" in (tmp_path / "uc_reserve.pampl").read_text()
    legacy_dir = tmp_path / "legacy"
    legacy_dir.mkdir()
    files, _ = write_user_constraint_pampl(_ucs(), legacy_dir)
    text = (legacy_dir / "uc_operational.pampl").read_text()
    assert "SOC_UP_B1" in text


def test_prune_orphan_decision_variables(caplog: pytest.LogCaptureFixture) -> None:
    before = _ucs()
    kept = [before[1]]
    system: dict[str, Any] = {
        "decision_variable_array": [
            {"uid": i, "name": n} for i, n in enumerate(("D1", "D2", "D3", "FREE"))
        ]
    }
    with caplog.at_level(logging.INFO):
        dropped = prune_orphan_decision_variables(system, before, kept)
    assert dropped == ["D1", "D3"]
    assert [d["name"] for d in system["decision_variable_array"]] == ["D2", "FREE"]
    assert "2 of 4" in caplog.text
    # Nothing dropped by the selection: no change, no log.
    caplog.clear()
    assert prune_orphan_decision_variables(system, kept, kept) == []
    assert not caplog.text
    # Every user dropped: the array empties.
    system = {"decision_variable_array": [{"name": "D2"}]}
    assert prune_orphan_decision_variables(system, kept, []) == ["D2"]
    assert not system["decision_variable_array"]
    assert not prune_orphan_decision_variables({}, kept, [])


def test_structural_uc_families_modes() -> None:
    case = PlexosCase(
        bundle=None,  # type: ignore[arg-type]
        user_constraints=(
            UserConstraintSpec("A", "x <= 0", family="reserve"),
            UserConstraintSpec("B", "x <= 0"),
        ),
    )
    assert structural_uc_families(case, "structural") == {"A": "reserve"}
    assert not structural_uc_families(case, "legacy")
    with pytest.raises(ValueError, match="classification"):
        structural_uc_families(case, "names")


def test_cli_options() -> None:
    args = make_parser().parse_args(["b.zip"])
    assert args.plexos_reserve_classification == RESERVE_CLASSIFICATION_MODES[0]
    assert args.plexos_aux_batteries == AUX_BATTERY_MODES[0] == "drop"
    assert args.plexos_prune_orphan_dv is True
    args = make_parser().parse_args(
        [
            "b.zip",
            "--plexos-reserve-classification",
            "legacy",
            "--plexos-aux-batteries",
            "keep",
            "--no-plexos-prune-orphan-dv",
        ]
    )
    assert args.plexos_reserve_classification == "legacy"
    assert args.plexos_aux_batteries == "keep"
    assert args.plexos_prune_orphan_dv is False
