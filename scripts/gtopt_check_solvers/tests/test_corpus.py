# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the small-case solver corpus runner (``--corpus``)."""

from __future__ import annotations

import gzip
import json
import lzma
import math
import os
import stat
import sys
from pathlib import Path
from typing import Any

import pytest
import zstandard

from gtopt_check_solvers import _corpus as corpus
from gtopt_check_solvers import _corpus_cli as ccli
from gtopt_check_solvers import _corpus_report as report
from gtopt_check_solvers._corpus import (
    CorpusEntry,
    CorpusError,
    ProcRun,
    RunConfig,
    RunResult,
)
from gtopt_check_solvers._solver_tests import SolverListing
from gtopt_check_solvers.gtopt_check_solvers import main

REPO_ROOT = Path(__file__).resolve().parents[3]
CORPUS_DIR = REPO_ROOT / "test" / "fixtures" / "solver_corpus"

# ---------------------------------------------------------------------------
# Fakes: a gtopt binary and native CLIs as small Python scripts
# ---------------------------------------------------------------------------

_FAKE_GTOPT = r"""
import json, os, signal, sys, time
argv = sys.argv[1:]
if argv == ["--solvers"]:
    print("Available LP solvers:")
    for s in os.environ.get("FAKE_SOLVERS", "highs,cplex").split(","):
        print("  " + s)
    print()
    print("Plugin details:")
    print("    highs      runtime 1.16.1, compiled 1.16.1 (match), /x")
    print()
    print("Available NLP solvers (kind nlp):")
    print("  ipopt")
    sys.exit(0)
out = None
solver = "highs"
for i, a in enumerate(argv):
    if a.startswith("output_directory="):
        out = a.split("=", 1)[1]
    if a == "--solver":
        solver = argv[i + 1]
mode = os.environ.get("FAKE_MODE_" + solver.upper(),
                      os.environ.get("FAKE_MODE", "optimal"))
if mode == "crash":
    os.kill(os.getpid(), signal.SIGSEGV)
if mode == "banner":
    sys.stderr.write("gtopt: fatal SIGABRT\n")
    sys.exit(3)
if mode == "error":
    sys.stderr.write("boom\n")
    sys.exit(3)
if mode == "sleep":
    time.sleep(30)
if mode == "slowterm":
    def _late(*_):
        time.sleep(1.0)
        sys.exit(4)
    signal.signal(signal.SIGTERM, _late)
    time.sleep(30)
if argv == ["--help"]:
    if not os.environ.get("FAKE_NO_SOLVE_MPS"):
        print("  --solve-mps arg   read an MPS file, solve it, exit")
    sys.exit(0)
if "--solve-mps" in argv:
    log = os.environ.get("FAKE_ARGV_LOG")
    if log:
        with open(log, "w") as fh:
            fh.write("\n".join(argv))
    print("file: " + argv[argv.index("--solve-mps") + 1])
    print("solver: %s/9.9.9" % solver)
    if mode == "optimal":
        print("status: optimal")
        print("objective: " + os.environ.get("FAKE_OBJ", "100.0"))
        sys.exit(0)
    print("status: " + {"infeasible": "infeasible"}.get(mode, "not_optimal"))
    sys.exit(1)
os.makedirs(out, exist_ok=True)
with open(os.path.join(out, "solver_status.json"), "w") as fh:
    json.dump({"solver": solver + "/9.9.9"}, fh)
status, obj = {
    "optimal": (0, os.environ.get("FAKE_OBJ", "100.0")),
    "infeasible": (-1, "6000"),
    "unbounded": (-1, "0"),
    "limit": (3, "0"),
}[mode]
with open(os.path.join(out, "solution.csv"), "w") as fh:
    fh.write("scene,phase,status,obj_value\n0,0,%d,%s\n" % (status, obj))
if mode == "infeasible":
    print("  non-optimal     : 1 (primal infeasible=1)")
    sys.exit(1)
if mode == "unbounded":
    os.makedirs(os.path.join(out, "logs"), exist_ok=True)
    with open(os.path.join(out, "logs", "gtopt_1.log"), "w") as fh:
        fh.write("  non-optimal     : 1 (dual infeasible=1)\n")
    sys.exit(1)
"""

_HIGHS_LP_LOG = """Running HiGHS 1.16.1 (git hash: ae2dc9e): Copyright
Model status        : Optimal
Objective value     :  7.9419600000e+02
"""

_HIGHS_MIP_LOG = """Running HiGHS 1.16.1 (git hash: ae2dc9e)
Solving report
  Model             uc_small
  Status            Optimal
  Primal bound      11.06
  Dual bound        11.06
"""

_CPLEX_LOG = """Welcome to IBM(R) ILOG(R) CPLEX(R) Interactive Optimizer 22.1.1.0
CPLEX> MIP - Integer optimal solution:  Objective =  1.1060000000e+01
"""

_CUOPT_LP_LOG = """Status: Optimal   Objective: 7.94196000e+02  Iterations: 233
"""

_CUOPT_MIP_LOG = """Optimal solution found.
Best objective 1.106000e+01, best bound 1.106000e+01, gap 0.00%.
"""


