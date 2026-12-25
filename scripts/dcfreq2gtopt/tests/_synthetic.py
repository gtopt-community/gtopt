# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic sfpe-q376 archive fixtures (no real dataset required)."""

from __future__ import annotations

import csv
import io
import json
import math
import zipfile
from pathlib import Path
from typing import Any


def synthetic_weather_week(
    site: str = "Testville",
    start: str = "2025-06-02",
    *,
    n_hours: int = 168,
    base_temp_c: float = 25.0,
) -> dict[str, Any]:
    times = [f"{start}T{h % 24:02d}:00" for h in range(n_hours)]
    temp = [
        base_temp_c + 8.0 * math.sin(2.0 * math.pi * (h - 8) / 24.0)
        for h in range(n_hours)
    ]
    wind = [18.0 + 14.0 * math.sin(2.0 * math.pi * h / 24.0) for h in range(n_hours)]
    ghi = [
        max(0.0, 900.0 * math.sin(math.pi * ((h % 24) - 6) / 12.0))
        for h in range(n_hours)
    ]
    return {
        "site": site,
        "start": start,
        "url": f"https://example.invalid/era5?site={site}&start={start}",
        "hourly_units": {
            "temperature_2m": "°C",
            "wind_speed_100m": "km/h",
            "shortwave_radiation": "W/m²",
        },
        "hourly": {
            "time": times,
            "temperature_2m": temp,
            "wind_speed_100m": wind,
            "shortwave_radiation": ghi,
        },
    }


def synthetic_provenance(sessions: tuple[int, ...] = (1, 2)) -> dict[str, Any]:
    return {
        "source_doi": "10.6084/m9.figshare.00000000.v1",
        "license": "CC BY 4.0",
        "sessions": [
            {
                "session": s,
                "gpu": "H100" if s % 2 else "B200",
                "workload": "language" if s % 2 else "diffusion",
                "session_gpu_power_p95_w": 5000.0 + 500.0 * s,
                "n_valid_samples": 45000,
            }
            for s in sessions
        ],
    }


def synthetic_gpu_csv(
    sessions: tuple[int, ...] = (1, 2), *, n_samples: int = 601
) -> str:
    buf = io.StringIO()
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(["session", "window_start_s", "t_s", "gpu_power_w"])
    for s in sessions:
        for w_idx, w_start in enumerate((60, 300, 600)):
            for k in range(n_samples):
                sub = min(7, k // 75)
                power = 3500.0 + 300.0 * s + 150.0 * w_idx + 80.0 * sub
                w.writerow([s, w_start, f"{k * 0.02:.6f}", f"{power:.6f}"])
    return buf.getvalue()


def write_synthetic_tree(
    root: Path,
    *,
    sessions: tuple[int, ...] = (1, 2),
    include_2026: bool = True,
) -> Path:
    data = root / "data"
    data.mkdir(parents=True, exist_ok=True)
    w2025 = {
        "source": "Open-Meteo ERA5",
        "weeks": [
            synthetic_weather_week("Testville", "2025-06-02", base_temp_c=30.0),
            synthetic_weather_week("Coldtown", "2025-01-06", base_temp_c=-15.0),
        ],
    }
    (data / "weather_era5_2025_holdout_8weeks.json").write_text(
        json.dumps(w2025), encoding="utf-8"
    )
    if include_2026:
        w2026 = {
            "source": "Open-Meteo ERA5",
            "weeks": [synthetic_weather_week("Testville", "2026-02-02")],
        }
        (data / "weather_era5_2026_sequential_6weeks.json").write_text(
            json.dumps(w2026), encoding="utf-8"
        )
    (data / "gpu_telemetry_h100_b200_provenance.json").write_text(
        json.dumps(synthetic_provenance(sessions)), encoding="utf-8"
    )
    (data / "gpu_telemetry_h100_b200_windows.csv").write_text(
        synthetic_gpu_csv(sessions), encoding="utf-8"
    )
    return root


def write_synthetic_zip(
    path: Path, *, sessions: tuple[int, ...] = (1, 2), include_2026: bool = True
) -> Path:
    tree = write_synthetic_tree(
        path.parent / f"{path.stem}_tree", sessions=sessions, include_2026=include_2026
    )
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as zf:
        for file in sorted(tree.rglob("*")):
            if file.is_file():
                zf.write(file, file.relative_to(tree).as_posix())
        zf.writestr("01_Manuscript_Do_Not_Redistribute.pdf", b"%PDF-1.4 fake")
    return path
