# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end: check_output on the 3-bus negative-LMP loop, sealed.

(a) every output sealed (``encrypt_outputs``) and the key given: the
    same warnings and A / B attribution as the plaintext run, and the
    JSON summary sealed to the run's recipients;
(b) the same run without the key: explicit SKIPPED lines, no crash;
(c) confidential mode with only the price-revealing streams sealed: the
    bus negatives are still found and no sealed value (SENTINEL) reaches
    stdout or the summary JSON, with or without the key.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path

import pytest

from gtopt_check_output import _negative_dual_attribution as na
from gtopt_check_output import _sealed
from gtopt_check_output import main as co_main
from gtopt_check_output.tests import sealed_helpers as sh
from gtopt_shared import sealed_file as sf


@pytest.fixture(autouse=True)
def _no_env_key(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(_sealed.KEY_FILE_ENV, raising=False)


def _cli(argv: list[str]) -> int:
    with pytest.raises(SystemExit) as exc:
        co_main.main(argv)
    return int(exc.value.code or 0)


def _warnings(report) -> list[str]:
    return [
        f.message
        for f in report.findings
        if f.severity != "INFO" and f.check != _sealed.CHECK_ID
    ]


@pytest.fixture(name="plain_run")
def _plain_run(tmp_path: Path) -> co_main.Analysis:
    res = sh.write_run(tmp_path / "plain")
    return co_main.run_analysis(res, [res / "planning.json"])


def test_plaintext_reference(plain_run: co_main.Analysis) -> None:
    attr = plain_run.report.indicators["negative_duals"]["attribution"]
    assert attr["classes"]["B"]["cells"] == 1
    assert attr["b_causes"][0]["kind"] == na.KIND_RESERVE
    assert "sealed_outputs" not in plain_run.report.indicators
    assert not plain_run.ctx.info.confidential


def test_a_encrypt_outputs_with_key(
    tmp_path: Path, plain_run: co_main.Analysis, capsys: pytest.CaptureFixture[str]
) -> None:
    res = sh.write_run(tmp_path / "res", confidential=True)
    sk, key_file = sh.make_key(tmp_path)
    sh.seal_streams(res, None, [sf.public_key_of(sk)])
    assert not (res / "planning.json").exists()

    run = co_main.run_analysis(res, [res / "planning.json"], key_file=key_file)
    assert run.ctx.info.confidential and run.ctx.info.encrypt_outputs
    assert run.planning == sh.planning()
    # encrypt_outputs: the same checks warn, with aggregate-only text (no
    # per-bus LMP).  The prices are not split by row, so the attribution
    # lines warn in place of the causes.
    got_w = _warnings(run.report)
    assert {f.check for f in run.report.findings if f.severity == "WARNING"} == {
        f.check for f in plain_run.report.findings if f.severity == "WARNING"
    }
    plain = [f.message for f in plain_run.report.findings]
    attribution = [w for w in got_w if w.startswith("negative duals A")]
    assert len(attribution) == 1 and attribution[0] in plain
    assert not any("min LMP" in w or "(min " in w for w in got_w)
    ref = plain_run.report.indicators["negative_duals"]
    got = run.report.indicators["negative_duals"]
    assert got["attribution"]["classes"] == ref["attribution"]["classes"]
    assert got["attribution"]["b_causes"] == ref["attribution"]["b_causes"]
    assert got["status"] == ref["status"] == "WARN"
    assert not run.report.indicators["sealed_outputs"]["skipped"]

    summary = tmp_path / "res" / "check_output_summary.json"
    code = _cli(
        [
            "-r",
            str(res),
            "-j",
            str(res / "planning.json"),
            "--decrypt-key-file",
            str(key_file),
            "--summary-json",
            str(summary),
            "--no-color",
        ]
    )
    out = capsys.readouterr()
    assert code == 0
    assert "negative duals B (other, actionable): 1" in out.out
    assert "summary sealed to" in out.err
    assert not summary.exists()
    sealed = summary.with_name(summary.name + ".gtseal")
    data = json.loads(
        sf.open_sealed(sealed.read_bytes(), sk, "output:check_output_summary.json")
    )
    assert data["negative_duals"]["status"] == "WARN"
    assert data["sealed_outputs"]["encrypt_outputs"] is True


def test_a_redacted_summary_when_a_recipient_is_unknown(tmp_path: Path) -> None:
    res = sh.write_run(tmp_path / "res", confidential=True)
    sk, key_file = sh.make_key(tmp_path)
    regulator = sf.public_key_of(sf.generate_secret_key())
    sh.seal_streams(res, None, [sf.public_key_of(sk), regulator])
    run = co_main.run_analysis(res, [res / "planning.json"], key_file=key_file)
    path = co_main.write_summary(res / "s.json", run)
    data = json.loads(path.read_text(encoding="utf-8"))
    assert data["redacted"] == "encrypt_outputs: recipients unresolved"
    assert set(data) == {"ok", "counts", "checks", "redacted"}


def test_b_encrypt_outputs_without_key(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.delenv(_sealed.KEY_FILE_ENV, raising=False)
    res = sh.write_run(tmp_path / "res", confidential=True)
    sk, _ = sh.make_key(tmp_path)
    sh.seal_streams(res, None, [sf.public_key_of(sk)])
    case_json = tmp_path / "case.json"
    case_json.write_text(json.dumps(sh.planning()), encoding="utf-8")

    run = co_main.run_analysis(res, [res / "planning.json", case_json])
    assert run.json_path == case_json
    skipped = [f for f in run.report.findings if f.check == _sealed.CHECK_ID]
    assert skipped and all(f.severity == "WARNING" for f in skipped)
    text = "\n".join(f.message for f in skipped)
    assert "Bus/balance_dual sealed, no --decrypt-key-file" in text
    assert "negative_duals" in text
    assert "part.parquet.gtseal" in text
    assert run.report.indicators["negative_duals"]["status"] == "N/A"
    path = co_main.write_summary(res / "s.json", run)
    data = json.loads(path.read_text(encoding="utf-8"))
    assert data["sealed_outputs"]["skipped"]

    # The planning itself sealed and no plaintext fallback: still no crash.
    run = co_main.run_analysis(res, [res / "planning.json"])
    assert run.report.findings[0].message.startswith(
        "SKIPPED planning-based checks: planning file unreadable"
    )


def test_b_cli_wrong_key_is_a_clear_error(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    res = sh.write_run(tmp_path / "res", confidential=True)
    sk, _ = sh.make_key(tmp_path)
    _, wrong = sh.make_key(tmp_path, "wrong.key")
    sh.seal_streams(res, None, [sf.public_key_of(sk)])
    case_json = tmp_path / "case.json"
    case_json.write_text(json.dumps(sh.planning()), encoding="utf-8")
    code = _cli(
        ["-r", str(res), "-j", str(case_json), "--decrypt-key-file", str(wrong)]
    )
    err = capsys.readouterr().err
    assert code == 2
    assert "is not a recipient of the sealed outputs" in err
    assert "Traceback" not in err
    wrong.chmod(0o644)
    assert (
        _cli(["-r", str(res), "-j", str(case_json), "--decrypt-key-file", str(wrong)])
        == 2
    )
    assert "chmod 600" in capsys.readouterr().err


@pytest.mark.parametrize("with_key", [False, True])
def test_c_confidential_price_streams_sealed(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
    with_key: bool,
) -> None:
    monkeypatch.delenv(_sealed.KEY_FILE_ENV, raising=False)
    res = sh.write_run(tmp_path / "res", confidential=True)
    sk, key_file = sh.make_key(tmp_path)
    sh.seal_streams(res, sh.PRICE_STREAMS, [sf.public_key_of(sk)])
    summary = tmp_path / "summary.json"
    argv = ["-r", str(res), "--summary-json", str(summary), "--no-color"]
    if with_key:
        monkeypatch.setenv(_sealed.KEY_FILE_ENV, str(key_file))
    code = _cli(argv)
    out = capsys.readouterr()
    text = summary.read_text(encoding="utf-8")
    data = json.loads(text)
    # Bus negatives (public) are still found and printed.
    assert "negative duals: WARN" in out.out
    assert "min LMP -80 $/MWh at b2" in out.out
    assert data["negative_duals"]["status"] == "WARN"
    assert data["sealed_outputs"]["confidential"] is True
    assert data["sealed_outputs"]["encrypt_outputs"] is False
    # No sealed value anywhere in plaintext.
    assert not sh.leaked(out.out + out.err + text)
    attr = data["negative_duals"]["attribution"]
    if with_key:
        assert code == 0
        assert attr["b_causes"][0]["kind"] == na.KIND_RESERVE
        assert "SKIPPED" not in out.out
    else:
        assert "SKIPPED negative_duals: Line/flow_cost sealed" in out.out
        assert "ReserveZone/urequirement_dual sealed, no --decrypt-key-file" in out.out
        assert attr["classes"][na.SEALED_CLASS]["cells"] == 1
        assert attr["classes"]["B"]["cells"] == 0
        assert attr["streams_sealed"] == sorted(sh.PRICE_STREAMS)
        assert "negative duals unattributed (sealed inputs): 1" in out.out


def test_c_sealed_user_constraint_and_omitted_streams(tmp_path: Path) -> None:
    res = sh.write_run(tmp_path / "res", confidential=True)
    sk, _ = sh.make_key(tmp_path)
    sh.write_stream(
        res, "UserConstraint/constraint_dual", {"uid:1": [sh.SENTINEL, 0.0]}
    )
    sh.seal_streams(res, ("UserConstraint/constraint_dual",), [sf.public_key_of(sk)])
    for stem in sh.PRICE_STREAMS:  # confidential_audit: omit
        for path in sorted(res.glob(f"{stem}.parquet/**/*"), reverse=True):
            if path.is_file():
                path.unlink()
            else:
                path.rmdir()
        (res / f"{stem}.parquet").rmdir()
    plan = sh.planning()
    plan["options"]["integrity_options"] = {"confidential_audit": "omit"}
    plan["system"]["generator_array"][1]["gcost"] = -1.0  # direct B: kept
    plan["system"]["user_constraint_array"] = [
        {"uid": 1, "name": "uc_b2", "expression": "bus('b2').balance <= 1"}
    ]
    (res / "planning.json").write_text(json.dumps(plan), encoding="utf-8")
    run = co_main.run_analysis(res, [res / "planning.json"])
    attr = run.report.indicators["negative_duals"]["attribution"]
    assert attr["classes"]["B"]["cells"] == 1
    assert attr["b_causes"][0]["kind"] == na.KIND_NEG_COST
    skipped = run.report.indicators["sealed_outputs"]["skipped"]
    reasons = {s["stem"]: s["reason"] for s in skipped}
    assert reasons["ReserveZone/urequirement_dual"] == _sealed.REASON_OMITTED
    assert reasons["UserConstraint/constraint_dual"] == _sealed.REASON_NO_KEY

    # Without a direct cause the cell is undecided: sealed UC at b2.
    sh.write_stream(
        res, "Generator/generation_sol", {"uid:1": [150.0, 30.0], "uid:3": [150.0, 0.0]}
    )
    (res / "planning.json").write_text(json.dumps(plan), encoding="utf-8")
    run = co_main.run_analysis(res, [res / "planning.json"])
    attr = run.report.indicators["negative_duals"]["attribution"]
    assert attr["classes"][na.SEALED_CLASS]["cells"] == 1
    lines = na.format_attribution_lines(attr)
    assert lines[-1].startswith("negative duals unattributed (sealed inputs): 1")
    assert "UserConstraint/constraint_dual" in lines[-1]


# ── encrypt_outputs: no dual value, no per-bus LMP in plaintext ────────


@pytest.mark.parametrize("unknown_recipient", [False, True])
def test_encrypt_outputs_shows_aggregates_only(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    caplog: pytest.LogCaptureFixture,
    unknown_recipient: bool,
) -> None:
    res, sk, key_file = sh.encrypted_sentinel_run(tmp_path, int(unknown_recipient))
    summary = tmp_path / "summary.json"
    with caplog.at_level(logging.DEBUG):
        code = _cli(
            [
                "-r",
                str(res),
                "-j",
                str(res / "planning.json"),
                "--decrypt-key-file",
                str(key_file),
                "--summary-json",
                str(summary),
                "--no-color",
            ]
        )
    out = capsys.readouterr()
    assert code == 0
    plain_summary = summary.read_text(encoding="utf-8") if summary.exists() else ""
    assert unknown_recipient == bool(plain_summary)
    text = out.out + out.err + caplog.text + plain_summary
    assert not sh.value_leaks(text), sh.value_leaks(text)

    system, neg = sh.expected_means()
    assert f"mean LMP over negative bus-hours {neg:.4g} $/MWh" in out.out
    assert f"system mean LMP {system:.4g} $/MWh" in out.out
    assert "negative duals: WARN" in out.out
    assert "2 bus-block(s) at 2 bus(es)" in out.out
    assert "top 2 bus(es)" in out.out  # bus names and shares only
    assert "b1 75.00%" in out.out
    # Binding reserve zone may be named, never its dual.
    assert "reserve-driven must-run generator g2 (zone z7)" in out.out
    # The steps that would print a dual value are redacted.
    assert "loss_thermal_cost: values redacted" in out.out
    if not unknown_recipient:
        sealed = summary.with_name(summary.name + ".gtseal")
        data = json.loads(
            sf.open_sealed(sealed.read_bytes(), sk, "output:summary.json")
        )
        # The sealed summary keeps the full statistics.
        assert data["negative_duals"]["neg_mean_lmp"] == pytest.approx(neg)
        assert data["negative_duals"]["mean_lmp"] == pytest.approx(system)


def test_without_encrypt_outputs_keeps_per_bus_values(tmp_path: Path) -> None:
    """Plaintext and confidential-without-encrypt_outputs are unchanged."""
    res = sh.write_run(tmp_path / "res", confidential=True)
    sh.write_stream(res, "Bus/balance_dual", sh.LMP_SENTINELS)
    run = co_main.run_analysis(res, [res / "planning.json"])
    text = "\n".join(f.message for f in run.report.findings)
    assert "min LMP -7.654e+05 $/MWh at b2" in text
    assert "spread=" in text