def _script(path: Path, body: str) -> Path:
    path.write_text(f"#!{sys.executable}\n{body}", encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


def _fake_gtopt(tmp_path: Path) -> str:
    return str(_script(tmp_path / "gtopt", _FAKE_GTOPT))


def _fake_cli(tmp_path: Path, name: str, log_text: str, code: int = 0) -> str:
    body = (
        "import os, signal, sys\n"
        "if '--version' in sys.argv or 'quit' in sys.argv:\n"
        f"    print({log_text!r}.splitlines()[0]); sys.exit(0)\n"
        "if os.environ.get('FAKE_NATIVE_CRASH'):\n"
        "    os.kill(os.getpid(), signal.SIGSEGV)\n"
        f"sys.stdout.write({log_text!r})\n"
        f"sys.exit({code})\n"
    )
    return str(_script(tmp_path / name, body))


def _meta(**over: Any) -> dict[str, Any]:
    meta: dict[str, Any] = {
        "schema": 1,
        "id": "c1",
        "class": "LP",
        "problem": "case.json",
        "reference": {"status": "optimal", "objective": 100.0, "rel_tol": 1e-6},
    }
    meta.update(over)
    return meta


def _write_entry(root: Path, meta: dict[str, Any], files: tuple[str, ...] = ()) -> Path:
    d = root / meta["id"]
    d.mkdir(parents=True, exist_ok=True)
    (d / "meta.json").write_text(json.dumps(meta), encoding="utf-8")
    for name in files:
        (d / name).write_text("{}", encoding="utf-8")
    return d


def _entry(tmp_path: Path, **over: Any) -> CorpusEntry:
    meta = _meta(**over)
    files = ("case.json",) if meta.get("problem") == "case.json" else ()
    return corpus.load_entry(_write_entry(tmp_path / "corpus", meta, files))


def _cfg(tmp_path: Path, **over: Any) -> RunConfig:
    cfg = RunConfig(gtopt_bin=_fake_gtopt(tmp_path), work_root=tmp_path / "work")
    for key, val in over.items():
        setattr(cfg, key, val)
    return cfg


# ---------------------------------------------------------------------------
# The real corpus
# ---------------------------------------------------------------------------


class TestRealCorpus:
    def test_every_entry_loads(self):
        entries = corpus.load_corpus(CORPUS_DIR, REPO_ROOT)
        assert entries, "the corpus is empty"
        for e in entries:
            if e.kind == "gtopt":
                assert e.problem is not None, e.missing
            for kf in e.known_failures:
                assert kf.issue, f"{e.id}: known failure without an issue"
            assert e.issues, f"{e.id}: no issue link"

    def test_external_cases_skip_without_solver_corpus_dir(self, tmp_path, monkeypatch):
        """A case checkout without misc/solver_corpus/ (the public one) skips them.

        tools/cases.lock pins the development case repository, which holds
        the large MPS reproducers; the public gtopt-cases does not.  Every
        external entry must then load, report why it is missing and be
        skipped -- never a corpus error or a failed verdict.
        """
        cases = tmp_path / "gtopt-cases"
        (cases / "cases").mkdir(parents=True)
        monkeypatch.setenv("GTOPT_CASES_DIR", str(cases))
        entries = corpus.load_corpus(CORPUS_DIR, REPO_ROOT)
        external = [
            e
            for e in entries
            if "external"
            in json.loads((e.directory / "meta.json").read_text(encoding="utf-8"))
        ]
        assert external, "no external corpus entry left to check"
        cfg = corpus.RunConfig(gtopt_bin="gtopt", work_root=tmp_path / "work")
        for e in external:
            assert e.problem is None
            assert "not in this case checkout" in e.missing, e.missing
            for path in ("gtopt", "native"):
                assert corpus.skip_reason(e, "highs", cfg, path=path, has_gpu=True)
        monkeypatch.delenv("GTOPT_CASES_DIR")
        for e in corpus.load_corpus(CORPUS_DIR, REPO_ROOT):
            if e.id in {x.id for x in external} or e.kind != "gtopt":
                continue
            assert e.problem is not None, e.missing

    def test_every_entry_has_a_readme(self):
        for meta in CORPUS_DIR.glob("*/meta.json"):
            assert (meta.parent / "README.md").is_file(), meta.parent.name

    def test_meta_files_are_small(self):
        for path in CORPUS_DIR.rglob("*"):
            if path.is_file():
                assert path.stat().st_size < 256 * 1024, path


# ---------------------------------------------------------------------------
# Loading
# ---------------------------------------------------------------------------


class TestLoadEntry:
    def test_minimal_entry(self, tmp_path):
        e = _entry(tmp_path)
        assert e.id == "c1"
        assert e.kind == "gtopt"
        assert e.problem is not None and e.problem.name == "case.json"
        assert e.objective == pytest.approx(100.0)
        assert e.stall_seconds == corpus.DEFAULT_STALL_SECONDS

    def test_full_entry(self, tmp_path):
        e = _entry(
            tmp_path,
            args=["--set", "a=1"],
            solver_args={"highs": ["--x"]},
            solver_env={"cuopt": {"M": "barrier"}},
            native_args={"cuopt": ["--presolve", "0"]},
            unsupported=["cbc"],
            issues=["o/r#1"],
            stall_seconds=5,
            known_failures=[
                {
                    "solver": "cuopt",
                    "outcome": "wrong_obj",
                    "versions": ["26.10"],
                    "issue": "#1",
                    "hang": True,
                    "path": "gtopt",
                }
            ],
        )
        assert e.solver_env == {"cuopt": {"M": "barrier"}}
        assert e.known_failures[0].hang
        assert e.known_failure("cuopt", "26.10.1", "gtopt") is not None
        assert e.known_failure("cuopt", "26.10.1", "native") is None
        assert e.known_failure("cuopt", "26.12.0", "gtopt") is None
        assert e.known_failure("highs", "26.10.1", "gtopt") is None

    def test_problem_ref(self, tmp_path):
        (tmp_path / "cases").mkdir()
        (tmp_path / "cases" / "x.json").write_text("{}")
        meta = _meta(problem_ref="cases/x.json")
        del meta["problem"]
        d = _write_entry(tmp_path / "corpus", meta)
        assert corpus.load_entry(d, tmp_path).problem == tmp_path / "cases" / "x.json"
        assert "needs the checkout root" in corpus.load_entry(d, None).missing
        meta["problem_ref"] = "cases/none.json"
        d = _write_entry(tmp_path / "corpus", meta)
        assert "not found" in corpus.load_entry(d, tmp_path).missing

    @pytest.mark.parametrize("bad", ["../x.json", "/etc/passwd", "a/../../x", ""])
    @pytest.mark.parametrize("key", ["problem", "problem_ref", "external"])
    def test_paths_confined_to_their_directory(self, tmp_path, monkeypatch, key, bad):
        monkeypatch.setenv("GTOPT_CASES_DIR", str(tmp_path / "cases"))
        meta = _meta()
        del meta["problem"]
        meta[key] = {"path": bad} if key == "external" else bad
        if key == "external":
            meta["kind"] = "mps"
        d = _write_entry(tmp_path / "corpus", meta)
        with pytest.raises(corpus.CorpusError, match="relative path inside"):
            corpus.load_entry(d, tmp_path)

    def test_problem_missing_file(self, tmp_path):
        d = _write_entry(tmp_path / "corpus", _meta())
        assert "not found" in corpus.load_entry(d).missing

    def test_external(self, tmp_path, monkeypatch):
        data = tmp_path / "cases" / "a" / "p.mps.xz"
        data.parent.mkdir(parents=True)
        data.write_bytes(b"x")
        meta = _meta(kind="mps", external={"path": "a/p.mps.xz"})
        del meta["problem"]
        d = _write_entry(tmp_path / "corpus", meta)
        monkeypatch.delenv("GTOPT_CASES_DIR", raising=False)
        assert "GTOPT_CASES_DIR not set" in corpus.load_entry(d).missing
        monkeypatch.setenv("GTOPT_CASES_DIR", str(tmp_path / "cases"))
        assert corpus.load_entry(d).problem == data
        meta["external"]["sha256"] = corpus.file_sha256(data)
        d = _write_entry(tmp_path / "corpus", meta)
        assert corpus.load_entry(d).problem == data
        meta["external"]["sha256"] = "0" * 64
        d = _write_entry(tmp_path / "corpus", meta)
        assert "sha256 differs" in corpus.load_entry(d).missing
        meta["external"]["path"] = "a/none"
        d = _write_entry(tmp_path / "corpus", meta)
        assert "not found" in corpus.load_entry(d).missing

    @pytest.mark.parametrize(
        ("over", "message"),
        [
            ({"schema": 2}, "schema"),
            ({"id": "other"}, "directory name"),
            ({"class": "QP"}, "class"),
            ({"kind": "lp"}, "kind"),
            ({"reference": {"status": "weird"}}, "reference.status"),
            ({"reference": {"status": "optimal"}}, "objective required"),
            ({"issues": "x"}, "list of strings"),
            ({"known_failures": {}}, "expected a list"),
            ({"known_failures": [1]}, "expected an object"),
            ({"known_failures": [{"solver": "a", "outcome": "ok"}]}, "invalid"),
            ({"known_failures": [{"solver": "a", "outcome": "x"}]}, "invalid"),
            ({"known_failures": [{"solver": "a", "outcome": [1]}]}, "list of strings"),
            (
                {"known_failures": [{"solver": "a", "outcome": ["crash", "ok"]}]},
                "invalid",
            ),
            (
                {"known_failures": [{"solver": "a", "outcome": "crash", "path": "x"}]},
                "path must be",
            ),
            ({"known_failures": [{"outcome": "crash"}]}, "missing key 'solver'"),
            ({"interrupt": 5}, "interrupt needs"),
            ({"kind": "mps", "interrupt": {}}, "interrupt needs"),
            ({"interrupt": {"after_seconds": 1}}, "max_latency_seconds"),
        ],
    )
    def test_invalid(self, tmp_path, over, message):
        meta = _meta()
        meta.update(over)
        d = tmp_path / "corpus" / "c1"
        d.mkdir(parents=True)
        (d / "meta.json").write_text(json.dumps(meta))
        (d / "case.json").write_text("{}")
        with pytest.raises(CorpusError, match=message):
            corpus.load_entry(d)

    def test_no_problem_key(self, tmp_path):
        meta = _meta()
        del meta["problem"]
        d = _write_entry(tmp_path / "corpus", meta)
        with pytest.raises(CorpusError, match="one of problem"):
            corpus.load_entry(d)

    def test_bad_json_and_top_level(self, tmp_path):
        d = tmp_path / "c1"
        d.mkdir()
        (d / "meta.json").write_text("{bad")
        with pytest.raises(CorpusError):
            corpus.load_entry(d)
        (d / "meta.json").write_text("[]")
        with pytest.raises(CorpusError, match="object"):
            corpus.load_entry(d)
        with pytest.raises(CorpusError):
            corpus.load_entry(tmp_path / "missing")

    def test_infeasible_reference_needs_no_objective(self, tmp_path):
        e = _entry(tmp_path, reference={"status": "infeasible"})
        assert e.objective is None
        assert e.expected_status == "infeasible"

    def test_load_corpus_filter(self, tmp_path):
        root = tmp_path / "corpus"
        _write_entry(root, _meta(id="a"), ("case.json",))
        _write_entry(root, _meta(id="b"), ("case.json",))
        assert [e.id for e in corpus.load_corpus(root)] == ["a", "b"]
        assert [e.id for e in corpus.load_corpus(root, only=["b"])] == ["b"]
        with pytest.raises(CorpusError, match="unknown corpus case"):
            corpus.load_corpus(root, only=["b", "zz"])


# ---------------------------------------------------------------------------
# Classification and verdicts
# ---------------------------------------------------------------------------


class TestClassify:
    def test_objective_ok(self, tmp_path):
        e = _entry(tmp_path)
        assert corpus.objective_ok(e, 100.00001)
        assert not corpus.objective_ok(e, 101.0)
        assert not corpus.objective_ok(e, None)
        assert not corpus.objective_ok(e, math.nan)

    def test_objective_ok_without_reference(self, tmp_path):
        e = _entry(tmp_path, reference={"status": "infeasible"})
        assert not corpus.objective_ok(e, 1.0)

    def test_bound_invalid(self, tmp_path):
        e = _entry(tmp_path)
        assert corpus.bound_invalid(e, 101.0)
        assert not corpus.bound_invalid(e, 100.0)
        assert not corpus.bound_invalid(e, None)
        assert not corpus.bound_invalid(e, math.inf)
        e.objective = None
        assert not corpus.bound_invalid(e, 1e9)

    def test_objective_error(self):
        assert corpus.objective_error(101.0, 100.0) == pytest.approx(0.01)
        assert corpus.objective_error(0.5, 0.0) == pytest.approx(0.5)

    def test_classify_optimal(self, tmp_path):
        e = _entry(tmp_path)
        assert corpus.classify(e, "optimal", 100.0) == "ok"
        assert corpus.classify(e, "optimal", 90.0) == "wrong_obj"
        assert corpus.classify(e, "infeasible", None) == "infeasible"
        assert corpus.classify(e, "unbounded", None) == "unbounded"
        assert corpus.classify(e, "not_optimal", None) == "not_optimal"
        assert corpus.classify(e, "weird", None) == "error"

    def test_classify_infeasible_expected(self, tmp_path):
        e = _entry(tmp_path, reference={"status": "infeasible"})
        assert corpus.classify(e, "infeasible", None) == "ok"
        assert corpus.classify(e, "optimal", 5.0) == "wrong_obj"

    def _result(self, outcome: str, **kw: Any) -> RunResult:
        return RunResult(case="c1", solver="cuopt", path="gtopt", outcome=outcome, **kw)

    def test_verdicts(self, tmp_path):
        plain = _entry(tmp_path)
        assert corpus.apply_verdict(self._result("ok"), plain).verdict == "PASS"
        assert corpus.apply_verdict(self._result("crash"), plain).verdict == "FAIL"
        assert corpus.apply_verdict(self._result("skip"), plain).verdict == "SKIP"
        known = _entry(
            tmp_path,
            known_failures=[
                {
                    "solver": "cuopt",
                    "outcome": ["wrong_obj", "wrong_bound"],
                    "issue": "#9",
                }
            ],
        )
        r = corpus.apply_verdict(self._result("wrong_bound"), known)
        assert r.verdict == "XFAIL"
        r = corpus.apply_verdict(self._result("wrong_obj"), known)
        assert (r.verdict, r.known_issue) == ("XFAIL", "#9")
        assert corpus.apply_verdict(self._result("ok"), known).verdict == "XPASS"
        assert corpus.apply_verdict(self._result("crash"), known).verdict == "FAIL"

    def test_stall_flag_hits_known_stall(self, tmp_path):
        known = _entry(
            tmp_path, known_failures=[{"solver": "cuopt", "outcome": "stall"}]
        )
        r = corpus.apply_verdict(self._result("ok", stalled=True), known)
        assert r.verdict == "XFAIL"
        r = corpus.apply_verdict(
            self._result("ok", stalled=True), known, stall_hits_known=False
        )
        assert r.verdict == "XPASS"

    def test_to_json_drops_nan(self):
        r = RunResult(
            case="c", solver="s", path="gtopt", outcome="ok", objective=math.nan
        )
        assert r.to_json()["objective"] is None
        r.objective = 1.0
        assert r.to_json()["objective"] == 1.0


# ---------------------------------------------------------------------------
# Process helpers
# ---------------------------------------------------------------------------


class TestProcess:
    def test_signal_name(self):
        assert corpus.signal_name(None) == ""
        assert corpus.signal_name(0) == ""
        assert corpus.signal_name(1) == ""
        assert corpus.signal_name(-11) == "SIGSEGV"
        assert corpus.signal_name(139) == "SIGSEGV"
        assert corpus.signal_name(-200) == "signal 200"

    def test_crash_signal_from_banner(self):
        proc = ProcRun(3, "", "gtopt: fatal SIGSEGV in x", 0.1)
        assert corpus.crash_signal(proc) == "SIGSEGV"
        assert corpus.crash_signal(ProcRun(1, "", "plain", 0.1)) == ""
        assert corpus.crash_signal(ProcRun(-6, "", "", 0.1)) == "SIGABRT"

    def test_run_process_missing_binary(self, tmp_path):
        proc = corpus.run_process(
            [str(tmp_path / "nope")], cwd=tmp_path, env={}, log_dir=tmp_path / "l"
        )
        assert proc.returncode is None
        assert "cannot run" in proc.stderr

    def test_run_process_kill_after(self, tmp_path):
        exe = _script(tmp_path / "slow", "import time\ntime.sleep(30)\n")
        proc = corpus.run_process(
            [str(exe)],
            cwd=tmp_path,
            env=dict(os.environ),
            log_dir=tmp_path / "l",
            kill_after=0.5,
        )
        assert proc.killed
        assert proc.wall_s < 20

    def test_missing_problem_is_an_error(self, tmp_path):
        e = _entry(tmp_path)
        e.problem = None
        with pytest.raises(CorpusError):
            corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path))
        with pytest.raises(CorpusError):
            corpus.run_native_entry(e, "highs", _cfg(tmp_path))

    def test_tail(self):
        assert corpus._tail("x" * 1000) == "x" * corpus._MAX_DETAIL
        assert corpus._tail(" a ") == "a"


