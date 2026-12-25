# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of dcfreq2gtopt on synthetic ERA5 + GPU telemetry fixtures."""

from __future__ import annotations

import json
import zipfile
from pathlib import Path

import pytest
from gtopt_shared.system_builder import committed_pmin_violations

from dcfreq2gtopt import (
    CaseOptions,
    DatasetError,
    build_case,
    read_dataset,
    write_case,
)
from dcfreq2gtopt.__main__ import main
from dcfreq2gtopt._freq import (
    PROFILES,
    ElectromechProfile,
    chiller_cop_two_path,
    cooling_demand_mw,
    ffr_requirement_planes,
    lm2500_heat_rate_curve,
    solar_capacity_factor,
    swing_ffr_mw,
    wind_capacity_factor,
)
from dcfreq2gtopt._reader import DcFreqData, WeatherWeek
from dcfreq2gtopt.tests._synthetic import (
    synthetic_weather_week,
    write_synthetic_tree,
    write_synthetic_zip,
)


def test_reader_zip_and_tree(tmp_path: Path) -> None:
    zpath = write_synthetic_zip(tmp_path / "bundle.zip")
    data = read_dataset(zpath)
    assert data.source_name == "bundle.zip"
    assert len(data.weeks) == 3
    assert [m.session for m in data.gpu_sessions] == [1, 2]

    tree = write_synthetic_tree(tmp_path / "extracted", include_2026=False)
    dtree = read_dataset(tree)
    assert len(dtree.weeks) == 2

    w_default = data.select_week("testville")
    assert w_default.start == "2025-06-02" and w_default.n_hours == 168
    w_cold = data.select_week("Coldtown", "2025-01-06")
    assert w_cold.temp_c[0] < 0.0

    prof1 = data.hourly_training_mw(1, 24)
    assert len(prof1) == 24
    assert all(11.4 <= v <= 46.0 for v in prof1)
    # Window 60 s, sub-window 0: 3500 + 300 + 0 + 0 = 3800 W over p95 5500 W.
    assert prof1[0] == pytest.approx(38.0 * 3800.0 / 5500.0)
    prof_mean = data.hourly_training_mw(None, 6)
    expected_mean = 38.0 * ((3800.0 / 5500.0) + (4100.0 / 6000.0)) / 2.0
    assert prof_mean[0] == pytest.approx(expected_mean)


def test_reader_training_clipping_and_errors(tmp_path: Path) -> None:
    data = read_dataset(write_synthetic_tree(tmp_path / "ok"))
    assert data.hourly_training_mw(1, 2, base_mw=10.0, floor_fraction=0.9)[0] == 9.0
    assert data.hourly_training_mw(
        1, 2, base_mw=10.0, floor_fraction=0.0, catchup_mw=-9.0
    )[0] == pytest.approx(1.0)
    with pytest.raises(DatasetError, match="hours must be positive"):
        data.hourly_training_mw(1, 0)
    with pytest.raises(DatasetError, match="unknown GPU session"):
        data.hourly_training_mw(99, 4)
    with pytest.raises(DatasetError, match="unknown site"):
        data.select_week("Nowhere")
    with pytest.raises(DatasetError, match="no Testville week"):
        data.select_week("Testville", "2025-12-01")

    short = WeatherWeek("S", "2025-01-01", "", (1.0,), (1.0,), (1.0,))
    assert short.n_hours == 1
    with pytest.raises(DatasetError, match="non-empty"):
        WeatherWeek("S", "2025-01-01", "", (), (), ())
    with pytest.raises(DatasetError, match="equal length"):
        WeatherWeek("S", "2025-01-01", "", (1.0, 2.0), (1.0,), (1.0,))
    with pytest.raises(DatasetError, match="non-finite"):
        WeatherWeek("S", "2025-01-01", "", (float("nan"),), (1.0,), (1.0,))
    with pytest.raises(DatasetError, match="negative shortwave"):
        WeatherWeek("S", "2025-01-01", "", (1.0,), (1.0,), (-1.0,))

    broken = DcFreqData(
        weeks=data.weeks,
        gpu_sessions=data.gpu_sessions,
        gpu_windows={1: {w: (1.0,) * 80 for w in (60, 300, 600)}},
        source_name="broken",
    )
    with pytest.raises(DatasetError, match="needs >= 150"):
        broken.hourly_training_mw(1, 4)
    missing_win = DcFreqData(
        weeks=data.weeks,
        gpu_sessions=data.gpu_sessions,
        gpu_windows={1: {}},
        source_name="m",
    )
    with pytest.raises(DatasetError, match="has 0 samples"):
        missing_win.hourly_training_mw(1, 2)
    empty = DcFreqData(
        weeks=data.weeks, gpu_sessions=(), gpu_windows={}, source_name="e"
    )
    with pytest.raises(DatasetError, match="no GPU telemetry"):
        empty.hourly_training_mw(None, 4)


