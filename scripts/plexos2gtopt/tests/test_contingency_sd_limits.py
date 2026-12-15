# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--contingency-mode`` / ``--plexos-sd-limits``: endogenous N-1.

The default (mode ``report``) keeps the PLEXOS ``SD_*`` security rows (the
``security`` UC family) and only checks N-1 after the solve.  Under
``preventive`` the SD rows are replaced and the native contingencies are
restricted to the PCP pairs they replace (never added on top).
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._contingency import (
    SECURITY_FAMILY,
    apply_contingency_options,
    classify_security_row,
    drop_lodf_rating_rows,
    line_ratings,
    load_contingency_file,
    resolve_sd_limits,
    replaces_rows_one_by_one,
    restrict_to_pcp_pairs,
    sd_lodf_pairs,
    security_families_off,
)
from plexos2gtopt.gtopt_writer import uc_selected
from plexos2gtopt.main import make_parser

_UCS = [
    {"name": "SD_2026010101_A_B", "expression": "line('a_b').flow <= 100"},
    {"name": "2025126719_C_D", "expression": "line('c_d').flow <= 50"},
    {"name": "G1_min", "expression": "generator('g1').generation >= 10"},
]


def _kept(sd_limits: str) -> list[str]:
    off = security_families_off(sd_limits)
    return [uc["name"] for uc in _UCS if uc_selected(uc, off=off)]


def test_default_off_keeps_everything() -> None:
    planning: dict[str, Any] = {"options": {}, "system": {}}
    report = apply_contingency_options(planning, mode="off", sd_limits=None)
    assert report == {"mode": "off", "sd_limits": "keep", "contingencies": 0}
    assert planning == {"options": {}, "system": {}}
    assert _kept("keep") == [uc["name"] for uc in _UCS]


def test_preventive_replaces_sd_rows_with_empty_array() -> None:
    planning: dict[str, Any] = {"options": {}, "system": {}}
    report = apply_contingency_options(planning, mode="preventive", sd_limits=None)
    assert report["sd_limits"] == "replace"
    assert planning["options"]["model_options"]["contingency_mode"] == "preventive"
    assert planning["system"]["contingency_array"] == []
    assert _kept("replace") == ["G1_min"]


def test_explicit_keep_and_contingency_file(tmp_path: Path) -> None:
    ctg = [{"uid": 1, "name": "N-1 a_b", "lines": ["a_b"]}]
    path = tmp_path / "ctg.json"
    path.write_text(json.dumps({"contingency_array": ctg}), encoding="utf-8")
    planning: dict[str, Any] = {"system": {}}
    report = apply_contingency_options(
        planning, mode="report", sd_limits="keep", contingency_file=path
    )
    assert report == {"mode": "report", "sd_limits": "keep", "contingencies": 1}
    assert planning["system"]["contingency_array"] == ctg
    assert planning["options"]["model_options"]["contingency_mode"] == "report"
    # a plain list is accepted too
    path.write_text(json.dumps(ctg), encoding="utf-8")
    assert load_contingency_file(path) == ctg


def test_replace_with_mode_off_warns(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING):
        assert resolve_sd_limits("off", "replace") == "replace"
    assert "nothing replaces them" in caplog.text


@pytest.mark.parametrize(
    ("mode", "sd_limits", "contents"),
    [
        ("corrective", None, None),
        ("preventive", "drop", None),
        ("preventive", None, '{"contingency_array": 3}'),
    ],
)
def test_bad_values_are_rejected(
    tmp_path: Path, mode: str, sd_limits: str | None, contents: str | None
) -> None:
    path = None
    if contents is not None:
        path = tmp_path / "bad.json"
        path.write_text(contents, encoding="utf-8")
    with pytest.raises(ValueError):
        apply_contingency_options(
            {"system": {}}, mode=mode, sd_limits=sd_limits, contingency_file=path
        )


def test_cli_flags() -> None:
    args = make_parser().parse_args(
        ["case.xml", "--contingency-mode", "preventive", "--plexos-sd-limits", "keep"]
    )
    assert args.contingency_mode == "preventive"
    assert args.plexos_sd_limits == "keep"
    assert args.contingency_file is None
    default = make_parser().parse_args(["case.xml"])
    assert default.contingency_mode == "report"
    assert default.plexos_sd_limits is None