# ---------------------------------------------------------------------------
# gtopt path
# ---------------------------------------------------------------------------


class TestGtoptPath:
    def test_status_mapping(self):
        assert corpus.gtopt_status([{"status": "0"}], "") == "optimal"
        assert corpus.gtopt_status([{"status": "1"}], "") == "infeasible"
        assert corpus.gtopt_status([{"status": "2"}], "") == "unbounded"
        assert corpus.gtopt_status([{"status": "x"}], "") == "not_optimal"
        assert corpus.gtopt_status([], "") == "not_optimal"
        text = "non-optimal     : 1 (primal infeasible=1)"
        assert corpus.gtopt_status([{"status": "-1"}], text) == "infeasible"
        text = "non-optimal     : 1 (dual infeasible=1)"
        assert corpus.gtopt_status([{"status": "-1"}], text) == "unbounded"

    def test_objective_sum(self):
        rows = [{"obj_value": "1.5"}, {"obj_value": "2"}]
        assert corpus.gtopt_objective(rows) == pytest.approx(3.5)
        assert corpus.gtopt_objective([]) is None
        assert corpus.gtopt_objective([{"obj_value": "x"}]) is None

    def test_solver_version(self, tmp_path):
        assert corpus.gtopt_solver_version(tmp_path) == ("", "")
        (tmp_path / "solver_status.json").write_text("[1]")
        assert corpus.gtopt_solver_version(tmp_path) == ("", "")
        (tmp_path / "solver_status.json").write_text('{"solver": "highs/1.16.1"}')
        assert corpus.gtopt_solver_version(tmp_path) == ("highs", "1.16.1")

    def test_read_solution_rows_missing(self, tmp_path):
        assert not corpus.read_solution_rows(tmp_path)

    @pytest.mark.parametrize(
        ("mode", "outcome", "status"),
        [
            ("optimal", "ok", "optimal"),
            ("infeasible", "infeasible", "infeasible"),
            ("unbounded", "unbounded", "unbounded"),
            ("limit", "not_optimal", "not_optimal"),
            ("crash", "crash", ""),
            ("banner", "crash", ""),
            ("error", "error", ""),
        ],
    )
    def test_run_modes(self, tmp_path, monkeypatch, mode, outcome, status):
        monkeypatch.setenv("FAKE_MODE", mode)
        e = _entry(tmp_path)
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path))
        assert (r.outcome, r.status) == (outcome, status)
        if mode == "optimal":
            assert r.solver_version == "9.9.9"
            assert r.objective == pytest.approx(100.0)
            assert r.rel_err == pytest.approx(0.0)

    def test_wrong_objective_and_env(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "optimal")
        e = _entry(tmp_path, solver_env={"highs": {"FAKE_OBJ": "101"}})
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path))
        assert r.outcome == "wrong_obj"
        assert r.rel_err == pytest.approx(0.01)

    def test_kill_after_and_stall_flag(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "sleep")
        e = _entry(tmp_path)
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path, kill_after=0.5))
        assert r.outcome == "stall"
        assert r.stalled
        monkeypatch.setenv("FAKE_MODE", "optimal")
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path, stall_seconds=0.0))
        assert r.outcome == "ok" and r.stalled

    def test_interrupt_fast_stop(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "sleep")
        e = _entry(
            tmp_path, interrupt={"after_seconds": 0.5, "max_latency_seconds": 10}
        )
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path))
        # Killed by our own SIGTERM: not a crash, a fast stop.
        assert r.outcome == "ok"
        assert "after SIGTERM" in r.detail

    def test_interrupt_slow_stop(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "slowterm")
        e = _entry(
            tmp_path, interrupt={"after_seconds": 0.5, "max_latency_seconds": 0.2}
        )
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path))
        assert r.outcome == "slow_interrupt"
        assert "exit 4" in r.detail

    def test_interrupt_after_the_solve(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "optimal")
        e = _entry(tmp_path, interrupt={"after_seconds": 20, "max_latency_seconds": 1})
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path))
        assert r.outcome == "ok"
        assert "finished before the interrupt" in r.detail

    def test_interrupt_crash_is_a_crash(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "crash")
        e = _entry(tmp_path, interrupt={"after_seconds": 5, "max_latency_seconds": 1})
        assert corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path)).outcome == "crash"

    def test_interrupt_with_kill_after(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "slowterm")
        e = _entry(
            tmp_path, interrupt={"after_seconds": 0.3, "max_latency_seconds": 0.1}
        )
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path, kill_after=0.2))
        assert r.outcome == "slow_interrupt"
        assert "did not stop within 0.2 s" in r.detail and r.stalled

    def test_interrupt_without_kill_after_is_bounded(self, tmp_path, monkeypatch):
        """A run that ignores SIGTERM is killed after the default cap."""
        monkeypatch.setenv("FAKE_MODE", "slowterm")
        monkeypatch.setattr(corpus, "DEFAULT_INTERRUPT_KILL_AFTER", 0.2)
        e = _entry(
            tmp_path, interrupt={"after_seconds": 0.3, "max_latency_seconds": 0.1}
        )
        r = corpus.run_gtopt_entry(e, "highs", _cfg(tmp_path))
        assert r.outcome == "slow_interrupt"
        assert "did not stop within 0.2 s" in r.detail

    def test_work_dir_is_recreated(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "optimal")
        e = _entry(tmp_path)
        cfg = _cfg(tmp_path)
        corpus.run_gtopt_entry(e, "highs", cfg)
        r = corpus.run_gtopt_entry(e, "highs", cfg)
        assert r.outcome == "ok"


