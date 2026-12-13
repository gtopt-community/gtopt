# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--compress-csv``: compressed CSV tables in converter output."""

from __future__ import annotations

import argparse
import json
from pathlib import Path

import pytest

from gtopt_shared import case_csv
from gtopt_shared import committed_csv as cc
from gtopt_shared.json_planning import write_planning

_SMALL = "uid,value\n1,1.5\n"
_BIG = "uid,value\n" + "".join(f"{i},{i * 0.5}\n" for i in range(800))


def _write(path: Path, text: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return path


def test_big_fixture_is_over_the_threshold():
    assert len(_BIG.encode()) >= cc.MIN_ZST_BYTES > len(_SMALL.encode())


# --- mode selection ------------------------------------------------------


def test_default_mode_is_auto(monkeypatch):
    monkeypatch.delenv(case_csv.ENV_VAR, raising=False)
    assert case_csv.current_mode() == "auto"


def test_env_var_sets_the_default(monkeypatch):
    monkeypatch.setenv(case_csv.ENV_VAR, " Never ")
    assert case_csv.current_mode() == "never"


def test_bad_env_var_is_an_error(monkeypatch):
    monkeypatch.setenv(case_csv.ENV_VAR, "sometimes")
    with pytest.raises(ValueError, match="sometimes"):
        case_csv.current_mode()


def test_configure_wins_over_env_and_reset(monkeypatch):
    monkeypatch.setenv(case_csv.ENV_VAR, "never")
    assert case_csv.configure("always") == "always"
    assert case_csv.current_mode() == "always"
    case_csv.reset()
    assert case_csv.current_mode() == "never"


def test_configure_from_namespace_and_none_keeps_mode():
    assert case_csv.configure(argparse.Namespace(compress_csv="never")) == "never"
    # no option given (None) / a namespace without the attribute: unchanged
    assert case_csv.configure(argparse.Namespace(compress_csv=None)) == "never"
    assert case_csv.configure(argparse.Namespace()) == "never"
    assert case_csv.configure(None) == "never"


def test_configure_rejects_bad_mode():
    with pytest.raises(ValueError, match="bogus"):
        case_csv.configure("bogus")


def test_cli_argument():
    p = argparse.ArgumentParser()
    case_csv.add_compress_csv_argument(p)
    assert p.parse_args([]).compress_csv is None
    assert p.parse_args(["--compress-csv", "always"]).compress_csv == "always"
    with pytest.raises(SystemExit):
        p.parse_args(["--compress-csv", "gzip"])
    assert "4096" in p.format_help()


# --- store_csv -------------------------------------------------------------


@pytest.mark.parametrize(
    ("mode", "text", "expected"),
    [
        ("auto", _BIG, "t.csv.zst"),
        ("auto", _SMALL, "t.csv"),
        ("always", _SMALL, "t.csv.zst"),
        ("always", _BIG, "t.csv.zst"),
        ("never", _BIG, "t.csv"),
    ],
)
def test_store_csv_modes(tmp_path, mode, text, expected):
    out = case_csv.store_csv(_write(tmp_path / "t.csv", text), mode)
    assert out.name == expected
    assert sorted(p.name for p in tmp_path.iterdir()) == [expected]
    assert cc.read_csv_text(tmp_path / "t.csv") == text


def test_store_csv_uses_current_mode(tmp_path):
    case_csv.configure("never")
    assert case_csv.store_csv(_write(tmp_path / "t.csv", _BIG)).name == "t.csv"


def test_store_csv_leaves_non_csv_and_pinned_files(tmp_path):
    other = _write(tmp_path / "t.txt", _BIG)
    assert case_csv.store_csv(other, "always") == other
    cuts = _write(tmp_path / "boundary_cuts.csv", _BIG)
    _write(tmp_path / "boundary_cuts.csv.manifest.json", "{}")
    assert case_csv.store_csv(cuts, "always") == cuts
    assert cuts.read_text(encoding="utf-8") == _BIG


# --- compress_tree -----------------------------------------------------------


def test_compress_tree_counts_and_skips(tmp_path):
    _write(tmp_path / "A" / "big.csv", _BIG)
    _write(tmp_path / "A" / "small.csv", _SMALL)
    keep = _write(tmp_path / "keep.csv", _BIG)
    target = _write(tmp_path / "B" / "target.csv", _BIG)
    (tmp_path / "B" / "link.csv").symlink_to(target)
    stats = case_csv.compress_tree(tmp_path, "auto", exclude={keep.resolve()})
    assert (stats.compressed, stats.plain, stats.skipped) == (2, 1, 1)
    assert stats.stored_bytes < stats.raw_bytes
    assert (tmp_path / "A" / "big.csv.zst").exists()
    assert (tmp_path / "A" / "small.csv").exists()
    assert keep.exists()
    assert (tmp_path / "B" / "link.csv").is_symlink()


def test_compress_tree_never_and_missing_dir(tmp_path):
    _write(tmp_path / "A" / "big.csv", _BIG)
    assert case_csv.compress_tree(tmp_path, "never").compressed == 0
    assert (tmp_path / "A" / "big.csv").exists()
    assert case_csv.compress_tree(tmp_path / "nope", "auto").compressed == 0


def test_stats_add():
    a = case_csv.CompressStats(1, 2, 3, 4, 5)
    a.add(case_csv.CompressStats(1, 1, 1, 1, 1))
    assert a == case_csv.CompressStats(2, 3, 4, 5, 6)


# --- planning passes ---------------------------------------------------------


def _case(tmp_path: Path) -> tuple[Path, dict]:
    """A planning with tables in input/, an aperture dir and named files."""
    planning = {
        "options": {"input_directory": "input", "output_directory": "out"},
        "simulation": {
            "scenario_array": [{"uid": 1, "input_directory": "scen1"}],
        },
        "sddp_options": {
            "cuts_file": "input/cuts.csv",
            "aperture_directory": str(tmp_path / "apertures"),
        },
        "system": {"demand_array": [{"uid": 1, "lmax": "lmax"}]},
    }
    _write(tmp_path / "input" / "Demand" / "lmax.csv", _BIG)
    _write(tmp_path / "input" / "Demand" / "tiny.csv", _SMALL)
    _write(tmp_path / "input" / "cuts.csv", _BIG)  # top level: left alone
    _write(tmp_path / "input" / "Named" / "named.csv", _BIG)
    planning["system"]["file"] = "Named/named.csv"  # named explicitly
    _write(tmp_path / "scen1" / "Generator" / "pmax.csv", _BIG)
    _write(tmp_path / "apertures" / "Flow" / "discharge.csv", _BIG)
    _write(tmp_path / "out" / "Generator" / "generation_sol.csv", _BIG)
    _write(tmp_path / "input" / "deep" / "x" / "y.csv", _BIG)  # not Class/field
    return tmp_path / "case.json", planning


def test_planning_table_dirs(tmp_path):
    path, planning = _case(tmp_path)
    dirs = case_csv.planning_table_dirs(path, planning)
    assert dirs == [
        (tmp_path / "input").resolve(),
        (tmp_path / "scen1").resolve(),
        (tmp_path / "apertures").resolve(),
    ]
    # default input directory name
    assert case_csv.planning_table_dirs(path, {}) == [(tmp_path / "input").resolve()]


def test_compress_planning_tables(tmp_path):
    path, planning = _case(tmp_path)
    stats = case_csv.compress_planning_tables(path, planning, "auto")
    assert stats.compressed == 3
    for rel in (
        "input/Demand/lmax.csv.zst",
        "input/Demand/tiny.csv",
        "input/cuts.csv",
        "input/Named/named.csv",
        "scen1/Generator/pmax.csv.zst",
        "apertures/Flow/discharge.csv.zst",
        "out/Generator/generation_sol.csv",
        "input/deep/x/y.csv",
    ):
        assert (tmp_path / rel).exists(), rel


def test_compress_planning_tables_never(tmp_path):
    path, planning = _case(tmp_path)
    assert case_csv.compress_planning_tables(path, planning, "never").compressed == 0
    assert (tmp_path / "input" / "Demand" / "lmax.csv").exists()


def test_output_dir_inside_input_dir_is_untouched(tmp_path):
    planning = {"options": {"input_directory": ".", "output_directory": "output"}}
    _write(tmp_path / "Demand" / "lmax.csv", _BIG)
    _write(tmp_path / "output" / "Demand" / "load_sol.csv", _BIG)
    stats = case_csv.compress_planning_tables(tmp_path / "c.json", planning, "auto")
    assert stats.compressed == 1
    assert (tmp_path / "Demand" / "lmax.csv.zst").exists()
    assert (tmp_path / "output" / "Demand" / "load_sol.csv").exists()


def test_output_dir_as_input_dir_is_skipped(tmp_path):
    planning = {"options": {"input_directory": "same", "output_directory": "same"}}
    _write(tmp_path / "same" / "Demand" / "lmax.csv", _BIG)
    stats = case_csv.compress_planning_tables(tmp_path / "c.json", planning, "auto")
    assert stats.compressed == 0


def test_write_planning_compresses_before_the_credential(tmp_path):
    planning = {
        "options": {"input_directory": "input"},
        "system": {"name": "s", "demand_array": [{"uid": 1, "lmax": "lmax"}]},
    }
    _write(tmp_path / "input" / "Demand" / "lmax.csv", _BIG)
    out = write_planning(planning, tmp_path / "s.json")
    assert (tmp_path / "input" / "Demand" / "lmax.csv.zst").exists()
    cred = json.loads((tmp_path / "gtopt_case.cred.json").read_text(encoding="utf-8"))
    assert "lmax.csv.zst" in json.dumps(cred)
    assert 'lmax.csv"' not in json.dumps(cred)
    assert out == tmp_path / "s.json"


def test_write_planning_never(tmp_path):
    planning = {"options": {"input_directory": "input"}, "system": {"name": "s"}}
    _write(tmp_path / "input" / "Demand" / "lmax.csv", _BIG)
    write_planning(
        planning, tmp_path / "s.json", credential=False, compress_csv="never"
    )
    assert (tmp_path / "input" / "Demand" / "lmax.csv").exists()