# --- --plexos-sd-limits keep-cuts (hybrid) ---------------------------------

_LINES = [
    {"name": "M", "tmax_ab": 394.0, "tmax_ba": 394.0},
    {"name": "A", "tmax_ab": [100.0, 100.0]},
    {"name": "K", "tmax_ab": "tmax_file"},
]


@pytest.mark.parametrize(
    ("expr", "rhs", "kind"),
    [
        ('1 * line("M").flow + 0.16 * line("K").flow <= 394', None, "lodf_rating"),
        ('-1 * line("M").flow - 0.4 * line("K").flow >= -394', None, "lodf_rating"),
        ('1 * line("M").flow + 0.16 * line("K").flow <= 300', None, "lodf_cut"),
        # a windowed profile: open hours (1e5) are ignored, limits = rating
        (
            '1 * line("A").flow + 0.5 * line("M").flow <= 0',
            [[100000.0, 100.0]],
            "lodf_rating",
        ),
        (
            '1 * line("A").flow + 0.5 * line("M").flow <= 0',
            [[100000.0, 90.0]],
            "lodf_cut",
        ),
        # file-backed rating cannot be compared: kept
        ('1 * line("K").flow + 0.5 * line("M").flow <= 10', None, "lodf_cut"),
        ('1 * line("M").flow + 1 * line("A").flow <= 394', None, "cut"),
        (
            '1 * line("M").flow + 1 * line("A").flow + 0.2 * line("K").flow <= 394',
            None,
            "lodf_cut",
        ),
        ('0.3 * line("M").flow + 0.5 * line("A").flow <= 394', None, "cut"),
        ('1 * generator("G").generation <= 3', None, "gx"),
        (
            '1 * generator("G").generation + 1 * battery("B").discharge <= 3',
            None,
            "gx_bess",
        ),
        ('1 * generator("G").generation + 1 * line("A").flow <= 3', None, "mixed"),
        ('1 * commitment("G").status >= 1', None, "commitment"),
        ('1 * generator("G").status >= 1', None, "commitment"),
        ('1 * demand("D").load <= 3', None, "other"),
        ("sum(x) <= 3", None, "other"),
    ],
)
def test_classify_security_row(expr: str, rhs: Any, kind: str) -> None:
    uc: dict[str, Any] = {"name": "SD_x", "expression": expr}
    if rhs is not None:
        uc["rhs"] = rhs
    assert classify_security_row(uc, line_ratings(_LINES)) == kind


def test_keep_cuts_drops_only_lodf_at_rating(caplog: pytest.LogCaptureFixture) -> None:
    ucs = [
        {
            "name": "SD_lodf",
            "expression": '1 * line("M").flow + 0.16 * line("A").flow <= 394',
        },
        {
            "name": "SD_cut",
            "expression": '1 * line("M").flow + 1 * line("A").flow <= 394',
            "active": False,
        },
        {"name": "SD_gx", "expression": '1 * generator("G").generation <= 3'},
        {
            "name": "Ramp_x",
            "expression": '1 * line("M").flow + 0.16 * line("A").flow <= 394',
        },
    ]
    with caplog.at_level(logging.INFO):
        kept, counts = drop_lodf_rating_rows(
            ucs, _LINES, is_security=lambda uc: str(uc["name"]).startswith("SD_")
        )
    assert [u["name"] for u in kept] == ["SD_cut", "SD_gx", "Ramp_x"]
    assert counts == {
        "lodf_rating": 1,
        "active_lodf_rating": 1,
        "cut": 1,
        "gx": 1,
        "active_gx": 1,
        "replaced": 1,
        "kept": 2,
        "active_kept": 1,
        "kept_scheduled": 0,
    }
    assert "1 active LODF row(s)" in caplog.text
    assert "2 kept as UCs (1 active, 0 scheduled LODF-at-rating): cut 1, gx 1" in (
        caplog.text
    )


