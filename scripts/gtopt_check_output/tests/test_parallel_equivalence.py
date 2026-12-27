# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--workers 1`` (serial path) vs ``--workers 4``: identical output.

For every fixture the CLI is run twice and stdout, the summary JSON and
the exit code must be byte-identical: the plaintext CSV case, the
negative-dual 3-bus loop (synthetic and solved by gtopt), a
multi-partition loop that drives the attribution's process pool, and the
sealed runs (confidential price streams with / without the key, and
``encrypt_outputs`` with the key -- the attribution's thread pool).
"""

from __future__ import annotations

import json
from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output import _checks
from gtopt_check_output._battery_simultaneity import compute_battery_simultaneity
from gtopt_check_output._loss_exposure import compute_loss_thermal_cost_exposure
from gtopt_check_output import _negative_dual_attribution as na
from gtopt_check_output import _sealed, _store
from gtopt_check_output import main as co_main
from gtopt_check_output._price_tol import PriceTol
from gtopt_check_output.tests import sealed_helpers as sh
from gtopt_check_output.tests.test_main import _make_case
from gtopt_check_output.tests.test_negative_dual_e2e import _case, _gtopt_binary
from gtopt_shared import sealed_file as sf
from gtopt_shared.parallel import WORKERS_ENV


@pytest.fixture(autouse=True)
def _clean_env(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(_sealed.KEY_FILE_ENV, raising=False)
    monkeypatch.delenv(WORKERS_ENV, raising=False)


def _cli(
    argv: list[str], workers: str, capsys: pytest.CaptureFixture[str]
) -> tuple[int, str]:
    capsys.readouterr()
    with pytest.raises(SystemExit) as exc:
        co_main.main([*argv, "--no-color", "--workers", workers])
    return int(exc.value.code or 0), capsys.readouterr().out


def _summary_text(path: Path, key: bytes | None = None) -> str:
    sealed = path.with_name(path.name + _sealed.SEALED_SUFFIX)
    if key is not None and sealed.is_file():
        return sf.open_sealed(sealed.read_bytes(), key, f"output:{path.name}").decode()
    return path.read_text(encoding="utf-8")


def _assert_same(
    tmp_path: Path,
    argv: list[str],
    capsys: pytest.CaptureFixture[str],
    key: bytes | None = None,
) -> tuple[int, str, str]:
    runs = []
    for workers in ("1", "4"):
        summary = tmp_path / "summary.json"
        for old in (summary, summary.with_name(summary.name + ".gtseal")):
            old.unlink(missing_ok=True)
        code, out = _cli([*argv, "--summary-json", str(summary)], workers, capsys)
        runs.append((code, out, _summary_text(summary, key)))
    assert runs[0] == runs[1]
    return runs[0]


def test_plaintext_csv_case(tmp_path: Path, capsys) -> None:
    case = _make_case(tmp_path)
    _, out, summary = _assert_same(tmp_path, [str(case)], capsys)
    assert "Summary:" in out
    assert json.loads(summary)["counts"]


def test_negative_dual_loop(tmp_path: Path, capsys) -> None:
    res = sh.write_run(tmp_path / "res")
    code, out, summary = _assert_same(tmp_path, ["-r", str(res)], capsys)
    assert "negative duals: WARN" in out
    assert json.loads(summary)["negative_duals"]["attribution"]["status"] == "OK"
    assert code in (0, 1)


# Block durations chosen so float sums depend on the addition order.
_DURATIONS = [0.1, 0.7, 1.3, 0.2]


def _multi_partition_run(results: Path, n_scenes: int = 9) -> Path:
    """The loop run in *n_scenes* (scene, phase) partitions, negative b2
    in most of them, a must-run g2 in some (classes A and B both used)."""
    nblk = len(_DURATIONS)
    t = {"stage": [1] * nblk, "block": list(range(1, 9))[:nblk]}

    def write(stem: str, scene: int, data: dict) -> None:
        part = results / f"{stem}.parquet" / f"scene={scene}" / "phase=0"
        part.mkdir(parents=True, exist_ok=True)
        times = {"scenario": [scene + 1] * nblk, **t}
        pd.DataFrame({**times, **data}).to_parquet(part / "part.parquet", index=False)

    for s in range(n_scenes):
        neg = [-80.0 - s - 0.1 * b if (s + b) % 3 else 10.0 for b in range(nblk)]
        write(
            "Bus/balance_dual",
            s,
            {"uid:1": [10.0] * nblk, "uid:2": neg, "uid:3": [100.0] * nblk},
        )
        write(
            "Line/flow_sol",
            s,
            {"uid:1": [50.0] * nblk, "uid:2": [50.0] * nblk, "uid:3": [100.0] * nblk},
        )
        write(
            "Line/flow_cost",
            s,
            {
                "uid:1": [0.0] * nblk,
                "uid:2": [-270.0 if b % 2 else 0.0 for b in range(nblk)],
                "uid:3": [0.0] * nblk,
            },
        )
        write(
            "Generator/generation_sol",
            s,
            {
                "uid:1": [150.0] * nblk,
                "uid:2": [20.0 if s % 4 == 0 else 0.0] * nblk,
                "uid:3": [130.0] * nblk,
            },
        )
        write(
            "Line/loss_sol",
            s,
            {
                "uid:1": [0.25 + 0.3 * ((s + b) % 4) for b in range(nblk)],
                "uid:2": [0.1 * (s % 3) + 0.01 * b for b in range(nblk)],
                "uid:3": [0.0] * nblk,
            },
        )
        write(
            "Battery/finp_sol", s, {"uid:1": [1.0 + 0.1 * s + b for b in range(nblk)]}
        )
        write(
            "Battery/fout_sol",
            s,
            {"uid:1": [(0.5 * b + 0.07 * s) * (s % 2 == 0) for b in range(nblk)]},
        )
    plan = sh.planning()
    for line in plan["system"]["line_array"][:2]:
        line.update(
            resistance=0.01, voltage=1.0, line_losses_mode="tangent_signed_flow"
        )
    plan["system"]["battery_array"] = [
        {
            "uid": 1,
            "name": "B1",
            "bus": "b2",
            "input_efficiency": 0.9,
            "output_efficiency": 0.8,
        }
    ]
    plan["simulation"]["block_array"] = [
        {"uid": i + 1, "duration": d} for i, d in enumerate(_DURATIONS)
    ]
    (results / "planning.json").write_text(json.dumps(plan), encoding="utf-8")
    return results


@pytest.mark.parametrize("max_cells", [_store.MAX_CELLS, 0])
def test_multi_partition_attribution_process_pool(
    tmp_path: Path, capsys, monkeypatch, max_cells: int
) -> None:
    # 0: partition by partition (pool), else the whole set in memory.
    monkeypatch.setattr(_store, "MAX_CELLS", max_cells)
    res = _multi_partition_run(tmp_path / "res")
    _, _, summary = _assert_same(tmp_path, ["-r", str(res)], capsys)
    data = json.loads(summary)
    attr = data["negative_duals"]["attribution"]
    assert data["loss_thermal_cost_exposure"]["status"] in ("EXPOSED", "WARN")
    assert data["battery_simultaneity"]["status"] in ("TIES", "WARN")
    assert attr["classes"]["A"]["cells"] > 0
    assert attr["classes"]["B"]["cells"] > 0


def test_attribution_parallel_equals_serial_bitwise(tmp_path: Path) -> None:
    res = _multi_partition_run(tmp_path / "res", n_scenes=13)
    plan = json.loads((res / "planning.json").read_text(encoding="utf-8"))
    serial = na.compute_negative_dual_attribution(res, plan)
    exposure = compute_loss_thermal_cost_exposure(res, plan)
    simul = compute_battery_simultaneity(res, plan)
    assert exposure["status"] != "N/A" and simul["status"] != "N/A"
    # 13 scenes split unevenly over both counts: the remainder path runs.
    for workers in (2, 4):
        assert na.compute_negative_dual_attribution(res, plan, workers=workers) == (
            serial
        )
        assert (
            compute_loss_thermal_cost_exposure(res, plan, workers=workers) == exposure
        )
        assert compute_battery_simultaneity(res, plan, workers=workers) == simul


def test_merge_replays_hours_in_serial_order() -> None:
    """Chunk subtotals would round differently; the replay does not."""
    terms = [0.1, 0.7, 1e16, 1.3, -1e16, 0.2]
    serial = 0.0
    for t in terms:
        serial += t
    chunked = (0.1 + 0.7 + 1e16) + (1.3 + -1e16 + 0.2)
    assert chunked != serial  # the hazard is real
    into = na._State()  # noqa: SLF001
    for part_terms in (terms[:3], terms[3:]):
        part = na._State(log={})  # noqa: SLF001
        for t in part_terms:
            part.add_hours(part.classes["A"], ("class", "A"), t)
            acc = part.causes.setdefault(("k", "e"), na._CauseAcc())  # noqa: SLF001
            part.add_hours(acc, ("cause", ("k", "e")), t)
        part.a_lines[7] = 1
        part.used.add("s")
        part.dual_basis = True
        na._merge_state(into, part)  # noqa: SLF001
    assert into.classes["A"].hours == serial
    assert into.causes[("k", "e")].hours == serial
    assert into.a_lines == {7: 2}
    assert into.used == {"s"}
    assert into.dual_basis and not into.flow_basis


@pytest.mark.parametrize("with_key", [False, True])
def test_confidential_price_streams(
    tmp_path: Path, capsys, monkeypatch: pytest.MonkeyPatch, with_key: bool
) -> None:
    res = sh.write_run(tmp_path / "res", confidential=True)
    sk, key_file = sh.make_key(tmp_path)
    sh.seal_streams(res, sh.PRICE_STREAMS, [sf.public_key_of(sk)])
    if with_key:
        monkeypatch.setenv(_sealed.KEY_FILE_ENV, str(key_file))
    _, out, summary = _assert_same(tmp_path, ["-r", str(res)], capsys)
    assert not sh.leaked(out + summary)
    assert ("SKIPPED negative_duals" in out) is not with_key


def test_encrypt_outputs_with_key_multi_partition(tmp_path: Path, capsys) -> None:
    """Every output sealed, key given: steps and attribution on threads."""
    res = _multi_partition_run(tmp_path / "res")
    (res / "solution.csv").write_text(
        "scene,phase,status,obj_value\n0,0,0,\n", encoding="utf-8"
    )
    sk, key_file = sh.make_key(tmp_path)
    sh.seal_streams(res, None, [sf.public_key_of(sk)])
    argv = [
        "-r",
        str(res),
        "-j",
        str(res / "planning.json"),
        "--decrypt-key-file",
        str(key_file),
    ]
    code, out, summary = _assert_same(tmp_path, argv, capsys, key=sk)
    assert code in (0, 1)
    assert "negative duals: WARN" in out
    assert "values redacted" in out
    data = json.loads(summary)
    assert data["sealed_outputs"]["decrypted"] is True
    assert data["negative_duals"]["attribution"]["status"] == "OK"


def test_encrypt_outputs_without_key(tmp_path: Path, capsys) -> None:
    res, _, _ = sh.encrypted_sentinel_run(tmp_path)
    _, out, summary = _assert_same(
        tmp_path, ["-r", str(res), "-j", str(res / "planning.json")], capsys
    )
    assert "SKIPPED" in out
    assert not sh.value_leaks(out + summary)


def test_step_failure_propagates_with_name(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    res = sh.write_run(tmp_path / "res")

    def boom(*_a, **_k):
        raise OSError("disk gone")

    monkeypatch.setattr(_checks, "check_battery_soc", boom)
    plan = sh.planning()
    with pytest.raises(OSError, match="disk gone") as serial:
        _checks.run_all_checks(res, plan)
    with pytest.raises(OSError, match="disk gone") as parallel:
        _checks.run_all_checks(res, plan, workers=4)
    assert "battery_soc" in "".join(getattr(parallel.value, "__notes__", []))
    assert type(serial.value) is type(parallel.value)


@pytest.mark.integration
@pytest.mark.skipif(
    _gtopt_binary() is None,
    reason="gtopt binary not available (set GTOPT_BIN or build standalone)",
)
@pytest.mark.parametrize("must_run", [False, True])
def test_three_bus_gtopt_e2e(tmp_path: Path, capsys, must_run: bool) -> None:
    import subprocess  # noqa: PLC0415

    binary = _gtopt_binary()
    assert binary is not None
    (tmp_path / "c.json").write_text(json.dumps(_case(must_run)), encoding="utf-8")
    proc = subprocess.run(
        [str(binary), "c.json", "-d", "output"],
        cwd=tmp_path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stdout + proc.stderr
    argv = ["-r", str(tmp_path / "output"), "-j", str(tmp_path / "c.json")]
    _, out, summary = _assert_same(tmp_path, argv, capsys)
    assert "negative duals: WARN" in out
    assert json.loads(summary)["negative_duals"]["neg_cells"] == 1


def test_fold_chunk_skips_absent_and_positive_partitions(tmp_path: Path) -> None:
    res = _multi_partition_run(tmp_path / "res", n_scenes=2)
    pos = res / "Bus" / "balance_dual.parquet" / "scene=5" / "phase=0"
    pos.mkdir(parents=True)
    pd.DataFrame(
        {
            "scenario": [1],
            "stage": [1],
            "block": [1],
            "uid:1": [1.0],
            "uid:2": [3.0],
            "uid:3": [2.0],
        }
    ).to_parquet(pos / "part.parquet", index=False)
    plan = json.loads((res / "planning.json").read_text(encoding="utf-8"))
    net = na.resolve_network(plan)
    dual = na.open_dataset(res, "Bus/balance_dual")
    keys = list(na._group_fragments(dual))  # noqa: SLF001
    state = na._fold_chunk(  # noqa: SLF001
        [*keys, "absent"], res, net, {1: 0.1}, (PriceTol({}), 1e-3)
    )
    assert not state.streams
    assert sum(c.cells for c in state.classes.values()) > 0
    # Parallel with the extra all-positive partition: still identical.
    assert na.compute_negative_dual_attribution(
        res, plan, workers=3
    ) == na.compute_negative_dual_attribution(res, plan)


def test_partition_workers_skip_unmatched_keys(tmp_path: Path) -> None:
    from gtopt_check_output import _battery_simultaneity as bs  # noqa: PLC0415
    from gtopt_check_output import _loss_exposure as le  # noqa: PLC0415

    res = _multi_partition_run(tmp_path / "res", n_scenes=2)
    plan = json.loads((res / "planning.json").read_text(encoding="utf-8"))
    tols = (PriceTol({}), 1e-3, 0.05)
    specs = le.resolve_line_specs(plan)
    key0 = next(iter(le._group_fragments(le.open_dataset(res, "Line/flow_sol"))))  # noqa: SLF001
    aggs = le._exposure_aggs(  # noqa: SLF001
        [key0, "nope"], res, None, specs, {1: 1.0}, tols
    )
    assert aggs[1] is None and aggs[0] is not None
    bspecs = bs.resolve_battery_specs(plan)
    baggs = bs._simultaneity_aggs(  # noqa: SLF001
        ["nope"], res, None, bspecs, {1: 1.0}, (1e-4, PriceTol({}))
    )
    assert baggs == [None]