# ---------------------------------------------------------------------------
# Native path
# ---------------------------------------------------------------------------


class TestNativeParsers:
    def test_highs(self):
        lp = corpus.parse_highs(_HIGHS_LP_LOG)
        assert (lp.status, lp.objective, lp.version) == ("optimal", 794.196, "1.16.1")
        mip = corpus.parse_highs(_HIGHS_MIP_LOG)
        assert (mip.status, mip.objective, mip.bound) == ("optimal", 11.06, 11.06)
        assert corpus.parse_highs("HiGHS version 1.16.1 Githash").version == "1.16.1"
        assert corpus.parse_highs("nothing").status == "not_optimal"
        inf = corpus.parse_highs("Model status        : Infeasible\n")
        assert inf.status == "infeasible"

    def test_cplex(self):
        p = corpus.parse_cplex(_CPLEX_LOG)
        assert (p.status, p.objective, p.version) == ("optimal", 11.06, "22.1.1.0")
        inf = corpus.parse_cplex("MIP - Integer infeasible.\n")
        assert (inf.status, inf.objective) == ("infeasible", None)
        assert corpus.parse_cplex("Dual infeasible due to empty column\n").status == (
            "unbounded"
        )
        assert corpus.parse_cplex("nothing\n").status == "not_optimal"
        assert corpus.parse_cplex("x Objective = 5 yy\n").status == "not_optimal"

    def test_cuopt(self):
        lp = corpus.parse_cuopt("cuOpt 26.10.1\n" + _CUOPT_LP_LOG)
        assert (lp.status, lp.objective, lp.version) == ("optimal", 794.196, "26.10.1")
        mip = corpus.parse_cuopt(_CUOPT_MIP_LOG)
        assert (mip.status, mip.objective, mip.bound) == ("optimal", 11.06, 11.06)
        assert corpus.parse_cuopt("Problem is infeasible\n").status == "infeasible"
        assert corpus.parse_cuopt("hang\n").status == "not_optimal"
        # No "Optimal" line, but the gap closed: finished (cuOpt 26.10).
        done = "Best objective 1.430723e+03, best bound 1.433228e+03, gap 0.00%.\n"
        p = corpus.parse_cuopt(done)
        assert (p.status, p.objective, p.bound) == ("optimal", 1430.723, 1433.228)
        open_gap = "Best objective 1.5e+03, best bound 1.4e+03, gap 6.67%.\n"
        assert corpus.parse_cuopt(open_gap).status == "not_optimal"

    def test_status_word_and_float(self):
        assert corpus._status_word("Dual infeasible") == "unbounded"
        assert corpus._float("x") is None

    def test_native_command(self, tmp_path):
        mps = tmp_path / "p.mps"
        assert corpus.native_command("highs", "h", mps, [])[-1] == str(mps)
        assert corpus.native_command("cplex", "c", mps, ["set x 1"])[-1] == "optimize"
        assert corpus.native_command("cuopt", "u", mps, ["--a"]) == [
            "u",
            "--a",
            str(mps),
        ]
        with pytest.raises(CorpusError):
            corpus.native_command("clp", "x", mps, [])

    def test_native_version(self, tmp_path):
        cli = _fake_cli(tmp_path, "highs", "HiGHS version 1.16.1 Githash x\n")
        assert corpus.native_version("highs", cli) == "1.16.1"
        assert corpus.native_version("highs", str(tmp_path / "none")) == ""
        assert corpus.native_version("clp", cli) == ""


