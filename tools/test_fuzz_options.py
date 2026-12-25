# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Smoke tests of the options fuzz and the option-effect verifier.

The small budgets run in the normal suite; the large fuzz is ``slow``
(the nightly runs it in full: tools/nightly_full.sh, stage optfuzz).
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "scripts"))

# pylint: disable=wrong-import-position
import fuzz_options
import verify_option_effects as voe
from gtopt_shared.testing.built_gtopt import (
    resolve_built_gtopt,
)

GTOPT = resolve_built_gtopt()
needs_gtopt = pytest.mark.skipif(GTOPT is None, reason="no compiled gtopt")


def _summary(out: Path) -> dict:
    return json.loads((out / "summary.json").read_text(encoding="utf-8"))


def test_python_surfaces_smoke(tmp_path: Path) -> None:
    out = tmp_path / "fz"
    rc = fuzz_options.main(
        [
            "--surfaces", "py-cli", "py-conf", "py-env",
            "--tools", "^pp2gtopt$", "^run_gtopt$",
            "--budget", "60", "--seed", "1", "-j", "2",
            "--out", str(out), "--workdir", str(tmp_path / "w"),
            "--python", sys.executable,
        ]
    )  # fmt: skip
    summary = _summary(out)
    assert summary["cases"] > 0
    assert rc == 0, summary
    assert summary["failures"] == 0


@needs_gtopt
def test_gtopt_surfaces_smoke(tmp_path: Path) -> None:
    out = tmp_path / "fz"
    fuzz_options.main(
        [
            "--gtopt", str(GTOPT),
            "--surfaces", "gtopt-cli", "gtopt-set", "gtopt-env",
            "--options", "use.single.bus", "demand.fail.cost", "threads",
            "--budget", "40", "--seed", "2", "-j", "2",
            "--out", str(out), "--workdir", str(tmp_path / "w"),
        ]
    )  # fmt: skip
    summary = _summary(out)
    assert summary["cases"] > 0
    # no crash / hang / traceback (rc 3 "internal" for a bad enum is
    # tracked separately and is not reachable with these options)
    verdicts = {v for s in summary["per_surface"].values() for v in s}
    assert not verdicts & {"crash", "hang", "traceback"}, summary


@pytest.mark.slow
@needs_gtopt
def test_gtopt_fuzz_large(tmp_path: Path) -> None:
    out = tmp_path / "fz"
    fuzz_options.main(
        [
            "--gtopt", str(GTOPT), "--budget", "3000", "--seed", "3",
            "--out", str(out), "--workdir", str(tmp_path / "w"),
        ]
    )  # fmt: skip
    summary = _summary(out)
    verdicts = {v for s in summary["per_surface"].values() for v in s}
    assert not verdicts & {"crash", "hang", "traceback"}, summary


def test_missing_binary_is_refused(tmp_path: Path) -> None:
    """A wrong --gtopt / --python path is a usage error, never a run whose
    every case is "not runnable" and so passes."""
    for flag in ("--gtopt", "--python"):
        with pytest.raises(SystemExit) as exc:
            fuzz_options.main(
                [
                    flag, str(tmp_path / "no-such-binary"),
                    "--surfaces", "gtopt-set", "--budget", "1",
                    "--out", str(tmp_path / "fz"),
                    "--workdir", str(tmp_path / "w"),
                ]
            )  # fmt: skip
        assert exc.value.code == 2, flag
    assert not (tmp_path / "fz" / "summary.json").exists()


def test_classify_rules() -> None:
    base = {"c": voe.Observation(rc=0, lp="a", objective=10.0)}
    same = {"v": {"c": voe.Observation(rc=0, lp="a", objective=10.0)}}
    lp = {"v": {"c": voe.Observation(rc=0, lp="b", objective=10.0)}}
    bad = {"v": {"c": voe.Observation(rc=2, message="invalid")}}
    assert voe.classify("model_options.foo", base, lp)[0] == "EFFECT-OK"
    assert voe.classify("model_options.foo", base, same)[0] == "NO-EFFECT"
    assert voe.classify("sddp_options.foo", base, same)[0] == "NOT-TESTABLE-SMALL"
    assert voe.classify("model_options.mip_x", base, same)[0] == "NOT-TESTABLE-SMALL"
    assert voe.classify("solver_options.threads", base, lp)[0] == "WRONG-EFFECT"
    held = voe.classify("solver_options.threads", base, same)
    assert held[0] == "EFFECT-OK"
    assert held[1]["invariant_held"] is True
    assert voe.classify("model_options.foo", base, bad)[0] == "REJECTED"


@needs_gtopt
def test_effects_subset(tmp_path: Path) -> None:
    out = tmp_path / "eff"
    rc = voe.main(
        [
            "--gtopt", str(GTOPT),
            "--options", "model_options.use_single_bus", "output_compression",
            "-j", "2", "--out", str(out), "--workdir", str(tmp_path / "w"),
        ]
    )  # fmt: skip
    assert rc == 0
    res = json.loads((out / "effects.json").read_text(encoding="utf-8"))
    effects = {r["name"]: r for r in res["results"].values()}
    assert effects["model_options.use_single_bus"]["effect"] == "EFFECT-OK"
    comp = effects["output_compression"]
    assert comp["effect"] == "EFFECT-OK"  # outputs change, LP/objective not
    assert comp["effect_evidence"]["invariant"] is True


