# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reserve-term stripping keeps the real part of PLEXOS reserve rows.

Two switches:

* ``--reserves-degenerate {drop,keep}`` (with ``--reserves off``): a row
  whose reserve-free remainder only pins non-negative columns at 0 (a
  deployment row ``-discharge - charge + 0.3 * provision = 0`` becomes
  ``discharge + charge = 0`` and would idle the battery) is dropped by
  default; ``keep`` is the old behaviour;
* ``--plexos-reserve-uc-scope {terms,row}`` (with ``--plexos-reserve-ucs
  drop``): ``terms`` (default) strips only the reserve terms and keeps a
  row's non-reserve remainder (a line limit, a generation band, a
  state-of-charge bound, a commitment row); ``row`` drops the whole row
  (old behaviour).
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import plexos2gtopt as p2g
from plexos2gtopt._drop_reserves import (
    DEGENERATE_CHOICES,
    drop_reserves,
    zero_sign_kind,
)
from plexos2gtopt._reserve_ucs import (
    RESERVE_UC_SCOPES,
    NativeFootprint,
    apply_reserve_uc_policy,
    strip_reserve_rows,
)
from plexos2gtopt.main import make_parser
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"

#: A battery deployment row as the AUX redirect leaves it.
_CF_GEN_COMP = {
    "name": "BAT1_CF_GEN_COMP",
    "expression": '-1 * battery("BAT1").discharge - 1 * battery("BAT1").charge'
    ' + 0.3 * reserve_provision("provision_BAT1__CSF").dn = 0',
}


# --------------------------------------------------------------------------
# zero_sign_kind
# --------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("expr", "kind"),
    [
        ('-1 * battery("B").discharge - 1 * battery("B").charge = 0', "pins"),
        ('1 * generator("G").generation <= 0', "pins"),
        ('-2 * commitment("U").status >= 0', "pins"),
        ('-0.92 * battery("B").energy <= 0', "trivial"),
        ('1 * commitment("U").status >= 0', "trivial"),
        ('1 * battery("B").energy <= 800', None),  # non-zero rhs
        ('-1 * line("L").flow <= 0', None),  # signed column
        ('1 * generator("A").generation - 1 * generator("B").generation = 0', None),
        ('1 * decision_variable("D").value = 0', None),  # bounds unknown
    ],
)
def test_zero_sign_kind(expr: str, kind: str | None) -> None:
    assert zero_sign_kind(expr) == kind


def test_zero_sign_kind_nonzero_rhs_profile() -> None:
    expr = '1 * generator("G").generation <= 0'
    assert zero_sign_kind(expr, [0.0, 0.0]) == "pins"
    assert zero_sign_kind(expr, [0.0, 5.0]) is None


# --------------------------------------------------------------------------
# --reserves off: degenerate remainders
# --------------------------------------------------------------------------


def _planning(*ucs: dict[str, Any]) -> dict[str, Any]:
    return {
        "system": {
            "reserve_provision_array": [{"name": "provision_BAT1__CSF"}],
            "user_constraint_array": [dict(u) for u in ucs],
        }
    }


def test_reserves_off_drops_the_pinning_remainder(
    caplog: pytest.LogCaptureFixture,
) -> None:
    line = {
        "name": "SSCC_LINE",
        "expression": '-1 * line("L1").flow + 1 * reserve_provision("p").up <= 31.5',
    }
    planning = _planning(_CF_GEN_COMP, line)
    with caplog.at_level(logging.WARNING):
        report = drop_reserves(planning)
    names = [u["name"] for u in planning["system"]["user_constraint_array"]]
    assert names == ["SSCC_LINE"]
    assert planning["system"]["user_constraint_array"][0]["expression"] == (
        '-1 * line("L1").flow <= 31.5'
    )
    assert report.degenerate_dropped == ["BAT1_CF_GEN_COMP"]
    assert "BAT1_CF_GEN_COMP" in report.dropped_constraints
    assert report.as_dict()["degenerate_dropped"] == ["BAT1_CF_GEN_COMP"]
    assert "would pin its columns at 0" in caplog.text


def test_reserves_off_keep_is_the_old_behaviour() -> None:
    planning = _planning(_CF_GEN_COMP)
    report = drop_reserves(planning, degenerate="keep")
    (uc,) = planning["system"]["user_constraint_array"]
    assert uc["expression"] == (
        '-1 * battery("BAT1").discharge - 1 * battery("BAT1").charge = 0'
    )
    assert not report.degenerate_dropped


def test_reserves_off_invalid_degenerate() -> None:
    with pytest.raises(ValueError, match="reserves-degenerate"):
        drop_reserves(_planning(), degenerate="bogus")


# --------------------------------------------------------------------------
# --plexos-reserve-uc-scope terms: residual rows
# --------------------------------------------------------------------------

