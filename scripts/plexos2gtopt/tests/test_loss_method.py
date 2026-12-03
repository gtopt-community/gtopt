# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS ``Transmission`` loss settings are decoded and reported.

The converter logs the loss model PLEXOS declares (``Loss Method``,
``Losses Enabled``, ``Max Loss Tranches``, ...) next to the gtopt
``line_losses_mode`` and records both in the provenance sidecar; the
LP itself is not changed.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import plexos2gtopt as p2g
from plexos2gtopt._loss_method import (
    LOSS_METHODS,
    compare_note,
    log_loss_model,
    loss_model_record,
    plexos_loss_model,
)
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle
from plexos2gtopt.plexos_xml import load_xml

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"

_GPF = {
    "Losses Enabled": -1.0,
    "Loss Method": 5.0,
    "Max Loss Tranches": 6.0,
    "Loss Tolerance": 0.03,
    "Max Loss Iterations": 4.0,
    "Max Embedded Loss Iterations": 0.0,
}
_AUTO = {"Losses Enabled": -1.0, "Max Loss Tranches": 6.0}


def _xml(attrs: dict[str, float]) -> str:
    names = list(attrs)
    attr_rows = "".join(
        f"<t_attribute><attribute_id>{900 + i}</attribute_id>"
        f"<class_id>9</class_id><name>{n}</name></t_attribute>"
        for i, n in enumerate(names)
    )
    data_rows = "".join(
        f"<t_attribute_data><object_id>90</object_id>"
        f"<attribute_id>{900 + i}</attribute_id><value>{attrs[n]}</value>"
        f"</t_attribute_data>"
        for i, n in enumerate(names)
    )
    return (
        '<MasterDataSet xmlns="http://tempuri.org/MasterDataSet.xsd">'
        "<t_class><class_id>1</class_id><name>System</name></t_class>"
        "<t_class><class_id>9</class_id><name>Transmission</name></t_class>"
        "<t_object><object_id>1</object_id><class_id>1</class_id>"
        "<name>SYS</name></t_object>"
        "<t_object><object_id>90</object_id><class_id>9</class_id>"
        "<name>TX</name></t_object>"
        f"{attr_rows}{data_rows}</MasterDataSet>\n"
    )


# --------------------------------------------------------------------------
# decoding
# --------------------------------------------------------------------------


def test_decode_single_pass_gpf() -> None:
    m = plexos_loss_model(_GPF)
    assert m is not None
    assert m.losses_enabled
    assert m.method == "Single-pass GPF"
    assert m.method_code == 5
    assert m.method_explicit
    assert m.family == "fixed"
    assert m.max_loss_tranches == 6
    assert m.loss_tolerance == pytest.approx(0.03)
    assert m.max_loss_iterations == 4
    assert m.max_embedded_loss_iterations == 0


def test_decode_unset_method_is_auto_pwl() -> None:
    m = plexos_loss_model(_AUTO)
    assert m is not None
    assert m.method == "Auto"
    assert not m.method_explicit
    assert m.family == "pwl"
    assert m.max_loss_tranches == 6
    # PLEXOS defaults of the unset attributes
    assert m.max_loss_iterations == 50
    assert m.loss_tolerance == pytest.approx(1e-5)


def test_decode_losses_disabled_and_unknown_code() -> None:
    off = plexos_loss_model({"Loss Method": 1.0})
    assert off is not None
    assert not off.losses_enabled  # PLEXOS default: No
    assert off.family == "none"
    odd = plexos_loss_model({"Losses Enabled": -1.0, "Loss Method": 2.0})
    assert odd is not None
    assert odd.method == "unknown (2)"
    assert odd.family == "unknown"
    assert plexos_loss_model({}) is None


def test_method_enum_matches_plexos_schema() -> None:
    assert LOSS_METHODS == {
        0: "Auto",
        1: "Piecewise Linear",
        3: "Conic",
        4: "Successive MLF",
        5: "Single-pass GPF",
    }


def test_parse_from_xml(tmp_path: Path) -> None:
    path = tmp_path / "db.xml"
    path.write_text(_xml(_GPF))
    db = load_xml(path)
    m = plexos_loss_model(db.transmission_attrs)
    assert m is not None
    assert m.method == "Single-pass GPF"
    assert m.max_loss_tranches == 6


# --------------------------------------------------------------------------
# comparison with the gtopt mode
# --------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("attrs", "mode", "mismatch", "phrase"),
    [
        (_AUTO, "piecewise", False, "both use endogenous"),
        (_AUTO, "tangent_signed_flow", True, "non-physical losses"),
        (_AUTO, None, True, "non-physical losses"),
        (_GPF, "piecewise", True, "first pass"),
        (_GPF, "tangent_signed_flow", True, "physical-only"),
        (_GPF, "none", True, "gtopt is lossless"),
        ({"Loss Method": 1.0}, "none", False, "both lossless"),
        ({"Loss Method": 1.0}, "piecewise", True, "WITHOUT losses"),
        ({"Losses Enabled": -1.0, "Loss Method": 3.0}, "piecewise", True, "conic"),
    ],
)
def test_compare_note(
    attrs: dict[str, float], mode: str | None, mismatch: bool, phrase: str
) -> None:
    m = plexos_loss_model(attrs)
    assert m is not None
    note, mis = compare_note(m, mode)
    assert mis is mismatch
    assert phrase in note