def test_secure_mode_report(tmp_path: Path) -> None:
    def write(name: str, rows: list[dict]) -> Path:
        d = tmp_path / name
        d.mkdir()
        (d / "results.jsonl").write_text(
            "".join(json.dumps(r) + "\n" for r in rows), encoding="utf-8"
        )
        return d

    def row(option: str, value: str, rc: int, message: str = "") -> dict:
        return {"surface": "gtopt-set", "option": option, "value": value,
                "rc": rc, "message": message}  # fmt: skip

    normal = write(
        "n",
        [
            row("output_directory", "/nonexistent/dir/file", 0),
            row("input_directory", "../x", 0),
            row("model_options.use_single_bus", "true", 0),
        ],
    )
    secure = write(
        "s",
        [
            row("output_directory", "/nonexistent/dir/file", 2,
                "path sandbox: refusing to write ... outside the sandbox root "
                "'/root/tmp/work/c-1' (exit 2)"),
            row("input_directory", "../x", 0),
            row("model_options.use_single_bus", "true", 0),
        ],
    )  # fmt: skip
    rep = fuzz_options.secure_mode_report(normal, secure)
    assert rep["gtopt-set:output_directory"]["secure_mode"] == "refused"
    # The machine's own directories never reach the published catalogue.
    assert rep["gtopt-set:output_directory"]["refused"] == [
        (
            "/nonexistent/dir/file: path sandbox: refusing to write ... "
            "outside the sandbox root '<path>' (exit 2)"
        )
    ]
    assert rep["gtopt-set:input_directory"]["secure_mode"] == "allowed-outside-path"
    assert rep["gtopt-set:model_options.use_single_bus"]["secure_mode"] == "allowed"
    rc = fuzz_options.main(["--secure-report", str(normal), str(secure)])
    assert rc == 0
    assert (secure / "secure_mode.json").is_file()


def _case(mode: str, value: str = "") -> fuzz_options.FuzzCase:
    return fuzz_options.FuzzCase("py-cli", "tool", "<baseline>", value, [], mode=mode)


def test_check_baseline_requires_rc0_and_json() -> None:
    """[regresión] rc 2 for "no subcommand" / "unrecognized --check-options"
    was classified ok, which hid --check-options failing in every CLI with
    subcommands: a baseline (required arguments only) must give rc 0 and
    the JSON, and a check-mode rc 0 must print the JSON."""
    doc = '{"tool": "t", "options": {"a": 1}}'
    err = "tool: error: unrecognized arguments: --check-options\n"
    assert fuzz_options.classify(_case("check-baseline"), 2, "", err)[0] == "baseline"
    assert fuzz_options.classify(_case("check-baseline"), 0, "", "")[0] == "no-json"
    assert fuzz_options.classify(_case("check-baseline"), 0, doc, "")[0] == "ok"
    # the batch runner keeps only the tail of stdout: it reports json_ok
    assert (
        fuzz_options.classify(_case("check-baseline"), 0, "...", "", json_ok=True)[0]
        == "ok"
    )
    assert fuzz_options.classify(_case("check"), 0, "converted", "")[0] == "no-json"
    assert fuzz_options.classify(_case("check"), 2, "", "error: --x")[0] == "ok"
    # a placeholder its own type refuses is a harness limit, not a failure
    refused = "tool: error: argument --date: not a date: 'x'\n"
    assert (
        fuzz_options.classify(_case("check-baseline", "--date"), 2, "", refused)[0]
        == "ok"
    )


def test_py_cli_check_options_after_subcommand() -> None:
    """Subcommand options are fuzzed with --check-options AFTER the
    subcommand, and a top-level option of a tool with subcommands gets a
    valid subcommand appended."""
    flag = {"opts": ["--check-options"], "dest": "check_options", "required": False,
            "nargs": "0", "choices": None, "type": None,
            "kind": "_StoreTrueAction", "sub": None}  # fmt: skip
    hours = {"opts": ["--hours"], "dest": "hours", "required": False,
             "nargs": "None", "choices": None, "type": "int",
             "kind": "_StoreAction", "sub": None}  # fmt: skip
    inp = {"opts": [], "dest": "input", "required": True, "nargs": "None",
           "choices": None, "type": None, "kind": "_StoreAction", "sub": None}  # fmt: skip
    sub = {"opts": [], "dest": "cmd", "required": True, "nargs": "'A...'",
           "choices": None, "type": None, "kind": "_SubParsersAction",
           "sub": {"convert": [flag, hours, inp]}}  # fmt: skip
    top = [flag, {**hours, "opts": ["--top"]}, sub]
    cases = fuzz_options.gen_py_cli({"tool": "m:main"}, {"tool": top})
    tails = {
        (c.option, c.mode): c.argv[5:]
        for c in cases
        if (c.mode == "check-baseline") or (c.mode == "check" and c.value == "1")
    }
    assert tails[("<baseline> convert", "check-baseline")] == [
        "convert", "--check-options", "x",
    ]  # fmt: skip
    assert tails[("<baseline>", "check-baseline")] == [
        "--check-options", "convert", "x",
    ]  # fmt: skip
    assert tails[("--hours", "check")] == [
        "convert", "--check-options", "--hours", "1", "x",
    ]  # fmt: skip
    assert tails[("--top", "check")] == [
        "--check-options", "--top", "1", "convert", "x",
    ]  # fmt: skip


def test_python_subcommand_baselines(tmp_path: Path) -> None:
    """Every parser of a CLI with subcommands passes its baseline."""
    out = tmp_path / "fz"
    rc = fuzz_options.main(
        [
            "--surfaces", "py-cli", "--tools", "^ameba2gtopt$",
            "--options", "^<baseline>", "-j", "2",
            "--out", str(out), "--workdir", str(tmp_path / "w"),
            "--python", sys.executable,
        ]
    )  # fmt: skip
    summary = _summary(out)
    assert summary["cases"] >= 3, summary  # top level, convert, compare
    assert rc == 0, summary