class TestDecompress:
    @pytest.mark.parametrize("suffix", ["", ".xz", ".gz", ".zst"])
    def test_formats(self, tmp_path, suffix):
        raw = b"NAME x\nENDATA\n"
        src = tmp_path / f"p.mps{suffix}"
        if suffix == ".xz":
            src.write_bytes(lzma.compress(raw))
        elif suffix == ".gz":
            src.write_bytes(gzip.compress(raw))
        elif suffix == ".zst":
            src.write_bytes(zstandard.ZstdCompressor().compress(raw))
        else:
            src.write_bytes(raw)
        out = corpus.decompress_mps(src, tmp_path / "out")
        assert out.name == "p.mps"
        assert out.read_bytes() == raw


class TestNativeRun:
    def _mps_entry(self, tmp_path: Path, **over: Any) -> CorpusEntry:
        meta = _meta(kind="mps", problem="p.mps", **over)
        d = _write_entry(tmp_path / "corpus", meta)
        (d / "p.mps").write_text("NAME p\nENDATA\n")
        return corpus.load_entry(d)

    @pytest.mark.parametrize(
        ("solver", "log_text", "objective", "outcome"),
        [
            ("highs", _HIGHS_LP_LOG, 794.196, "ok"),
            ("cplex", _CPLEX_LOG, 11.06, "ok"),
            ("cuopt", _CUOPT_MIP_LOG, 11.06, "ok"),
            ("cuopt", _CUOPT_MIP_LOG, 11.5, "wrong_obj"),
            ("cuopt", _CUOPT_MIP_LOG, 11.0, "wrong_obj"),
            (
                "cuopt",
                "Best objective 1.430723e+03, best bound 1.433228e+03, gap 0.00%.\n",
                1430.7228,
                "wrong_bound",
            ),
        ],
    )
    def test_solvers(self, tmp_path, solver, log_text, objective, outcome):
        e = self._mps_entry(
            tmp_path, reference={"status": "optimal", "objective": objective}
        )
        cli = _fake_cli(tmp_path, solver, log_text)
        cfg = _cfg(tmp_path, native_clis={solver: cli})
        r = corpus.run_native_entry(e, solver, cfg)
        assert (r.outcome, r.path) == (outcome, "native")

    def test_version_fallback_crash_and_kill(self, tmp_path, monkeypatch):
        e = self._mps_entry(tmp_path)
        cli = _fake_cli(tmp_path, "cuopt", _CUOPT_MIP_LOG)
        cfg = _cfg(
            tmp_path, native_clis={"cuopt": cli}, native_versions={"cuopt": "26.10.1"}
        )
        assert corpus.run_native_entry(e, "cuopt", cfg).solver_version == "26.10.1"
        monkeypatch.setenv("FAKE_NATIVE_CRASH", "1")
        assert corpus.run_native_entry(e, "cuopt", cfg).outcome == "crash"
        monkeypatch.delenv("FAKE_NATIVE_CRASH")
        slow = _script(tmp_path / "slow", "import time\ntime.sleep(30)\n")
        cfg = _cfg(tmp_path, native_clis={"cuopt": str(slow)}, kill_after=0.5)
        assert corpus.run_native_entry(e, "cuopt", cfg).outcome == "stall"
        cfg = _cfg(tmp_path, native_clis={"cuopt": str(tmp_path / "missing")})
        assert corpus.run_native_entry(e, "cuopt", cfg).outcome == "error"