def test_record_and_log(caplog: pytest.LogCaptureFixture) -> None:
    m = plexos_loss_model(_GPF)
    rec = loss_model_record(m, "piecewise")
    assert rec["plexos"]["method"] == "Single-pass GPF"
    assert rec["plexos"]["family"] == "fixed"
    assert rec["gtopt_line_losses_mode"] == "piecewise"
    assert rec["mismatch"] is True
    json.dumps(rec)  # JSON-ready
    assert loss_model_record(None, "piecewise")["plexos"] is None
    with caplog.at_level(logging.INFO):
        log_loss_model(m, "piecewise")
        log_loss_model(plexos_loss_model(_AUTO), "piecewise")
        log_loss_model(None, None)
    msgs = [(r.levelno, r.getMessage()) for r in caplog.records]
    assert any(
        lvl == logging.WARNING and "Single-pass GPF" in t and "Loss Tolerance" in t
        for lvl, t in msgs
    )
    assert any(
        lvl == logging.INFO and "Auto (unset: PLEXOS default)" in t for lvl, t in msgs
    )
    assert any("no Transmission object" in t for _, t in msgs)


# --------------------------------------------------------------------------
# end to end: the provenance sidecar carries the record
# --------------------------------------------------------------------------


def _convert(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    attrs: dict[str, float],
    mode: str = "piecewise",
    pwl: str | None = None,
) -> dict[str, Any]:
    real = p2g._load_reserve_db

    def _db(bundle: Any) -> Any:
        db = real(bundle)
        if db is not None:
            db.transmission_attrs.clear()
            db.transmission_attrs.update(attrs)
        return db

    monkeypatch.setattr(p2g, "_load_reserve_db", _db)
    out_dir = tmp_path / "out"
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
            "line_losses_mode": mode,
            "line_losses_pwl": pwl,
        }
    )
    prov: dict[str, Any] = json.loads(
        out_file.with_suffix(".provenance.json").read_text()
    )
    return prov


def test_e2e_provenance_records_loss_model(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    prov = _convert(tmp_path, monkeypatch, _GPF)
    rec = prov["plexos_loss_model"]
    assert rec["plexos"]["method"] == "Single-pass GPF"
    assert rec["gtopt_line_losses_mode"] == "piecewise"
    assert rec["gtopt_line_losses_pwl"] is None
    assert rec["mismatch"] is True


def test_e2e_provenance_records_line_losses_pwl(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    prov = _convert(tmp_path, monkeypatch, _GPF, "tangent_signed_flow", "centered")
    rec = prov["plexos_loss_model"]
    assert rec["gtopt_line_losses_mode"] == "tangent_signed_flow"
    assert rec["gtopt_line_losses_pwl"] == "centered"
    case = json.loads((tmp_path / "out" / "native_reserve.json").read_text())
    assert case["options"]["model_options"]["line_losses_pwl"] == "centered"


def test_e2e_line_losses_pwl_dropped_outside_tsf(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    prov = _convert(tmp_path, monkeypatch, _GPF, "piecewise", "centered")
    assert prov["plexos_loss_model"]["gtopt_line_losses_pwl"] is None
    case = json.loads((tmp_path / "out" / "native_reserve.json").read_text())
    assert "line_losses_pwl" not in case["options"]["model_options"]


# --------------------------------------------------------------------------
# compare_with_plexos: the loss narrative follows the declared loss model
# --------------------------------------------------------------------------


def test_compare_loss_note_follows_loss_model(tmp_path: Path) -> None:
    from plexos2gtopt.compare_with_plexos import (  # noqa: PLC0415
        loss_method_note,
        read_plexos_loss_model,
    )

    pwl = loss_model_record(plexos_loss_model(_AUTO), "piecewise")
    gpf = loss_model_record(plexos_loss_model(_GPF), "piecewise")
    # PWL with reported losses well above the physical ones: sink flagged
    note = loss_method_note(pwl, 1500.0, 1000.0)
    assert "endogenous piecewise-linear" in note
    assert "1.50" in note
    assert "non-physical" in note
    # PWL with physical-size losses: no flag
    assert "non-physical" not in loss_method_note(pwl, 1050.0, 1000.0)
    # fixed-loss method: never "post-solve lossless"
    note = loss_method_note(gpf, 1000.0, 1000.0)
    assert "Single-pass GPF" in note
    assert "fixed loads" in note
    assert "1.00" in note
    # unknown model, no flows
    note = loss_method_note(None, 10.0, None)
    assert "unknown" in note
    assert "physical" not in note
    disabled = loss_model_record(plexos_loss_model({"Loss Method": 1.0}), None)
    assert "WITHOUT" in loss_method_note(disabled, 0.0, 0.0)
    # provenance discovery
    assert read_plexos_loss_model(tmp_path, None) is None
    (tmp_path / "case.provenance.json").write_text(
        json.dumps({"plexos_loss_model": gpf})
    )
    (tmp_path / "bad.provenance.json").write_text("{not json")
    found = read_plexos_loss_model(None, tmp_path / "missing", tmp_path)
    assert found is not None
    assert found["plexos"]["method"] == "Single-pass GPF"
