"""Tests for tools/gtopt_compare_csv.py (golden CSV comparator).

Pins the robustness contract used by the ``e2e_*_compare_*`` integration
tests: columns are matched by name, only golden columns are compared,
run-dependent telemetry columns are never compared, and new columns
appended to ``solution.csv`` do not break existing goldens.

Run:  cd tools && python -m pytest test_gtopt_compare_csv.py -q
"""

from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))

# pylint: disable=wrong-import-position
import gtopt_compare_csv

_GOLDEN = (
    "scene,phase,status,status_name,obj_value,kappa,max_kappa,gap,gap_change\n"
    "0,0,0,optimal,23163.424133184083,284,284,0,1\n"
)
_ACTUAL_NEW_COLS = (
    "scene,phase,status,status_name,obj_value,kappa,max_kappa,gap,gap_change,"
    "solve_ticks,solve_time_s,solve_calls,infeasible_count\n"
    "0,0,0,optimal,23163.424133184083,99,99,0,1,0.0123,0.004567,3,1\n"
)


def _compare(tmp_path, actual: str, expected: str, **kw):
    a = tmp_path / "actual.csv"
    e = tmp_path / "expected.csv"
    a.write_text(actual, encoding="utf-8")
    e.write_text(expected, encoding="utf-8")
    return gtopt_compare_csv.compare_csv(str(a), str(e), **kw)


def test_extra_appended_columns_are_ignored(tmp_path):
    errors, warnings = _compare(tmp_path, _ACTUAL_NEW_COLS, _GOLDEN, strict=True)
    assert not errors
    assert not warnings


def test_telemetry_columns_never_compared(tmp_path):
    golden = _ACTUAL_NEW_COLS
    actual = _ACTUAL_NEW_COLS.replace("0.0123,0.004567,3,1", "9.9,1.5,42,0")
    actual = actual.replace(",99,99,", ",1e9,1e9,")
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings


def test_skip_columns_cover_solution_telemetry():
    telemetry = "kappa max_kappa solve_ticks solve_time_s solve_calls infeasible_count"
    assert set(telemetry.split()) <= gtopt_compare_csv.SKIP_COLUMNS
    assert "obj_value" not in gtopt_compare_csv.SKIP_COLUMNS
    assert "status" not in gtopt_compare_csv.SKIP_COLUMNS


def test_proven_bound_columns_never_compared(tmp_path):
    """The bound depends on the solver, not on the solution."""
    header = (
        "scene,phase,status,obj_value,best_bound,bound_gap_abs,bound_gap,"
        "bound_kind,relaxed_tolerance\n"
    )
    golden = header + "0,0,0,10.5,10.4,0.1,0.0095,exact,0\n"
    actual = header + "0,0,0,10.5,,,,,\n"
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings


def test_build_metadata_columns_never_compared(tmp_path):
    """A golden carrying gtopt_version/gtopt_revision still matches a newer build."""
    header = "scene,phase,status,obj_value,gtopt_version,gtopt_revision\n"
    golden = header + "0,0,0,10.5,1.1.0,v1.1.0\n"
    actual = header + "0,0,0,10.5,1.2.0-dev,v1.1.0-23-gabc-dirty\n"
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings


def _solution(obj: str, scale: str | None) -> str:
    header = "scene,phase,status,status_name,obj_value,kappa,gap"
    row = f"0,0,0,optimal,{obj},5,0"
    if scale is not None:
        header += ",solve_time_s,scale_objective"
        row += f",0.01,{scale}"
    return f"{header}\n{row}\n"


def test_obj_value_compared_in_physical_units(tmp_path):
    # Same physical objective, both sides declare scale_objective.
    golden = _solution("23163.424", "1000")
    actual = _solution("23163.424", "1")
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings


def test_legacy_raw_golden_is_rescaled(tmp_path):
    # Legacy golden without scale_objective holding the LP-raw objective
    # (obj / 1000) compares equal to the physical output.
    golden = _solution("23.163424", None)
    actual = _solution("23163.424", "1000")
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings
    # ... and a legacy golden already in physical units also matches.
    golden = _solution("23163.424", None)
    errors, _ = _compare(tmp_path, actual, golden, strict=True)
    assert not errors


def test_rescaled_comparison_catches_real_objective_change(tmp_path):
    # A 1 % objective change is caught after rescaling a legacy raw golden...
    golden = _solution("23.163424", None)
    actual = _solution("23395.058", "1000")
    errors, _ = _compare(tmp_path, actual, golden, strict=True)
    assert any("Objective mismatch" in e for e in errors)
    # ... and between two scale-aware files, even in non-strict mode
    # (the optimal objective is unique, unlike degenerate primals).
    golden = _solution("23163.424", "1000")
    errors, _ = _compare(tmp_path, actual, golden, strict=False)
    assert any("Objective mismatch" in e for e in errors)
    # A scale-aware golden is NOT re-interpreted: a raw-unit actual fails.
    actual = _solution("23.163424", "1000")
    errors, _ = _compare(tmp_path, actual, golden, strict=False)
    assert any("Objective mismatch" in e for e in errors)