# ---------------------------------------------------------------------------
# Driver
# ---------------------------------------------------------------------------


class TestSolveMpsPath:
    def _mps_entry(self, tmp_path: Path, name: str = "p.mps", **over: Any):
        meta = _meta(id="m1", kind="mps", problem=name, **over)
        d = _write_entry(tmp_path / "corpus", meta)
        data = b"NAME\n"
        if name.endswith(".xz"):
            data = lzma.compress(data)
        (d / name).write_bytes(data)
        return corpus.load_entry(d)

    def test_parse_report(self):
        p = corpus.parse_solve_mps(
            "file: x\nsolver: highs/1.16.1\nstatus: optimal\nobjective: 7.5\n"
            "solve_seconds: 0.1\nnoise line\n"
        )
        assert (p.status, p.objective, p.version) == ("optimal", 7.5, "1.16.1")
        bad = corpus.parse_solve_mps("status: optimal\nobjective: abc\n")
        assert bad.objective is None
        assert corpus.parse_solve_mps("").status == ""

    def test_optimal_plain_file_is_passed_as_is(self, tmp_path, monkeypatch):
        log = tmp_path / "argv.txt"
        monkeypatch.setenv("FAKE_ARGV_LOG", str(log))
        monkeypatch.setenv("FAKE_MODE", "optimal")
        e = self._mps_entry(tmp_path, solver_args={"highs": ["--threads", "1"]})
        r = corpus.run_gtopt_mps_entry(e, "highs", _cfg(tmp_path))
        assert (r.outcome, r.path, r.solver_version) == ("ok", "gtopt", "9.9.9")
        argv = log.read_text().splitlines()
        assert argv[:4] == ["--solve-mps", str(e.problem), "--solver", "highs"]
        assert argv[-2:] == ["--threads", "1"]

    def test_xz_is_decompressed_first(self, tmp_path, monkeypatch):
        log = tmp_path / "argv.txt"
        monkeypatch.setenv("FAKE_ARGV_LOG", str(log))
        e = self._mps_entry(tmp_path, name="p.mps.xz")
        r = corpus.run_gtopt_mps_entry(e, "highs", _cfg(tmp_path))
        assert r.outcome == "ok"
        mps = Path(log.read_text().splitlines()[1])
        assert mps.name == "p.mps" and mps.read_bytes() == b"NAME\n"

    @pytest.mark.parametrize(
        ("mode", "outcome"),
        [
            ("infeasible", "infeasible"),
            ("limit", "not_optimal"),
            ("crash", "crash"),
            ("error", "error"),
        ],
    )
    def test_outcomes(self, tmp_path, monkeypatch, mode, outcome):
        monkeypatch.setenv("FAKE_MODE", mode)
        e = self._mps_entry(tmp_path)
        assert corpus.run_gtopt_mps_entry(e, "highs", _cfg(tmp_path)).outcome == outcome

    def test_kill_after(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "sleep")
        e = self._mps_entry(tmp_path)
        r = corpus.run_gtopt_mps_entry(e, "highs", _cfg(tmp_path, kill_after=0.3))
        assert r.outcome == "stall"

    def test_missing_problem(self, tmp_path):
        e = self._mps_entry(tmp_path)
        e.problem = None
        with pytest.raises(CorpusError):
            corpus.run_gtopt_mps_entry(e, "highs", _cfg(tmp_path))

    def test_probe(self, tmp_path, monkeypatch):
        gtopt = _fake_gtopt(tmp_path)
        assert corpus.gtopt_has_solve_mps(gtopt)
        monkeypatch.setenv("FAKE_NO_SOLVE_MPS", "1")
        assert not corpus.gtopt_has_solve_mps(gtopt)
        assert not corpus.gtopt_has_solve_mps(str(tmp_path / "no_such_gtopt"))