_RESERVE_ROWS: list[dict[str, Any]] = [
    {  # a line limit tightened by the provisions behind it
        "name": "SSCC_TER_LINE",
        "expression": '-1 * line("L1").flow + 1 * reserve_provision("pA").up'
        ' + 1 * reserve_provision("pB").up <= 31.5',
    },
    {  # a regulating band
        "name": "UNIT_RegRange_e1",
        "expression": '-1 * generator("G1").generation'
        ' + 1 * reserve_provision("pG1").dn <= -40',
    },
    {  # a state-of-charge bound
        "name": "DOWNStorageBound_BAT1",
        "expression": '0.986 * reserve_provision("pBat").dn'
        ' + 1 * battery("BAT1").energy <= 800',
    },
    {  # the upper bound twin: remainder always holds
        "name": "UPStorageBound_BAT1",
        "expression": '-0.92 * battery("BAT1").energy'
        ' + 1 * reserve_provision("pBat").up <= 0',
    },
    {  # a commitment row with Reserve Units counters
        "name": "CC1_GNL_SSCC",
        "expression": '1 * commitment("uc_CC1").shutdown'
        ' + 1 * decision_variable("reserve_units_CC1_A").value'
        ' + 1 * decision_variable("reserve_units_CC1_B").value <= 1',
    },
    {  # the Reserve Units gate: remainder always holds
        "name": "reserve_units_CC1_A_le_status",
        "expression": '1 * decision_variable("reserve_units_CC1_A").value'
        ' - 1 * commitment("uc_CC1").status <= 0',
    },
    {  # a requirement definition
        "name": "CSF_Def",
        "expression": '-1 * decision_variable("CSF_Req").value'
        ' + 1 * reserve_provision("pA").up = 0',
    },
    {  # a requirement: provisions only
        "name": "CSF_UpMinProvision",
        "expression": '1 * reserve_provision("pA").up'
        ' + 1 * reserve_provision("pB").up >= 50',
    },
    dict(_CF_GEN_COMP),
    {  # a native-replaced stub
        "name": "CPF_Calc",
        "expression": '1 * reserve_provision("pA").up >= 0',
        "active": False,
    },
    {  # a reserve-family row with no reserve term at all
        "name": "KELAR_GNL_SSCC",
        "expression": '1 * commitment("uc_K1").shutdown'
        ' + 1 * commitment("uc_K2").shutdown <= 1',
    },
    {  # a decision variable a kept row also uses: never stripped
        "name": "INERTIA_RES",
        "expression": '1 * decision_variable("Inertia").value'
        ' + 1 * reserve_provision("pA").up >= 10',
    },
]

_KEPT: list[dict[str, Any]] = [
    {
        "name": "InertiaMin",
        "expression": '1 * decision_variable("Inertia").value >= 0.2',
    },
]


def test_strip_reserve_rows_keeps_the_real_remainder() -> None:
    residual, dropped = strip_reserve_rows(_RESERVE_ROWS, _KEPT)
    got = {u["name"]: u["expression"] for u in residual}
    assert got == {
        "SSCC_TER_LINE": '-1 * line("L1").flow <= 31.5',
        "UNIT_RegRange_e1": '-1 * generator("G1").generation <= -40',
        "DOWNStorageBound_BAT1": '1 * battery("BAT1").energy <= 800',
        "CC1_GNL_SSCC": '1 * commitment("uc_CC1").shutdown <= 1',
        "KELAR_GNL_SSCC": _RESERVE_ROWS[10]["expression"],
        "INERTIA_RES": '1 * decision_variable("Inertia").value >= 10',
    }
    assert dropped == {
        "remainder always holds": [
            "UPStorageBound_BAT1",
            "reserve_units_CC1_A_le_status",
        ],
        "defines a reserve-only variable": ["CSF_Def"],
        "reserve terms only; infeasible with reserves at 0": ["CSF_UpMinProvision"],
        "remainder would pin its columns at 0": ["BAT1_CF_GEN_COMP"],
        "inactive": ["CPF_Calc"],
    }


def test_other_refs_protect_a_decision_variable() -> None:
    row = {
        "name": "R",
        "expression": '1 * decision_variable("Z").value'
        ' + 1 * reserve_provision("p").up <= 5',
    }
    residual, _ = strip_reserve_rows([row], [], other_refs='{"dv": "Z"}')
    assert residual[0]["expression"] == '1 * decision_variable("Z").value <= 5'
    residual, dropped = strip_reserve_rows([row], [])
    assert not residual
    assert dropped == {"reserve terms only": ["R"]}


def _policy(scope: str) -> list[dict[str, Any]]:
    rows = [*_RESERVE_ROWS, *_KEPT]
    fams = {u["name"]: "reserve" for u in _RESERVE_ROWS}
    return apply_reserve_uc_policy(
        rows,
        fams,
        mode="drop",
        reserve_model="native",
        footprint=NativeFootprint(n_zones=2),
        scope=scope,
    )


def test_policy_scope_terms_vs_row(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.INFO):
        terms = _policy("terms")
    names = [u["name"] for u in terms]
    # order of the input is kept; residual rows replace their originals
    assert names == [
        "SSCC_TER_LINE",
        "UNIT_RegRange_e1",
        "DOWNStorageBound_BAT1",
        "CC1_GNL_SSCC",
        "KELAR_GNL_SSCC",
        "INERTIA_RES",
        "InertiaMin",
    ]
    assert "6 keep their non-reserve remainder" in caplog.text
    assert "pin its columns at 0: BAT1_CF_GEN_COMP" in caplog.text
    assert [u["name"] for u in _policy("row")] == ["InertiaMin"]