def test_reader_malformed_inputs(tmp_path: Path) -> None:
    with pytest.raises(DatasetError, match="does not exist"):
        read_dataset(tmp_path / "missing")
    not_zip = tmp_path / "plain.txt"
    not_zip.write_text("hello", encoding="utf-8")
    with pytest.raises(DatasetError, match="not a directory or zip"):
        read_dataset(not_zip)

    bad_dir = write_synthetic_tree(tmp_path / "bad")
    (bad_dir / "data/weather_era5_2025_holdout_8weeks.json").write_text(
        "{bad", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="invalid JSON"):
        read_dataset(bad_dir)

    (bad_dir / "data/weather_era5_2025_holdout_8weeks.json").write_text(
        "[]", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="'weeks' list"):
        read_dataset(bad_dir)

    (bad_dir / "data/weather_era5_2025_holdout_8weeks.json").write_text(
        json.dumps({"weeks": [{"site": "X", "start": "2025-01-01", "hourly": {}}]}),
        encoding="utf-8",
    )
    with pytest.raises(DatasetError, match="malformed weather week"):
        read_dataset(bad_dir)

    bad_dir = write_synthetic_tree(tmp_path / "bad26")
    (bad_dir / "data/weather_era5_2026_sequential_6weeks.json").write_text(
        "{bad", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="invalid JSON"):
        read_dataset(bad_dir)

    bad_dir = write_synthetic_tree(tmp_path / "badprov")
    (bad_dir / "data/gpu_telemetry_h100_b200_provenance.json").write_text(
        "{}", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="invalid GPU provenance"):
        read_dataset(bad_dir)
    (bad_dir / "data/gpu_telemetry_h100_b200_provenance.json").write_text(
        json.dumps({"sessions": [{"gpu": "H100"}]}), encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="malformed GPU provenance row"):
        read_dataset(bad_dir)
    (bad_dir / "data/gpu_telemetry_h100_b200_provenance.json").write_text(
        json.dumps({"sessions": []}), encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="lists no sessions"):
        read_dataset(bad_dir)
    (bad_dir / "data/gpu_telemetry_h100_b200_provenance.json").write_text(
        json.dumps({"sessions": [{"session": 1, "session_gpu_power_p95_w": 0}]}),
        encoding="utf-8",
    )
    with pytest.raises(DatasetError, match="must be positive"):
        read_dataset(bad_dir)

    bad_dir = write_synthetic_tree(tmp_path / "badcsv")
    (bad_dir / "data/gpu_telemetry_h100_b200_windows.csv").write_text(
        "a,b\n1,2\n", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="missing columns"):
        read_dataset(bad_dir)
    header = "session,window_start_s,t_s,gpu_power_w\n"
    (bad_dir / "data/gpu_telemetry_h100_b200_windows.csv").write_text(
        header + "x,60,0,1\n", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="bad numeric field"):
        read_dataset(bad_dir)
    (bad_dir / "data/gpu_telemetry_h100_b200_windows.csv").write_text(
        header + "99,60,0,1\n", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="not in provenance"):
        read_dataset(bad_dir)
    (bad_dir / "data/gpu_telemetry_h100_b200_windows.csv").write_text(
        header + "1,60,0,-5\n", encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="invalid gpu_power_w"):
        read_dataset(bad_dir)

    zpath = write_synthetic_zip(tmp_path / "empty.zip", include_2026=False)
    with zipfile.ZipFile(zpath, "a") as zf:
        zf.writestr("data/weather_era5_2025_holdout_8weeks.json", "{}")
    with pytest.raises(DatasetError, match="'weeks' list"):
        read_dataset(zpath)

    no_files = write_synthetic_tree(tmp_path / "nofiles")
    (no_files / "data/gpu_telemetry_h100_b200_windows.csv").unlink()
    with pytest.raises(DatasetError, match="input file not found"):
        read_dataset(no_files)

    no_weeks = write_synthetic_tree(tmp_path / "noweeks", include_2026=False)
    (no_weeks / "data/weather_era5_2025_holdout_8weeks.json").write_text(
        json.dumps({"weeks": []}), encoding="utf-8"
    )
    with pytest.raises(DatasetError, match="no ERA5 weather weeks"):
        read_dataset(no_weeks)

    partial_zip = tmp_path / "partial.zip"
    with zipfile.ZipFile(partial_zip, "w") as zf:
        zf.writestr(
            "data/weather_era5_2025_holdout_8weeks.json",
            json.dumps({"weeks": [synthetic_weather_week()]}),
        )
    with pytest.raises(DatasetError, match="archive member not found"):
        read_dataset(partial_zip)