class TestDriver:
    def test_skip_reasons(self, tmp_path):
        cfg = _cfg(tmp_path)
        e = _entry(tmp_path)
        kw: dict[str, Any] = {"path": "gtopt", "has_gpu": True}
        assert corpus.skip_reason(e, "highs", cfg, **kw) == ""
        e.unsupported = ["highs"]
        assert "unsupported" in corpus.skip_reason(e, "highs", cfg, **kw)
        e.unsupported = []
        e.problem_class = "MIP"
        assert "LP-only" in corpus.skip_reason(e, "clp", cfg, **kw)
        assert "GPU" in corpus.skip_reason(e, "cuopt", cfg, path="gtopt", has_gpu=False)
        e.kind = "mps"
        assert corpus.skip_reason(e, "highs", cfg, **kw) == ""
        cfg.solve_mps = False
        assert "no --solve-mps" in corpus.skip_reason(e, "highs", cfg, **kw)
        assert "no native CLI" in corpus.skip_reason(
            e, "highs", cfg, path="native", has_gpu=True
        )
        e.missing = "gone"
        assert corpus.skip_reason(e, "highs", cfg, **kw) == "gone"

    def test_known_hang_skipped_without_kill_after(self, tmp_path):
        e = _entry(
            tmp_path,
            known_failures=[
                {"solver": "highs", "outcome": "stall", "hang": True, "issue": "#3"}
            ],
        )
        cfg = _cfg(tmp_path)
        reason = corpus.skip_reason(e, "highs", cfg, path="gtopt", has_gpu=True)
        assert "known hang (#3)" in reason
        cfg.kill_after = 10.0
        assert corpus.skip_reason(e, "highs", cfg, path="gtopt", has_gpu=True) == ""

    def test_entry_paths(self, tmp_path):
        e = _entry(tmp_path)
        assert corpus.entry_paths(e, native=True) == ["gtopt"]
        e.kind = "mps"
        assert corpus.entry_paths(e, native=False) == ["gtopt"]
        assert corpus.entry_paths(e, native=True) == ["gtopt", "native"]

    def test_run_corpus(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "optimal")
        monkeypatch.setenv("FAKE_MODE_CPLEX", "crash")
        lp = _entry(tmp_path)
        mps_meta = _meta(id="m1", kind="mps", problem="p.mps")
        d = _write_entry(tmp_path / "corpus", mps_meta)
        (d / "p.mps").write_text("NAME\n")
        mps = corpus.load_entry(d)
        seen: list[RunResult] = []
        results = corpus.run_corpus(
            [lp, mps],
            ["highs", "cplex"],
            _cfg(tmp_path),
            has_gpu=False,
            progress=seen.append,
        )
        verdicts = [(r.case, r.solver, r.path, r.verdict) for r in results]
        assert verdicts == [
            ("c1", "highs", "gtopt", "PASS"),
            ("c1", "cplex", "gtopt", "FAIL"),
            ("m1", "highs", "gtopt", "PASS"),
            ("m1", "cplex", "gtopt", "FAIL"),
        ]
        assert len(seen) == 4

    def test_run_corpus_native(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_OBJ", "794.196")
        meta = _meta(
            id="m1",
            kind="mps",
            problem="p.mps",
            reference={"status": "optimal", "objective": 794.196},
        )
        d = _write_entry(tmp_path / "corpus", meta)
        (d / "p.mps").write_text("NAME\n")
        cli = _fake_cli(tmp_path, "highs", _HIGHS_LP_LOG)
        results = corpus.run_corpus(
            [corpus.load_entry(d)],
            ["highs"],
            _cfg(tmp_path, native_clis={"highs": cli}),
            native=True,
        )
        assert [(r.path, r.verdict) for r in results] == [
            ("gtopt", "PASS"),
            ("native", "PASS"),
        ]

    def test_default_solver(self):
        assert corpus.default_solver(["clp", "highs"]) == "highs"
        assert corpus.default_solver(["cuopt"]) == ""

    def test_gpu_present_and_work_root(self):
        assert isinstance(corpus.gpu_present(), bool)
        root = corpus.default_work_root()
        assert root.is_dir()
        root.rmdir()


# ---------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------


def _r(case: str, solver: str, verdict: str, outcome: str, **kw: Any) -> RunResult:
    return RunResult(
        case=case,
        solver=solver,
        path=kw.pop("path", "gtopt"),
        outcome=outcome,
        verdict=verdict,
        **kw,
    )


class TestReport:
    def test_cells(self):
        assert report.cell_text(_r("a", "s", "SKIP", "skip")) == "skip"
        assert report.cell_text(_r("a", "s", "PASS", "ok")) == "ok"
        assert report.cell_text(_r("a", "s", "XPASS", "ok")) == "XPASS (fixed?)"
        cell = report.cell_text(_r("a", "s", "XFAIL", "wrong_obj", stalled=True))
        assert cell == "XFAIL wrong_obj +stall"

    def test_matrix_and_details(self):
        results = [
            _r("a", "highs", "PASS", "ok"),
            _r("a", "cuopt", "FAIL", "crash", detail="SIGSEGV", known_issue="#1"),
            _r(
                "b",
                "cuopt",
                "XFAIL",
                "wrong_obj",
                path="native",
                objective=2.0,
                expected=1.0,
                rel_err=1.0,
                solver_version="26.10.1",
            ),
            _r("b", "highs", "PASS", "ok", objective=1.0),
        ]
        header, rows = report.matrix_rows(results)
        assert header == ["case", "highs", "cuopt", "cuopt[native]"]
        assert rows[0] == ["a", "ok", "FAIL crash", "-"]
        text = report.format_matrix(results)
        assert "cuopt[native]" in text
        details = report.format_details(results)
        assert "SIGSEGV" in details and "[#1]" in details
        assert "rel_err=1.00e+00" in details and "26.10.1" in details
        assert "b / highs" not in details

    def test_summary_exit_and_json(self, tmp_path):
        ok = [_r("a", "s", "PASS", "ok"), _r("b", "s", "XFAIL", "crash")]
        assert report.exit_code(ok) == report.EXIT_OK
        xpass = [*ok, _r("c", "s", "XPASS", "ok")]
        assert report.exit_code(xpass) == report.EXIT_FAIL
        assert report.exit_code(xpass, strict_xpass=False) == report.EXIT_OK
        assert report.exit_code([_r("c", "s", "FAIL", "crash")]) == report.EXIT_FAIL
        assert report.summary(ok) == {
            "PASS": 1,
            "FAIL": 0,
            "XFAIL": 1,
            "XPASS": 0,
            "SKIP": 0,
        }
        doc = report.to_json(
            ok, gtopt_bin="g", versions={"s": "1"}, corpus_dir=tmp_path
        )
        out = tmp_path / "o" / "r.json"
        report.write_json(out, doc)
        loaded = json.loads(out.read_text())
        assert loaded["summary"]["PASS"] == 1
        assert loaded["results"][1]["outcome"] == "crash"


# ---------------------------------------------------------------------------
# CLI helpers and main()
# ---------------------------------------------------------------------------


class TestCliHelpers:
    def test_requested_solvers(self, monkeypatch):
        monkeypatch.delenv("GTOPT_TEST_SOLVERS", raising=False)
        monkeypatch.delenv("GTOPT_SOLVER", raising=False)
        assert ccli.requested_solvers(None) == ["auto"]
        assert ccli.requested_solvers(["highs", "highs", " "]) == ["highs"]
        monkeypatch.setenv("GTOPT_SOLVER", "cplex")
        assert ccli.requested_solvers(None) == ["cplex"]
        monkeypatch.setenv("GTOPT_TEST_SOLVERS", "highs, cbc")
        assert ccli.requested_solvers(None) == ["highs", "cbc"]

    def test_resolve_solvers(self):
        listing = SolverListing(solvers=["highs", "cplex"])
        out, missing = ccli.resolve_solvers(
            ["all", "auto", "highs", "cuopt", "gurobi"], listing, has_gpu=False
        )
        assert out == ["highs", "cplex", "cuopt"]
        assert missing == ["gurobi"]
        out, _ = ccli.resolve_solvers(["auto", "highs"], listing, has_gpu=False)
        assert out == ["cplex", "highs"]
        out, missing = ccli.resolve_solvers(
            ["auto"], SolverListing(solvers=["cuopt"]), has_gpu=True
        )
        assert (out, missing) == ([], ["auto"])
        out, missing = ccli.resolve_solvers(["cuopt"], listing, has_gpu=True)
        assert (out, missing) == ([], ["cuopt"])

    def test_native_clis(self, tmp_path, monkeypatch):
        cli = _fake_cli(tmp_path, "highs", _HIGHS_LP_LOG)
        monkeypatch.setenv("PATH", str(tmp_path))
        clis = ccli.native_clis(["cplex=~/c"], ["highs", "cplex", "clp", "cuopt"])
        assert clis["highs"] == cli
        assert clis["cplex"].endswith("/c") and "~" not in clis["cplex"]
        assert "cuopt" not in clis and "clp" not in clis
        with pytest.raises(CorpusError):
            ccli.native_clis(["bad"], [])

    def test_find_checkout_root(self, tmp_path):
        assert ccli.find_checkout_root() == REPO_ROOT
        assert ccli.find_checkout_root(tmp_path) is None


class TestMain:
    def _corpus(self, tmp_path: Path) -> Path:
        root = tmp_path / "corpus"
        _write_entry(root, _meta(id="a"), ("case.json",))
        return root

    def _run(self, tmp_path: Path, *extra: str) -> int:
        return main(
            [
                "--gtopt-bin",
                _fake_gtopt(tmp_path),
                "--corpus",
                str(self._corpus(tmp_path)),
                "--no-color",
                *extra,
            ]
        )

    def test_pass_and_json(self, tmp_path, monkeypatch):
        monkeypatch.setenv("FAKE_MODE", "optimal")
        out = tmp_path / "m.json"
        code = self._run(tmp_path, "--solver", "all", "--json-out", str(out))
        assert code == 0
        doc = json.loads(out.read_text())
        assert {r["solver"] for r in doc["results"]} == {"highs", "cplex"}
        assert doc["solver_versions"]["highs"] == "1.16.1"

    def test_fail_keeps_work(self, tmp_path, monkeypatch, capsys):
        monkeypatch.setenv("FAKE_MODE", "crash")
        work = tmp_path / "w"
        code = self._run(tmp_path, "--solver", "highs", "--work-dir", str(work))
        assert code == 1
        assert "outputs kept" in "".join(capsys.readouterr())
        assert work.is_dir()

    def test_keep_work_flag(self, tmp_path, monkeypatch, capsys):
        monkeypatch.setenv("FAKE_MODE", "optimal")
        code = self._run(tmp_path, "--solver", "highs", "--keep-work")
        assert code == 0
        assert "outputs kept" in "".join(capsys.readouterr())

    def test_note_without_solve_mps(self, tmp_path, monkeypatch, capsys):
        monkeypatch.setenv("FAKE_NO_SOLVE_MPS", "1")
        root = self._corpus(tmp_path)
        d = _write_entry(root, _meta(id="m", kind="mps", problem="p.mps"))
        (d / "p.mps").write_text("NAME\n")
        code = self._run(tmp_path, "--solver", "highs")
        assert code == 0
        out = "".join(capsys.readouterr())
        assert "no --solve-mps" in out

    def test_missing_solver_and_bad_case(self, tmp_path):
        assert self._run(tmp_path, "--solver", "gurobi") == ccli.EXIT_USAGE
        assert self._run(tmp_path, "--case", "zz") == ccli.EXIT_USAGE

    def test_bad_native_cli(self, tmp_path):
        code = self._run(tmp_path, "--solver", "highs", "--native", "--native-cli", "x")
        assert code == ccli.EXIT_USAGE

    def test_native_listing(self, tmp_path, monkeypatch, capsys):
        monkeypatch.setenv("FAKE_MODE", "optimal")
        cli = _fake_cli(tmp_path, "highsx", "HiGHS version 1.16.1 Githash\n")
        code = self._run(
            tmp_path, "--solver", "highs", "--native", "--native-cli", f"highs={cli}"
        )
        assert code == 0
        assert "native : highs 1.16.1" in "".join(capsys.readouterr())

    def test_default_corpus_dir(self, tmp_path, monkeypatch):
        monkeypatch.setattr(ccli, "find_checkout_root", lambda start=None: None)
        code = main(["--gtopt-bin", _fake_gtopt(tmp_path), "--corpus", "--no-color"])
        assert code == ccli.EXIT_USAGE

    def test_default_corpus_is_the_checkout_one(self, tmp_path, monkeypatch):
        seen: dict[str, Any] = {}

        def fake_load(corpus_dir, root, only):
            seen["dir"] = corpus_dir
            raise CorpusError("stop")

        monkeypatch.setattr(ccli, "load_corpus", fake_load)
        code = main(["--gtopt-bin", _fake_gtopt(tmp_path), "--corpus", "--no-color"])
        assert code == ccli.EXIT_USAGE
        assert seen["dir"] == CORPUS_DIR


def test_python_dash_m_entry_point():
    import subprocess  # noqa: PLC0415

    proc = subprocess.run(
        [sys.executable, "-m", "gtopt_check_solvers", "--version"],
        capture_output=True,
        text=True,
        check=False,
        cwd=REPO_ROOT / "scripts",
    )
    assert proc.returncode == 0
    assert "gtopt_check_solvers" in proc.stdout