def test_keep_cuts_resolves_and_writes_empty_contingency_array(
    caplog: pytest.LogCaptureFixture,
) -> None:
    assert resolve_sd_limits("off", "keep-cuts") == "keep-cuts"
    planning: dict[str, Any] = {}
    with caplog.at_level(logging.INFO):
        report = apply_contingency_options(
            planning, mode="preventive", sd_limits="keep-cuts"
        )
    assert report["sd_limits"] == "keep-cuts"
    assert planning["system"]["contingency_array"] == []
    assert "cuts kept" in caplog.text
    assert security_families_off("keep-cuts") == frozenset()
    assert replaces_rows_one_by_one("report", "keep-cuts")
    args = make_parser().parse_args(["-i", "x", "--plexos-sd-limits", "keep-cuts"])
    assert args.plexos_sd_limits == "keep-cuts"


# --- PCP rule: native N-1 replaces the SD_* rows, never adds ----------------
_PCP_LINES = [
    {"name": "a", "tmax_ab": 100.0},
    {"name": "b", "tmax_ab": 200.0},
    {"name": "c", "tmax_ab": 300.0},
    {"name": "d", "tmax_ab": 400.0},
]


def _sd(name: str, mon: str, out: str, lodf: float, rhs: float, **kw: Any) -> dict:
    expr = f'1 * line("{mon}").flow + {lodf} * line("{out}").flow <= {rhs}'
    return {"name": name, "expression": expr, **kw}


def _is_sd(uc: Any) -> bool:
    return str(uc.get("name", "")).startswith("SD_")


def test_report_default_keeps_sd_rows_and_checks_all_lines() -> None:
    assert resolve_sd_limits("report", None) == "keep"
    assert resolve_sd_limits("preventive", None) == "replace"
    planning: dict[str, Any] = {"system": {}}
    report = apply_contingency_options(planning, mode="report", sd_limits=None)
    assert report["sd_limits"] == "keep"
    mo = planning["options"]["model_options"]
    assert mo == {"contingency_mode": "report", "contingency_auto": "lines"}
    assert "contingency_array" not in planning["system"]


def test_sd_pairs_only_active_lodf_rows_at_rating() -> None:
    ucs = [
        _sd("SD_1", "a", "b", 0.5, 100.0),
        _sd("SD_1bis", "a", "b", 0.5, 100.0),  # duplicate pair
        _sd("SD_2", "c", "d", -0.3, 300.0),
        _sd("SD_3", "b", "d", 0.2, 150.0),  # operator limit: lodf_cut
        _sd("SD_4", "d", "a", 0.1, 400.0, active=False),
        _sd("X_5", "a", "c", 0.1, 100.0),  # not security
    ]
    assert sd_lodf_pairs(ucs, _PCP_LINES, is_security=_is_sd) == [
        ("b", "a"),
        ("d", "c"),
    ]


def test_preventive_restricted_to_pcp_pairs(caplog: pytest.LogCaptureFixture) -> None:
    """Each native contingency monitors exactly the PCP pairs it replaces
    (Contingency.monitored); the global Line.monitored flags are untouched
    and no (outage, monitored) pair beyond the PCP is added."""
    planning: dict[str, Any] = {
        "options": {"model_options": {"contingency_mode": "preventive"}},
        "system": {"line_array": [dict(ln) for ln in _PCP_LINES]},
    }
    with caplog.at_level(logging.WARNING):
        rep = restrict_to_pcp_pairs(planning, [("b", "a"), ("d", "c")])
    sys_d = planning["system"]
    assert sys_d["contingency_array"] == [
        {"uid": 1, "name": "SD N-1 b", "lines": ["b"], "monitored": ["a"]},
        {"uid": 2, "name": "SD N-1 d", "lines": ["d"], "monitored": ["c"]},
    ]
    # the global flags stay as they were (report screening sees every line)
    assert all("monitored" not in ln for ln in sys_d["line_array"])
    # the old global-flag scheme added (b, c) and (d, a): now none
    assert rep == {
        "pcp_pairs": 2,
        "contingencies": 2,
        "monitored": 2,
        "native_pairs": 2,
        "extra_pairs": 0,
    }
    assert not caplog.text