def test_policy_invalid_scope() -> None:
    with pytest.raises(ValueError, match="plexos-reserve-uc-scope"):
        _policy("bogus")


def test_cli_defaults() -> None:
    args = make_parser().parse_args(["x"])
    assert args.plexos_reserve_uc_scope == RESERVE_UC_SCOPES[0] == "terms"
    assert args.reserves_degenerate == DEGENERATE_CHOICES[0] == "drop"
    args = make_parser().parse_args(
        ["x", "--plexos-reserve-uc-scope", "row", "--reserves-degenerate", "keep"]
    )
    assert args.plexos_reserve_uc_scope == "row"
    assert args.reserves_degenerate == "keep"


# --------------------------------------------------------------------------
# end to end: synthetic rows injected into the fixture conversion
# --------------------------------------------------------------------------

_E2E_ROWS: list[dict[str, Any]] = [
    {
        "name": "BAT_BAT1_CF_GEN_COMP",
        "expression": '-1 * battery("BAT1").discharge - 1 * battery("BAT1").charge'
        ' + 0.3 * reserve_provision("provision_COAL").up = 0',
    },
    {
        "name": "COAL_CSF_RegRange_e1",
        "expression": '-1 * generator("COAL").generation'
        ' + 1 * reserve_provision("provision_COAL").up <= -10',
    },
]


def _convert(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, tag: str, **opts: Any
) -> list[dict[str, Any]]:
    """Convert the fixture with the synthetic rows injected where the
    tested pass sees them (``drop_reserves`` with ``--reserves off``, the
    reserve-UC policy otherwise)."""
    real_policy = apply_reserve_uc_policy
    real_drop = drop_reserves

    def _policy_with_rows(uc_arr: Any, families: Any, **kw: Any) -> Any:
        fams = {**families, **{u["name"]: "reserve" for u in _E2E_ROWS}}
        return real_policy([*uc_arr, *map(dict, _E2E_ROWS)], fams, **kw)

    def _drop_with_rows(planning: Any, **kw: Any) -> Any:
        planning["system"].setdefault("user_constraint_array", []).extend(
            map(dict, _E2E_ROWS)
        )
        return real_drop(planning, **kw)

    if opts.get("reserves") == "off":
        monkeypatch.setattr(p2g, "drop_reserves", _drop_with_rows)
        monkeypatch.setattr(p2g, "apply_reserve_uc_policy", real_policy)
    else:
        monkeypatch.setattr(p2g, "apply_reserve_uc_policy", _policy_with_rows)
        monkeypatch.setattr(p2g, "drop_reserves", real_drop)
    out_dir = tmp_path / tag
    out_file = out_dir / "native_reserve.json"
    convert_plexos_bundle(
        {
            "input_bundle": _BUNDLE,
            "output_dir": out_dir,
            "output_file": out_file,
            "horizon_mode": "hourly",
            "horizon_days": 1,
            "lp_relax": True,
            "run_check": False,
            "uc_emit": "inline",
            **opts,
        }
    )
    ucs: list[dict[str, Any]] = json.loads(out_file.read_text())["system"].get(
        "user_constraint_array", []
    )
    return [u for u in ucs if u["name"] in {r["name"] for r in _E2E_ROWS}]


def _by_name(ucs: list[dict[str, Any]]) -> dict[str, str]:
    return {u["name"]: u["expression"] for u in ucs}


def test_e2e_reserves_off_degenerate(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fixed = _by_name(_convert(tmp_path, monkeypatch, "fix", reserves="off"))
    assert fixed == {"COAL_CSF_RegRange_e1": '-1 * generator("COAL").generation <= -10'}
    old = _by_name(
        _convert(
            tmp_path, monkeypatch, "old", reserves="off", reserves_degenerate="keep"
        )
    )
    assert old["BAT_BAT1_CF_GEN_COMP"] == (
        '-1 * battery("BAT1").discharge - 1 * battery("BAT1").charge = 0'
    )


def test_e2e_native_terms_scope(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    terms = _by_name(
        _convert(tmp_path, monkeypatch, "terms", plexos_reserve_ucs="drop")
    )
    assert terms == {"COAL_CSF_RegRange_e1": '-1 * generator("COAL").generation <= -10'}
    row = _convert(
        tmp_path,
        monkeypatch,
        "row",
        plexos_reserve_ucs="drop",
        plexos_reserve_uc_scope="row",
    )
    assert row == []


def test_e2e_uc_off_composes_with_reserve_drop(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.INFO):
        got = _by_name(
            _convert(
                tmp_path,
                monkeypatch,
                "off",
                plexos_reserve_ucs="drop",
                pampl_uc_off="security",
            )
        )
    # the reserve policy still ran: the deployment row is gone, the band kept
    assert got == {"COAL_CSF_RegRange_e1": '-1 * generator("COAL").generation <= -10'}
    assert "not applied" not in caplog.text
