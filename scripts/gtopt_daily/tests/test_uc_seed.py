# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily uc --uc-seed-lossless``: the lossy MIP start seeded with the
commitment statuses of the lossless UC week."""

from __future__ import annotations

import csv
import json
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_daily import main as daily_main
from gtopt_daily import uc_week as uw
from gtopt_daily.tests.test_uc_week import _calls, _case, _fake_gtopt, _setup


def _seed_system() -> dict[str, Any]:
    """Every kind of commitment the seed must classify."""
    return {
        "generator_array": [{"uid": i, "name": f"g{i}"} for i in range(1, 7)],
        "commitment_array": [
            {"uid": 1, "name": "uc_g1", "generator": 1},  # plain, by uid
            {"uid": 2, "name": "uc_g2", "generator": "g2"},  # plain, by name
            {
                "uid": 3,
                "name": "cfg",
                "members": [{"generator": "g3"}, {"generator": 4}],
            },
            {"uid": 4, "name": "uc_g4", "generator": 4},  # also a member
            {"uid": 5, "name": "uc_g5", "generator": 5, "relax": True},
            {"uid": 6, "name": "bat_mode", "battery": "b1"},
            {"uid": 7, "name": "dem", "demand": "d1"},
            {"uid": 8, "name": "dup_a", "generator": 6},
            {"uid": 9, "name": "dup_b", "generator": "g6"},
            {"uid": 10, "name": "ghost", "generator": 99},
            {"uid": 11, "name": "ghost_name", "generator": "nope"},
        ],
    }


def _status_table(rows: list[tuple[int, int, int, float]]) -> pa.Table:
    """Long-form status rows ``(scenario, block, uid, value)`` (stage 1)."""
    return pa.table(
        {
            "scenario": pa.array([r[0] for r in rows], pa.int32()),
            "stage": pa.array([1] * len(rows), pa.int32()),
            "block": pa.array([r[1] for r in rows], pa.int32()),
            "uid": pa.array([r[2] for r in rows], pa.int32()),
            "value": pa.array([r[3] for r in rows], pa.float64()),
        }
    )


#: Lossless statuses on a 4-block week with commitment cells {1,2} {3,4}:
#: one row per cell, keyed by the cell's first block (1 and 3).
STATUS_ROWS = [
    (51, 1, 1, 1.0),
    (51, 3, 1, 0.0),
    (51, 1, 2, 0.9999),  # solver round-off: still on
    (51, 3, 2, 1e-7),
    (51, 1, 3, 1.0),  # configuration y
    (51, 3, 3, 1.0),
    (51, 1, 12, 0.5),  # a member share (synthetic uid)
    (51, 1, 5, 0.4),  # relaxed
]


def _lossless(results: Path, rows: list[tuple[int, int, int, float]] | None) -> Path:
    """A lossless output dir: solution.csv + Commitment/status_sol.parquet."""
    (results / "Commitment").mkdir(parents=True, exist_ok=True)
    (results / "solution.csv").write_text("obj_value\n1.0\n", encoding="utf-8")
    if rows is not None:
        pq.write_table(
            _status_table(rows), results / "Commitment" / "status_sol.parquet"
        )
    return results


def _read_seed(path: Path) -> list[dict[str, str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))


# ---------------------------------------------------------------------------
# seed construction
# ---------------------------------------------------------------------------


def test_seed_commitments_classifies_every_kind() -> None:
    seedable, skipped = uw.seed_commitments({"system": _seed_system()})
    # every integer commitment, configurations / battery / demand included
    assert seedable == {
        1: "uc_g1",
        2: "uc_g2",
        3: "cfg",
        4: "uc_g4",
        6: "bat_mode",
        7: "dem",
        8: "dup_a",
        9: "dup_b",
        10: "ghost",
        11: "ghost_name",
    }
    assert skipped == {"relaxed": ["uc_g5"]}
    # a boolean / missing uid is no commitment uid
    assert uw.seed_commitments(
        {
            "system": {
                "commitment_array": [
                    {"uid": True, "name": "b"},
                    {"name": "n"},
                ]
            }
        }
    ) == ({}, {"no_uid": ["b", "n"]})
    assert uw.seed_commitments({}) == ({}, {})


def test_build_lossless_seed_plain_configuration_and_cells(tmp_path: Path) -> None:
    res = _lossless(tmp_path / "results_lossless", STATUS_ROWS)
    seed = tmp_path / "uc" / uw.SEED_FILE
    rep = uw.build_lossless_seed(res, {"system": _seed_system()}, seed)
    rows = _read_seed(seed)
    assert list(rows[0]) == list(uw.SEED_COLUMNS)
    assert [(r["commitment_uid"], r["block_uid"], r["u"]) for r in rows] == [
        ("1", "1", "1"),
        ("1", "3", "0"),
        ("2", "1", "1"),
        ("2", "3", "0"),
        ("3", "1", "1"),  # the configuration's y
        ("3", "3", "1"),
    ]
    assert rep["rows"] == 6 and rep["units_seeded"] == 3
    assert rep["commitments_seeded"] == [1, 2, 3]
    assert rep["blocks"] == 2 and rep["units_on"] == 4
    assert rep["units_not_seeded"] == 1
    assert rep["commitments_not_seeded"] == {"relaxed": ["uc_g5"]}
    # the relaxed commitment and the synthetic member share
    assert rep["status_uids_not_seeded"] == [5, 12]
    assert rep["file"] == str(seed) and rep["source"] == str(res)


def test_build_lossless_seed_per_scene_dataset(tmp_path: Path) -> None:
    """The ``per_scene`` hive layout of current gtopt is read the same way."""
    res = _lossless(tmp_path / "res", None)
    part = res / "Commitment" / "status_sol.parquet" / "scene=1"
    part.mkdir(parents=True)
    pq.write_table(_status_table(STATUS_ROWS[:2]), part / "part.parquet")
    seed = tmp_path / "s.csv"
    rep = uw.build_lossless_seed(res, {"system": _seed_system()}, seed)
    assert rep["rows"] == 2 and rep["commitments_seeded"] == [1]


def test_build_lossless_seed_without_statuses_and_errors(tmp_path: Path) -> None:
    # no commitment output (a week without commitments): header-only seed
    res = _lossless(tmp_path / "res", None)
    seed = tmp_path / "s.csv"
    rep = uw.build_lossless_seed(res, {"system": _seed_system()}, seed)
    assert rep["rows"] == 0 and rep["units_seeded"] == 0
    assert seed.read_text(encoding="utf-8").strip() == "commitment_uid,block_uid,u"
    # no lossless solution at all
    with pytest.raises(ValueError, match="no lossless solution"):
        uw.build_lossless_seed(tmp_path / "none", {"system": _seed_system()}, seed)
    # statuses of two scenarios: one seed key per (commitment, block)
    two = _lossless(tmp_path / "two", [(51, 1, 1, 1.0), (52, 1, 1, 0.0)])
    with pytest.raises(ValueError, match="2 scenarios"):
        uw.build_lossless_seed(two, {"system": _seed_system()}, seed)
    # a null status is skipped
    null = _lossless(tmp_path / "null", None)
    tbl = _status_table([(51, 1, 1, 1.0)]).set_column(
        4, "value", pa.array([None], pa.float64())
    )
    pq.write_table(tbl, null / "Commitment" / "status_sol.parquet")
    assert uw.build_lossless_seed(null, {"system": _seed_system()}, seed)["rows"] == 0


# ---------------------------------------------------------------------------
# prepare / run
# ---------------------------------------------------------------------------


def _seed_case() -> dict[str, Any]:
    data = _case()
    data["system"]["generator_array"] = [{"uid": 7, "name": "g7"}]
    data["system"]["commitment_array"] = [{"uid": 1, "name": "c1", "generator": 7}]
    return data


def test_variants_order() -> None:
    # pylint: disable=protected-access
    assert uw._variants("both") == ["lossy", "lossless"]
    assert uw._variants("both", True) == ["lossless", "lossy"]
    assert uw._variants("lossy", True) == ["lossy"]


def test_option_off_keeps_commands_and_order(tmp_path: Path) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, losses="both"))
    assert list(run.variants) == ["lossy", "lossless"]
    assert run.seed_pending is None and "seed" not in run.info
    assert not any(uw.SEED_OPTION in a for v in run.variants.values() for a in v)
    assert not (run.uc_dir / uw.SEED_FILE).exists()
    assert uw.UcWeekOptions().seeded is False


def test_seed_both_runs_lossless_first_then_seeded_lossy(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    base = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, losses="both"))
    opts = uw.UcWeekOptions(hydrology=50, losses="both", seed_lossless=True)
    run = uw.prepare_uc_week(case, res, opts)
    assert list(run.variants) == ["lossless", "lossy"]
    seed = run.uc_dir / uw.SEED_FILE
    assert run.seed_pending == seed
    # lossless unchanged; lossy = the same command + the seed
    assert run.variants["lossless"] == base.variants["lossless"]
    assert run.variants["lossy"] == [
        *base.variants["lossy"],
        "--set",
        f"{uw.SEED_OPTION}={seed}",
    ]
    staged = json.loads(run.staged_json.read_text(encoding="utf-8"))
    mo = staged["options"]["model_options"]
    assert mo["lossless"] is True
    assert staged["options"]["output_directory"].endswith("results_lossless")
    info = json.loads((run.uc_dir / "uc_info.json").read_text(encoding="utf-8"))
    assert info["seed"]["pending"] == "built after the lossless run"
    # the fake gtopt stands for the lossless run: its output is pre-written
    _lossless(run.uc_dir / "results_lossless", [(51, 1, 1, 1.0), (51, 3, 1, 0.0)])
    log = tmp_path / "calls.jsonl"
    monkeypatch.setenv("FAKE_LOG", str(log))
    codes = uw.run_uc_week(run, _fake_gtopt(tmp_path, 0), threads=2)
    assert list(codes) == ["lossless", "lossy"]
    calls = _calls(log)
    assert "model_options.lossless=true" in calls[0]["argv"]
    assert calls[1]["argv"][-1] == f"{uw.SEED_OPTION}={seed}"
    assert [
        (r["commitment_uid"], r["block_uid"], r["u"]) for r in _read_seed(seed)
    ] == [
        ("1", "1", "1"),
        ("1", "3", "0"),
    ]
    info = json.loads((run.uc_dir / "uc_info.json").read_text(encoding="utf-8"))
    assert info["seed"]["units_seeded"] == 1 and info["seed"]["rows"] == 2
    assert "pending" not in info["seed"]


def test_seed_both_lossless_failure_skips_seed(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    opts = uw.UcWeekOptions(hydrology=50, losses="both", seed_lossless=True)
    run = uw.prepare_uc_week(case, res, opts)
    monkeypatch.setenv("FAKE_LOG", str(tmp_path / "calls.jsonl"))
    assert uw.run_uc_week(run, _fake_gtopt(tmp_path, 3)) == {"lossless": 3}
    assert not (run.uc_dir / uw.SEED_FILE).exists()


def test_seed_lossy_from_existing_lossless_results(tmp_path: Path) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    opts = uw.UcWeekOptions(hydrology=50, seed_lossless=True)
    with pytest.raises(ValueError, match="no lossless solution"):
        uw.prepare_uc_week(case, res, opts)
    _lossless(case.parent / "uc_week" / "results_lossless", [(51, 1, 1, 0.0)])
    run = uw.prepare_uc_week(case, res, opts)
    seed = run.uc_dir / uw.SEED_FILE
    assert list(run.variants) == ["lossy"] and run.seed_pending is None
    assert run.variants["lossy"][-1] == f"{uw.SEED_OPTION}={seed}"
    assert run.info["seed"]["rows"] == 1
    info = json.loads((run.uc_dir / "uc_info.json").read_text(encoding="utf-8"))
    assert info["seed"]["units_seeded"] == 1


def test_seed_lossy_given_file_or_dir(tmp_path: Path) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    given = tmp_path / "my_seed.csv"
    given.write_text("generator_uid,block_uid,u\n7,1,1\n7,3,1\n", encoding="utf-8")
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, seed=given))
    assert run.variants["lossy"][-1] == f"{uw.SEED_OPTION}={given.resolve()}"
    assert run.info["seed"] == {
        "file": str(given.resolve()),
        "source": "given (--uc-seed)",
        "rows": 2,
        "units_seeded": 1,
    }
    other = _lossless(tmp_path / "elsewhere", [(51, 1, 1, 1.0)])
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, seed=other))
    assert run.info["seed"]["source"] == str(other.resolve())
    assert run.variants["lossy"][-1].endswith(uw.SEED_FILE)
    bad = tmp_path / "bad.csv"
    bad.write_text("gen,block,u\n", encoding="utf-8")
    with pytest.raises(ValueError, match="not a seed CSV"):
        uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, seed=bad))
    nokey = tmp_path / "nokey.csv"
    nokey.write_text("block_uid,u\n1,1\n", encoding="utf-8")
    with pytest.raises(ValueError, match="generator_uid or commitment_uid"):
        uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, seed=nokey))
    with pytest.raises(ValueError, match="not found"):
        uw.prepare_uc_week(
            case, res, uw.UcWeekOptions(hydrology=50, seed=tmp_path / "missing.csv")
        )


@pytest.mark.parametrize(
    ("text", "units"),
    [
        ("commitment_uid,block_uid,u\n1,1,1\n1,3,0\n2,1,1\n", 2),
        # mixed: an empty cell is the other key, both set = commitment row
        (
            "generator_uid,commitment_uid,block_uid,u\n"
            "7,,1,1\n,1,1,1\n7,1,3,0\n,,3,1\n",
            2,
        ),
    ],
)
def test_seed_lossy_given_commitment_uid_forms(
    tmp_path: Path, text: str, units: int
) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    given = tmp_path / "s.csv"
    given.write_text(text, encoding="utf-8")
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, seed=given))
    assert run.info["seed"]["units_seeded"] == units
    assert run.info["seed"]["rows"] == len(text.strip().splitlines()) - 1


@pytest.mark.parametrize(
    ("kwargs", "match"),
    [
        ({"losses": "lossless", "seed_lossless": True}, "seeds the lossy run"),
        (
            {
                "seed_lossless": True,
                "solver": uw.UcSolverOptions(mip_start=False),
            },
            "needs the MIP start",
        ),
        ({"losses": "both", "seed": Path("x.csv")}, "drop --uc-seed"),
    ],
)
def test_seed_option_errors(tmp_path: Path, kwargs: dict[str, Any], match: str) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    with pytest.raises(ValueError, match=match):
        uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, **kwargs))


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def test_cli_seed_defaults_and_flags() -> None:
    parse = daily_main.build_parser().parse_args
    opts = daily_main.uc_options(parse(["uc", "c", "--sddp-results", "r"]))
    assert opts.seed_lossless is False and opts.seed is None
    opts = daily_main.uc_options(
        parse(
            ["uc", "c", "--sddp-results", "r", "--uc-seed-lossless", "--uc-seed", "s"]
        )
    )
    assert opts.seed_lossless is True and opts.seed == Path("s")
    opts = daily_main.uc_options(
        parse(["uc", "c", "--sddp-results", "r", "--no-uc-seed-lossless"])
    )
    assert opts.seeded is False


def test_cli_seed_both_run(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture
) -> None:
    case, res = _setup(tmp_path, data=_seed_case())
    argv = [
        "uc",
        str(case.parent),
        "--sddp-results",
        str(res),
        "--uc-hydrology",
        "50",
        "--uc-losses",
        "both",
        "--uc-seed-lossless",
    ]
    assert daily_main.main(argv) == 0
    out = capsys.readouterr().out
    assert "(built after the lossless run)" in out
    assert out.index("run lossless:") < out.index("run lossy:")
    _lossless(case.parent / "uc_week" / "results_lossless", [(51, 1, 1, 1.0)])
    monkeypatch.setenv("FAKE_LOG", str(tmp_path / "calls.jsonl"))
    assert daily_main.main([*argv, "--run", "--gtopt", _fake_gtopt(tmp_path, 0)]) == 0
    out = capsys.readouterr().out
    assert "seed_from_lossless.csv (1 units, 1 rows)" in out
    # lossy from the existing lossless results
    lossy = [*argv[:6], "--uc-seed-lossless"]
    assert daily_main.main(lossy) == 0
    assert "(1 units, 1 rows)" in capsys.readouterr().out
    # a seed without a lossless solution is a clean CLI error
    tag = [*lossy, "--tag", "other"]
    assert daily_main.main(tag) == 2
    assert "no lossless solution" in capsys.readouterr().err