def test_freq_physics() -> None:
    assert wind_capacity_factor(0.0) == 0.05
    assert wind_capacity_factor(3.0 * 3.6) == 0.05
    assert wind_capacity_factor(7.5 * 3.6) == pytest.approx((4.5 / 9.0) ** 3)
    assert wind_capacity_factor(15.0 * 3.6) == 0.95
    assert wind_capacity_factor(30.0 * 3.6) == 0.05

    assert solar_capacity_factor(0.0) == 0.0
    assert solar_capacity_factor(500.0) == pytest.approx(0.425)
    assert solar_capacity_factor(2000.0) == 1.0

    assert chiller_cop_two_path(20.0) == pytest.approx(6.2)
    assert chiller_cop_two_path(50.0) == 3.8
    assert chiller_cop_two_path(0.0) == pytest.approx(14.0)
    assert chiller_cop_two_path(-10.0) == 14.0
    assert chiller_cop_two_path(7.5) == pytest.approx(6.675 + 0.5 * (14.0 - 6.675))

    assert cooling_demand_mw(0.0, -40.0) == 3.0
    assert cooling_demand_mw(500.0, 45.0) == 26.0
    assert cooling_demand_mw(80.0, 35.0) > 3.0

    bp, hrs, noload_cost, noload_fuel, vom = lm2500_heat_rate_curve(25.0, 4)
    assert bp == [6.25, 12.5, 18.75, 25.0]
    assert all(b < a for b, a in zip(hrs, hrs[1:], strict=False))
    assert noload_fuel == pytest.approx(50.6)
    assert noload_cost == pytest.approx(227.7)
    assert vom == 3.50
    with pytest.raises(ValueError, match="must be positive"):
        lm2500_heat_rate_curve(0.0)
    with pytest.raises(ValueError, match="must be positive"):
        lm2500_heat_rate_curve(25.0, 0)

    # Published swing-equation estimates of sfpe-q376 results/exp02 (trip 25 MW;
    # exp02 sweeps H on the conservative slew=0.5 MW/s, D=0.30 pu/Hz plant).
    assert swing_ffr_mw(0.0, 3, PROFILES["conservative"]) == 0.0
    assert swing_ffr_mw(
        25.0, 3, PROFILES["conservative"], df_lim_hz=1.0
    ) == pytest.approx(22.147783446719785, abs=1e-9)
    exp02_h5 = ElectromechProfile(
        inertia_s=5.0, gov_slew_mw_s=0.5, damping_pu_hz=0.30, ffr_delay_s=0.0
    )
    assert swing_ffr_mw(25.0, 3, exp02_h5, df_lim_hz=1.0) == pytest.approx(
        19.913493214440525, abs=1e-9
    )
    assert swing_ffr_mw(25.0, 3, PROFILES["nominal"], df_lim_hz=1.0) < 19.913493
    # 150 ms FFR delay + 0.25 s lag exceeds the inertial energy budget at H=3.5 s.
    delayed = PROFILES["conservative"].__class__(
        inertia_s=3.5, gov_slew_mw_s=0.5, damping_pu_hz=0.30, ffr_delay_s=0.15
    )
    assert swing_ffr_mw(25.0, 3, delayed, df_lim_hz=1.0) == pytest.approx(24.5)

    planes = ffr_requirement_planes(
        PROFILES["conservative"], f_min_hz=59.0, relay_margin_mw=0.0
    )
    assert len(planes) == 9
    for n_on in (2, 3, 4):
        i_pre = n_on * 3.5 * 25.0
        for c in range(5, 26):
            req = max(
                p["alpha"] + p["inertia_coef"] * i_pre + p["contingency_coef"] * c
                for p in planes
            )
            exact = swing_ffr_mw(
                float(c), n_on - 1, PROFILES["conservative"], df_lim_hz=1.0
            )
            assert req >= exact - 1e-4
            assert req - exact < 5.0
    with pytest.raises(ValueError, match="f_min_hz"):
        ffr_requirement_planes(PROFILES["conservative"], f_min_hz=60.0)
    with pytest.raises(ValueError, match="at least two points"):
        ffr_requirement_planes(PROFILES["conservative"], trip_grid_mw=(25.0,))