def test_obj_value_mismatch_is_detected(tmp_path):
    actual = _ACTUAL_NEW_COLS.replace("23163.424133184083", "23164.5")
    errors, _ = _compare(tmp_path, actual, _GOLDEN, strict=False)
    assert any("obj_value" in e for e in errors)


def test_status_mismatch_is_error(tmp_path):
    actual = _ACTUAL_NEW_COLS.replace(",optimal,", ",infeasible,")
    errors, _ = _compare(tmp_path, actual, _GOLDEN)
    assert any("status_name" in e for e in errors)


def test_missing_golden_column_is_error(tmp_path):
    actual = "scene,phase,status,status_name,kappa\n0,0,0,optimal,1\n"
    errors, _ = _compare(tmp_path, actual, _GOLDEN)
    assert any("missing" in e and "obj_value" in e for e in errors)


def test_reordered_columns_match_by_name(tmp_path):
    golden = "a,b,c\n1,2,3\n"
    actual = "c,a,b\n3,1,2\n"
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings


def test_extra_uid_column_is_error(tmp_path):
    golden = '"scenario","stage","block","uid:1"\n1,1,1,5\n'
    actual = '"scenario","stage","block","uid:1","uid:2"\n1,1,1,5,7\n'
    errors, _ = _compare(tmp_path, actual, golden)
    assert any("uid:2" in e for e in errors)


def test_wide_values_within_tolerance(tmp_path):
    golden = '"scenario","stage","block","uid:1","uid:2"\n1,1,1,5,-0\n'
    actual = '"scenario","stage","block","uid:1","uid:2"\n1,1,1,5.0000000001,0\n'
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings


def test_line_count_mismatch_is_error(tmp_path):
    errors, _ = _compare(tmp_path, _GOLDEN + "0,1,0,optimal,1,1,1,0,1\n", _GOLDEN)
    assert any("Line count" in e for e in errors)


def test_dropped_skip_column_is_not_an_error(tmp_path):
    golden = "scene,obj_value,kappa\n0,5,99\n"
    actual = "scene,obj_value\n0,5\n"
    errors, warnings = _compare(tmp_path, actual, golden, strict=True)
    assert not errors
    assert not warnings


def test_tie_group_compares_group_sum(tmp_path):
    """Equal-cost units: a different split of the same total passes."""
    hdr = '"scenario","stage","block","uid","value"\n'
    actual = tmp_path / "a.csv"
    expected = tmp_path / "e.csv"
    actual.write_text(hdr + "1,1,1,1,10\n1,1,1,5,124.92\n1,1,1,7,410\n")
    expected.write_text(hdr + "1,1,1,1,10\n1,1,1,5,534.92\n")
    errors, _ = gtopt_compare_csv.compare_csv(str(actual), str(expected), strict=True)
    assert errors
    errors, _ = gtopt_compare_csv.compare_csv(
        str(actual), str(expected), strict=True, tie_groups=[[5, 7]]
    )
    assert not errors
    # The group total is still checked strictly.
    actual.write_text(hdr + "1,1,1,1,10\n1,1,1,5,124.92\n1,1,1,7,400\n")
    errors, _ = gtopt_compare_csv.compare_csv(
        str(actual), str(expected), strict=True, tie_groups=[[5, 7]]
    )
    assert errors


def test_tie_group_cli_and_wide_layout(tmp_path):
    hdr = '"scenario","stage","block","uid","value"\n'
    actual = tmp_path / "a.csv"
    expected = tmp_path / "e.csv"
    actual.write_text(hdr + "1,1,1,5,0\n1,1,1,7,410\n")
    expected.write_text(hdr + "1,1,1,5,410\n")
    assert (
        gtopt_compare_csv.main(
            [str(actual), str(expected), "--strict", "--tie-group", "5,7"]
        )
        == 0
    )
    wide = tmp_path / "w.csv"
    wide.write_text("scenario,stage,block,obj\n1,1,1,3\n")
    errors, _ = gtopt_compare_csv.compare_csv(str(wide), str(wide), tie_groups=[[5, 7]])
    assert errors


def test_abs_tolerance_accepts_a_degenerate_dual_band(tmp_path):
    """--abs-tolerance: a small absolute shift (a degenerate dual, or a
    reduced cost near zero where the relative check is meaningless)
    passes; a larger one still fails in strict mode."""
    hdr = '"scenario","stage","block","uid","value"\n'
    expected = hdr + "1,1,2,1,19.984663\n1,1,2,3,0.015337\n"
    shifted = hdr + "1,1,2,1,19.991234\n1,1,2,3,0.0087654\n"
    errors, _ = _compare(tmp_path, shifted, expected, strict=True)
    assert len(errors) == 2
    errors, _ = _compare(tmp_path, shifted, expected, strict=True, abs_tolerance=0.02)
    assert not errors
    far = hdr + "1,1,2,1,19.9\n1,1,2,3,0.015337\n"
    errors, _ = _compare(tmp_path, far, expected, strict=True, abs_tolerance=0.02)
    assert len(errors) == 1