def test_preventive_monitored_lists_group_by_outage() -> None:
    """Several monitored lines per outage, in PCP row order; a line both
    outaged and monitored stays monitored for the other outages only."""
    planning: dict[str, Any] = {"system": {}}
    pairs = [("b", "a"), ("d", "a"), ("b", "c"), ("b", "a"), ("a", "b"), ("c", "c")]
    rep = restrict_to_pcp_pairs(planning, pairs)
    ctgs = planning["system"]["contingency_array"]
    assert [(c["lines"], c["monitored"]) for c in ctgs] == [
        (["b"], ["a", "c"]),
        (["d"], ["a"]),
        (["a"], ["b"]),
        (["c"], []),  # self pair only: monitors nothing
    ]
    emitted = {(c["lines"][0], m) for c in ctgs for m in c["monitored"]}
    assert emitted == {(k, m) for k, m in pairs if k != m}
    assert rep["extra_pairs"] == 0
    assert rep["native_pairs"] == 4
    assert rep["contingencies"] == 4
    assert rep["monitored"] == 3


def test_preventive_no_pcp_pairs_adds_nothing() -> None:
    planning: dict[str, Any] = {"system": {"line_array": [dict(_PCP_LINES[0])]}}
    rep = restrict_to_pcp_pairs(planning, [])
    assert planning["system"]["contingency_array"] == []
    assert rep["extra_pairs"] == 0
    assert rep["native_pairs"] == 0
    assert "monitored" not in planning["system"]["line_array"][0]


def test_report_mode_emits_no_monitored_lists() -> None:
    """``report`` screens every line: no per-contingency monitored list."""
    planning: dict[str, Any] = {"system": {"line_array": [dict(_PCP_LINES[0])]}}
    apply_contingency_options(planning, mode="report", sd_limits=None)
    assert planning["options"]["model_options"]["contingency_auto"] == "lines"
    assert "contingency_array" not in planning["system"]
    assert "monitored" not in planning["system"]["line_array"][0]


def test_preventive_forced_full_list_warns(
    caplog: pytest.LogCaptureFixture, tmp_path: Path
) -> None:
    planning: dict[str, Any] = {
        "options": {"model_options": {"contingency_auto": "lines"}},
        "system": {},
    }
    with caplog.at_level(logging.WARNING):
        rep = restrict_to_pcp_pairs(planning, [("b", "a")])
    assert rep == {"pcp_pairs": 1, "forced_list": True}
    assert "BEYOND the PCP" in caplog.text
    assert "contingency_array" not in planning["system"]
    caplog.clear()
    with caplog.at_level(logging.WARNING):
        restrict_to_pcp_pairs(
            {"system": {}}, [("b", "a")], contingency_file=tmp_path / "c.json"
        )
    assert "--contingency-file" in caplog.text


def test_preventive_replace_drops_only_rows_it_replaces(
    caplog: pytest.LogCaptureFixture,
) -> None:
    """``replace`` under ``preventive``: only the active LODF-at-rating rows
    whose pairs become native contingencies are dropped; every other SD_*
    row (operator limits, cuts, Gx, commitment, inactive) stays a UC."""
    assert security_families_off("replace", "preventive") == frozenset()
    assert security_families_off("replace", "report") == {SECURITY_FAMILY}
    assert replaces_rows_one_by_one("preventive", "replace")
    assert not replaces_rows_one_by_one("report", "replace")
    assert not replaces_rows_one_by_one("preventive", "keep")
    with caplog.at_level(logging.INFO):
        report = apply_contingency_options({}, mode="preventive", sd_limits="replace")
    assert report["sd_limits"] == "replace"
    assert "cuts kept" in caplog.text
    ucs = [
        _sd("SD_1", "a", "b", 0.5, 100.0),  # replaced
        _sd("SD_1bis", "a", "b", 0.5, 100.0),  # same pair: replaced too
        _sd("SD_2", "c", "d", -0.3, 300.0),  # replaced
        _sd("SD_3", "b", "d", 0.2, 150.0),  # operator limit: kept
        _sd("SD_4", "d", "a", 0.1, 400.0, active=False),  # inactive: kept
        {
            "name": "SD_cut",
            "expression": '1 * line("a").flow + 1 * line("b").flow <= 250',
        },
        {"name": "SD_gx", "expression": '1 * generator("G").generation <= 3'},
        {"name": "SD_uc", "expression": '1 * commitment("G").status >= 1'},
        _sd("X_5", "a", "c", 0.1, 100.0),  # not security: untouched
    ]
    pairs = sd_lodf_pairs(ucs, _PCP_LINES, is_security=_is_sd)
    kept, counts = drop_lodf_rating_rows(ucs, _PCP_LINES, is_security=_is_sd)
    assert [u["name"] for u in kept] == [
        "SD_3",
        "SD_4",
        "SD_cut",
        "SD_gx",
        "SD_uc",
        "X_5",
    ]
    assert counts["replaced"] == 3
    assert counts["kept"] == 5
    assert counts["active_kept"] == 4
    # every dropped row is covered by an emitted (outage, monitored) pair
    planning: dict[str, Any] = {"system": {"line_array": list(_PCP_LINES)}}
    rep = restrict_to_pcp_pairs(planning, pairs)
    emitted = {
        (c["lines"][0], m)
        for c in planning["system"]["contingency_array"]
        for m in c["monitored"]
    }
    dropped = [u for u in ucs if u not in kept]
    assert {
        (u["expression"].split('"')[3], u["expression"].split('"')[1]) for u in dropped
    } == emitted
    assert rep["extra_pairs"] == 0
    assert rep["pcp_pairs"] == 2


