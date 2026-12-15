# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Deviations, warning levels and threshold calibration."""

from __future__ import annotations

import argparse

import pytest

from gtopt_check_system._deviation import (
    FIELDS,
    calibrate,
    classify,
    clean_ceil,
    default_thresholds,
    deviations,
    kv_class,
    opt_names,
    thresholds_from_args,
    warning_summary,
    warnings,
)


def _line(**kw):
    row = {"line": "A->B", "kv": "220", "class": "OK", "ref_kind": "line",
           "group_x_pu": "0.11", "ref_x_pu": "0.10", "group_r_pu": "0.0",
           "ref_r_pu": "0.01", "group_tmax": "110", "err_cap": "0.1", "flags": ""}  # fmt: skip
    row.update(kw)
    return row


def _gen(**kw):
    row = {"element_class": "Generator", "element": "G", "class": "OK",
           "aux_class": "gas", "group_capacity": "103", "ref_pmax_net": "100",
           "pmin": "30", "ref_pmin_sum": "40", "production_factor": "",
           "flags": "", "case_lossfactor": ""}  # fmt: skip
    row.update(kw)
    return row


def test_line_deviations():
    devs = deviations({"lines": [_line(), _line(**{"class": "NO_MATCH"}),
                                 _line(flags="SOFT_CAP", line="S")]})  # fmt: skip
    by = {(d["element"], d["field"]): d for d in devs}
    x = by[("A->B", "x")]
    assert x["dev_rel"] == pytest.approx(0.1) and x["unit"] == "ohm"
    assert x["dev_abs"] == pytest.approx(0.01 * 484)  # Ω at 220 kV, 100 MVA
    assert ("A->B", "r") not in by  # lossless case line: no R compared
    assert by[("A->B", "cap")]["ref_value"] == pytest.approx(100.0)
    assert ("S", "cap") not in by and ("S", "x") in by
    assert x["benign"] is True and x["direction"] == "over"


def test_unit_and_location_deviations():
    rows = [
        _gen(),
        _gen(element="M", flags="INFOTEC_PER_MACHINE_VALUE", ref_pmax_grouped="103",
             production_factor="2.0", ref_pf="2.2", pmin="0"),  # fmt: skip
        _gen(element="P", flags="PF_UNIT_CONVENTION", production_factor="1", ref_pf="3"),
        _gen(element="A", **{"class": "DIFF_AUX"}, case_definition="gross",
             ref_pmax_gross="104"),  # fmt: skip
        {"element_class": "Battery", "element": "B", "class": "DIFF_BAT",
         "pmax": "100", "ref_p_mw": "", "cne_mw": "80", "emax": "400",
         "ref_e_mwh": "420", "efficiency": "0.9", "ref_eff_discharge": "0.95"},
        {"element_class": "Generator", "element": "N", "class": "NO_MATCH"},
        {"element_class": "Turbine", "element": "T", "class": "OK"},
    ]  # fmt: skip
    loc = [{"element": "U", "tech": "solar", "class": "OK",
            "dist_km_to_case_bar": "30", "dist_km_to_expected_bar": "5"},
           {"element": "V", "dist_km_to_case_bar": ""}]  # fmt: skip
    devs = deviations({"units": rows, "location": loc, "topology": []})
    by = {(d["element"], d["field"]): d for d in devs}
    assert by[("G", "pmax")]["dev_rel"] == pytest.approx(0.03)
    assert by[("G", "pmin")]["dev_abs"] == pytest.approx(-10.0)
    assert by[("M", "pmax")]["dev_rel"] == pytest.approx(0.0)
    assert by[("A", "pmax")]["ref_value"] == 104 and by[("A", "pmax")]["benign"]
    assert ("M", "pmin") not in by and ("M", "pf") in by and ("P", "pf") not in by
    assert (
        by[("B", "bat_p")]["ref_value"] == 80 and by[("B", "bat_eff")]["dev_rel"] == ""
    )
    assert by[("U", "dist")]["dev_abs"] == 30 and ("V", "dist") not in by


def test_classify_asymmetric():
    thr = default_thresholds()
    base = {"field": "pmax", "dev_abs": 10.0}
    assert classify({**base, "dev_rel": 0.05}, thr) == "WARNING"  # over 4 %
    assert classify({**base, "dev_rel": 0.03}, thr) == ""
    assert classify({**base, "dev_rel": -0.2}, thr) == "INFO"  # under, loose
    assert classify({**base, "dev_rel": -0.6}, thr) == "WARNING"
    assert classify({**base, "dev_rel": 0.5, "dev_abs": 1.0}, thr) == ""  # abs floor
    assert classify({**base, "dev_rel": ""}, thr) == ""
    assert classify({"field": "dist", "dev_abs": 80.0, "dev_rel": ""}, thr) == "WARNING"
    assert classify({"field": "x", "dev_abs": 5.0, "dev_rel": -0.3}, thr) == "WARNING"


def test_thresholds_from_args_and_options():
    names = [n for f in FIELDS for n in opt_names(f)]
    flags = {n[1] for n in names}
    assert {"--warn-pmax-over-rel", "--warn-pmax-under-rel", "--warn-x-rel",
            "--warn-dist-abs", "--warn-bat-p-over-rel"} <= flags  # fmt: skip
    a = argparse.Namespace(warn_pmax_over_rel=0.02, warn_x_rel=0.3, warn_dist_abs=10.0)
    thr = thresholds_from_args(a)
    assert thr["pmax"] == (0.02, 0.5, 2.0) and thr["x"][:2] == (0.3, 0.3)
    assert thr["dist"] == (None, None, 10.0)


def test_warnings_summary_and_calibrate():
    devs = deviations({"lines": [_line(group_x_pu=str(0.1 * (1 + i / 100)))
                                 for i in range(40)]})  # fmt: skip
    warns = warnings(devs, default_thresholds())
    assert warns and all(w["level"] == "WARNING" for w in warns)
    md = "\n".join(warning_summary(warns, devs))
    assert "| x | 40 |" in md
    assert not warning_summary([], [])
    table, sugg = calibrate(devs + [{**devs[0], "benign": "False"}])
    assert any("| x | 220 | both | 40 |" in r for r in table)
    assert sugg["x"][0] == pytest.approx(0.4) and sugg["cap"][0] is not None


@pytest.mark.parametrize(
    ("x", "want"),
    [(0.0, 0.0), (0.0223, 0.025), (0.088, 0.1), (60.6, 75.0), (1.0, 1.0), (3.2, 4.0)],
)
def test_clean_ceil(x, want):
    assert clean_ceil(x) == pytest.approx(want)


def test_kv_class():
    assert kv_class(None) == "?" and kv_class(66) == "<=66" and kv_class(110) == "110"
    assert kv_class(154) == "154" and kv_class(220) == "220" and kv_class(345) == "345"
    assert kv_class(500) == "500" and kv_class(220, "transformer") == "transformer"