def test_build_case(tmp_path: Path) -> None:
    data = read_dataset(write_synthetic_tree(tmp_path / "tree"))
    case = build_case(data, CaseOptions(site="Testville", hours=12))
    sys = case["system"]
    assert sys["name"] == "dc_freq_reserve_campus"
    assert len(case["simulation"]["block_array"]) == 12
    assert case["simulation"]["stage_array"][0]["chronological"] is True
    assert len(sys["bus_array"]) == 6 and len(sys["line_array"]) == 5
    assert len(sys["reserve_zone_array"]) == 2
    assert len(sys["inertia_provision_array"]) == 4
    assert (
        committed_pmin_violations(sys["generator_array"], sys["commitment_array"]) == []
    )
    for line in sys["line_array"]:
        assert line["tmax_ab"] > 0
        assert line["tmax_ab"] == line["tmax_ba"]
    bess_provs = [
        p for p in sys["reserve_provision_array"] if p["generator"] == "gfm_bess_gen"
    ]
    assert len(bess_provs) == 2
    assert all(p["ur_provision_factor"] == 1.0 for p in bess_provs)

    no_freq = build_case(
        data,
        CaseOptions(
            site="Coldtown",
            week_start=None,
            day_idx=1,
            hours=6,
            gpu_session=None,
            frequency_reserve=False,
            losses="none",
            contingency_mode="report",
        ),
    )
    assert len(no_freq["system"]["reserve_zone_array"]) == 1
    assert len(no_freq["system"]["reserve_provision_array"]) == 5
    assert no_freq["options"]["model_options"]["line_losses_mode"] == "none"
    assert no_freq["options"]["model_options"]["contingency_mode"] == "report"

    with pytest.raises(DatasetError, match="unknown profile"):
        build_case(data, CaseOptions(site="Testville", profile="bogus"))
    with pytest.raises(DatasetError, match="unknown losses"):
        build_case(data, CaseOptions(site="Testville", losses="bogus"))
    with pytest.raises(DatasetError, match="unknown contingency_mode"):
        build_case(data, CaseOptions(site="Testville", contingency_mode="bogus"))
    with pytest.raises(DatasetError, match=r"hours must be in"):
        build_case(data, CaseOptions(site="Testville", hours=0))
    with pytest.raises(DatasetError, match=r"hours must be in"):
        build_case(data, CaseOptions(site="Testville", hours=169))
    with pytest.raises(DatasetError, match="day_idx must be >= 0"):
        build_case(data, CaseOptions(site="Testville", day_idx=-1))
    with pytest.raises(DatasetError, match="exceeds it"):
        build_case(data, CaseOptions(site="Testville", day_idx=7, hours=24))

    out = write_case(case, tmp_path / "out", credential=False)
    assert out.is_file() and out.name == "dc_freq_reserve_campus.json"


def test_cli(tmp_path: Path) -> None:
    zpath = write_synthetic_zip(tmp_path / "bundle.zip")
    out = tmp_path / "cli_out"
    rc = main(
        [
            str(zpath),
            "--site",
            "Testville",
            "--hours",
            "4",
            "--gpu-session",
            "0",
            "--no-case-credential",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    saved = json.loads(
        (out / "dc_freq_reserve_campus.json").read_text(encoding="utf-8")
    )
    assert len(saved["simulation"]["block_array"]) == 4
    assert main([str(tmp_path / "nope.zip"), "-o", str(out)]) == 2


@pytest.mark.parametrize(
    ("argv", "flag"),
    [
        (["--hours", "0"], "--hours"),
        (["--hours", "169"], "--hours"),
        (["--day-idx", "-1"], "--day-idx"),
        (["--day-idx", "7"], "--day-idx"),
        (["--gpu-session", "33"], "--gpu-session"),
        (["--f-min-hz", "60"], "--f-min-hz"),
        (["--f-min-hz", "nan"], "--f-min-hz"),
        (["--demand-fail-cost", "inf"], "--demand-fail-cost"),
    ],
)
def test_check_options_rejects_out_of_range(
    argv: list[str], flag: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] --check-options returned 0 for values the conversion
    rejects, or wrote as NaN: now rc 2 naming the option, without reading
    the input."""
    with pytest.raises(SystemExit) as exc:
        main(["no.zip", *argv, "--check-options"])
    assert exc.value.code == 2
    assert flag in capsys.readouterr().err


def test_check_options_accepts_valid(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        main(["no.zip", "--day-idx", "6", "--hours", "24", "--check-options"])
    assert exc.value.code == 0, capsys.readouterr().err


def test_reader_zip_member_over_budget_is_refused(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """An oversized (zip-bomb) member is refused before it is inflated."""
    from gtopt_shared.safe_archive import ArchiveLimitError  # noqa: PLC0415

    zpath = write_synthetic_zip(tmp_path / "bundle.zip")
    monkeypatch.setenv("GTOPT_MAX_EXTRACT_BYTES", "64")
    with pytest.raises(ArchiveLimitError):
        read_dataset(zpath)
    monkeypatch.delenv("GTOPT_MAX_EXTRACT_BYTES")
    assert read_dataset(zpath).source_name == "bundle.zip"