def test_preventive_replace_without_replaceable_rows_keeps_all() -> None:
    """A PCP day with no LODF-at-rating row (05-25-like): nothing replaced,
    every active SD_* row kept, no native contingency."""
    ucs = [
        _sd("SD_3", "b", "d", 0.2, 150.0),
        {"name": "SD_gx", "expression": '1 * generator("G").generation <= 3'},
    ]
    kept, counts = drop_lodf_rating_rows(ucs, _PCP_LINES, is_security=_is_sd)
    assert kept == ucs
    assert counts["replaced"] == 0
    assert counts["active_kept"] == 2
    planning: dict[str, Any] = {"system": {}}
    rep = restrict_to_pcp_pairs(
        planning, sd_lodf_pairs(ucs, _PCP_LINES, is_security=_is_sd)
    )
    assert planning["system"]["contingency_array"] == []
    assert rep["extra_pairs"] == 0


@pytest.mark.parametrize(
    ("extra", "why"),
    [
        ({"active": [True, False, True]}, "per-stage active schedule"),
        ({"active": [[1, 0], [1, 1]]}, "per-block active schedule"),
        ({"active": "active_file"}, "file-backed active"),
        ({"active": 1}, "non-boolean active"),
        ({"rhs": [[100000.0, 100.0]]}, "windowed rhs (open hours)"),
        ({"rhs": "rhs_file"}, "file-backed rhs"),
    ],
)
def test_scheduled_lodf_rows_are_never_replaced(
    extra: dict[str, Any], why: str
) -> None:
    """An always-on native contingency would ADD N-1 rows in the periods a
    scheduled SD_* row leaves free: such rows stay user constraints."""
    row = {**_sd("SD_sched", "a", "b", 0.5, 100.0), **extra}
    ucs = [_sd("SD_1", "c", "d", -0.3, 300.0), row]
    assert sd_lodf_pairs(ucs, _PCP_LINES, is_security=_is_sd) == [("d", "c")], why
    kept, counts = drop_lodf_rating_rows(ucs, _PCP_LINES, is_security=_is_sd)
    assert [u["name"] for u in kept] == ["SD_sched"], why
    assert counts["replaced"] == 1
    assert counts["kept"] == 1
    assert counts["kept_scheduled"] == 1
    assert counts["active_kept"] == 1


def test_constant_rhs_profile_at_rating_is_replaced() -> None:
    """A per-block rhs that is the rating in every block is not a schedule."""
    row = {**_sd("SD_c", "a", "b", 0.5, 0.0), "rhs": [[100.0, 100.0]]}
    kept, counts = drop_lodf_rating_rows([row], _PCP_LINES, is_security=_is_sd)
    assert not kept
    assert counts["replaced"] == 1
    assert counts["kept_scheduled"] == 0
    assert sd_lodf_pairs([row], _PCP_LINES, is_security=_is_sd) == [("b", "a")]