def test_abs_tolerance_cli_and_wide_layout(tmp_path):
    actual = tmp_path / "a.csv"
    expected = tmp_path / "e.csv"
    actual.write_text("scenario,stage,block,uid:1\n1,1,1,20.0\n")
    expected.write_text("scenario,stage,block,uid:1\n1,1,1,19.99\n")
    assert gtopt_compare_csv.main([str(actual), str(expected), "--strict"]) == 1
    assert (
        gtopt_compare_csv.main(
            [str(actual), str(expected), "--strict", "--abs-tolerance", "0.05"]
        )
        == 0
    )


def test_abs_tolerance_never_relaxes_the_objective(tmp_path):
    actual = _GOLDEN.replace("23163.424133184083", "23163.9")
    errors, _ = _compare(tmp_path, actual, _GOLDEN, strict=True, abs_tolerance=1.0)
    assert errors


# ── compressed goldens (committed CSVs >= 4 KiB are .csv.zst) ────────────


def _zst(data: bytes) -> bytes:
    import zstandard  # pylint: disable=import-outside-toplevel

    return zstandard.ZstdCompressor(level=19).compress(data)


def test_zst_golden_read_and_resolved_from_csv_name(tmp_path):
    actual = tmp_path / "actual.csv"
    actual.write_text(_GOLDEN, encoding="utf-8")
    golden = tmp_path / "golden.csv"
    (tmp_path / "golden.csv.zst").write_bytes(_zst(_GOLDEN.encode()))
    # Named .csv, only .csv.zst committed: resolved and decompressed.
    assert gtopt_compare_csv.resolve_csv_path(str(golden)) == str(golden) + ".zst"
    errors, _ = gtopt_compare_csv.compare_csv(str(actual), str(golden))
    assert not errors
    assert gtopt_compare_csv.main([str(actual), str(golden), "--strict"]) == 0


def test_plain_csv_wins_and_other_codecs(tmp_path):
    import bz2  # pylint: disable=import-outside-toplevel
    import gzip  # pylint: disable=import-outside-toplevel
    import lzma  # pylint: disable=import-outside-toplevel

    plain = tmp_path / "x.csv"
    plain.write_text("a\n1\n", encoding="utf-8")
    (tmp_path / "x.csv.zst").write_bytes(_zst(b"a\n2\n"))
    assert gtopt_compare_csv.read_csv_text(str(plain)) == "a\n1\n"
    for ext, comp in (
        (".gz", gzip.compress),
        (".xz", lzma.compress),
        (".bz2", bz2.compress),
    ):
        path = tmp_path / f"y.csv{ext}"
        path.write_bytes(comp(b"a\n3\n"))
        assert gtopt_compare_csv.read_csv_text(str(path)) == "a\n3\n"
    # Not a .csv name: returned unchanged even when missing.
    assert gtopt_compare_csv.resolve_csv_path("nope.txt") == "nope.txt"


def test_zstd_fallbacks(tmp_path, monkeypatch):
    """Without compression.zstd / zstandard the zstd command decodes."""
    real_import = gtopt_compare_csv.importlib.import_module

    def no_modules(name):
        if name in ("compression.zstd", "zstandard"):
            raise ImportError(name)
        return real_import(name)

    monkeypatch.setattr(gtopt_compare_csv.importlib, "import_module", no_modules)
    path = tmp_path / "z.csv.zst"
    path.write_bytes(_zst(b"a\n4\n"))
    if gtopt_compare_csv.shutil.which("zstd"):
        assert gtopt_compare_csv.read_csv_text(str(path)) == "a\n4\n"
    monkeypatch.setattr(gtopt_compare_csv.shutil, "which", lambda _n: None)
    try:
        gtopt_compare_csv.read_csv_text(str(path))
    except RuntimeError as exc:
        assert "zstd" in str(exc)
    else:
        raise AssertionError("expected RuntimeError")


def test_zstandard_path(tmp_path, monkeypatch):
    """The zstandard package decodes when compression.zstd is absent."""
    real_import = gtopt_compare_csv.importlib.import_module

    def no_stdlib(name):
        if name == "compression.zstd":
            raise ImportError(name)
        return real_import(name)

    monkeypatch.setattr(gtopt_compare_csv.importlib, "import_module", no_stdlib)
    path = tmp_path / "z.csv.zst"
    path.write_bytes(_zst(b"a\n5\n"))
    assert gtopt_compare_csv.read_csv_text(str(path)) == "a\n5\n"


def test_missing_compressed_golden_is_usage_error(tmp_path):
    actual = tmp_path / "actual.csv"
    actual.write_text(_GOLDEN, encoding="utf-8")
    assert gtopt_compare_csv.main([str(actual), str(tmp_path / "none.csv")]) == 2
