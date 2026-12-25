# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reader for the DataPort ``10.21227/sfpe-q376`` reproducibility archive.

Reads the bundled ERA5 site-week JSON files, the measured 8-GPU H100/B200
telemetry CSV and its provenance index from either the original ``.zip``
archive or an extracted directory, without extracting manuscripts or
running any of the archive's code.
"""

from __future__ import annotations

import csv
import io
import json
import math
import os
import zipfile
from contextlib import ExitStack
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.safe_archive import ENV_MAX_BYTES, check_zip, max_extract_bytes

WEATHER_2025 = "data/weather_era5_2025_holdout_8weeks.json"
WEATHER_2026 = "data/weather_era5_2026_sequential_6weeks.json"
GPU_CSV = "data/gpu_telemetry_h100_b200_windows.csv"
GPU_PROVENANCE = "data/gpu_telemetry_h100_b200_provenance.json"
#: Ceiling on one archive member read into memory (the DataPort members
#: are a few MB); ``$GTOPT_MAX_EXTRACT_BYTES`` overrides it.
MAX_MEMBER_BYTES = 2 * 1024**3
WINDOW_STARTS_S = (60, 300, 600)
SUBWINDOWS_PER_WINDOW = 8
SAMPLES_PER_SUBWINDOW = 75


class DatasetError(ValueError):
    """Missing, malformed or inconsistent sfpe-q376 input data."""


@dataclass(frozen=True)
class WeatherWeek:
    """One 168-hour ERA5 site-week (UTC)."""

    site: str
    start: str
    url: str
    temp_c: tuple[float, ...]
    wind_kmh: tuple[float, ...]
    ghi_w_m2: tuple[float, ...]

    def __post_init__(self) -> None:
        n = len(self.temp_c)
        if n == 0 or len(self.wind_kmh) != n or len(self.ghi_w_m2) != n:
            raise DatasetError(
                f"ERA5 week {self.site} {self.start}: weather series must be "
                f"non-empty and equal length (got {n}, {len(self.wind_kmh)}, "
                f"{len(self.ghi_w_m2)})"
            )
        series = (*self.temp_c, *self.wind_kmh, *self.ghi_w_m2)
        if not all(math.isfinite(v) for v in series):
            raise DatasetError(f"ERA5 week {self.site} {self.start}: non-finite value")
        if any(v < 0.0 for v in self.ghi_w_m2):
            raise DatasetError(
                f"ERA5 week {self.site} {self.start}: negative shortwave radiation"
            )

    @property
    def n_hours(self) -> int:
        return len(self.temp_c)


@dataclass(frozen=True)
class GpuSession:
    """Provenance metadata of one measured 8-GPU node session."""

    session: int
    gpu: str
    workload: str
    p95_w: float


@dataclass(frozen=True)
class DcFreqData:
    """Weather weeks and measured GPU telemetry windows of the archive."""

    weeks: tuple[WeatherWeek, ...]
    gpu_sessions: tuple[GpuSession, ...]
    gpu_windows: dict[int, dict[int, tuple[float, ...]]]
    source_name: str

    def select_week(self, site: str, week_start: str | None = None) -> WeatherWeek:
        """Return the requested site week (first of *site* when unspecified)."""
        candidates = [w for w in self.weeks if w.site.lower() == site.lower()]
        if not candidates:
            sites = sorted({w.site for w in self.weeks})
            raise DatasetError(f"unknown site {site!r}; available sites: {sites}")
        if week_start is None:
            return candidates[0]
        for w in candidates:
            if w.start == week_start:
                return w
        starts = [w.start for w in candidates]
        raise DatasetError(
            f"no {site} week starting {week_start!r}; available starts: {starts}"
        )

    def session_meta(self, session: int) -> GpuSession:
        for meta in self.gpu_sessions:
            if meta.session == session:
                return meta
        ids = [m.session for m in self.gpu_sessions]
        raise DatasetError(f"unknown GPU session {session}; available: {ids}")

    def hourly_training_mw(
        self,
        session: int | None,
        hours: int,
        *,
        base_mw: float = 38.0,
        floor_fraction: float = 0.30,
        catchup_mw: float = 8.0,
    ) -> list[float]:
        """Hourly elastic training load [MW] shaped by measured 8-GPU power.

        Each 12-s telemetry window holds 601 samples at 20 ms (eight 1.5-s
        sub-windows of 75 samples, the last including the endpoint).  Hour
        ``h`` of the day takes sub-window ``h // 3`` of window
        ``WINDOW_STARTS_S[h % 3]``; its mean 8-GPU power normalised by the
        session p95 scales ``base_mw`` and is clipped to
        ``[floor_fraction * base_mw, base_mw + catchup_mw]``.  With
        ``session=None`` the normalised shapes of all sessions are averaged.
        """
        if hours <= 0:
            raise DatasetError(f"hours must be positive, got {hours}")
        metas = (
            [self.session_meta(session)]
            if session is not None
            else list(self.gpu_sessions)
        )
        if not metas:
            raise DatasetError("archive has no GPU telemetry sessions")
        lo = floor_fraction * base_mw
        hi = base_mw + catchup_mw
        out: list[float] = []
        for h in range(hours):
            w_start = WINDOW_STARTS_S[h % len(WINDOW_STARTS_S)]
            sub = (h // len(WINDOW_STARTS_S)) % SUBWINDOWS_PER_WINDOW
            begin = sub * SAMPLES_PER_SUBWINDOW
            shapes: list[float] = []
            for meta in metas:
                samples = self.gpu_windows.get(meta.session, {}).get(w_start)
                need = begin + SAMPLES_PER_SUBWINDOW
                if samples is None or len(samples) < need:
                    raise DatasetError(
                        f"GPU session {meta.session} window {w_start}s has "
                        f"{0 if samples is None else len(samples)} samples, "
                        f"needs >= {need}"
                    )
                end = len(samples) if sub == SUBWINDOWS_PER_WINDOW - 1 else need
                chunk = samples[begin:end]
                shapes.append((sum(chunk) / len(chunk)) / meta.p95_w)
            mw = base_mw * (sum(shapes) / len(shapes))
            out.append(min(hi, max(lo, mw)))
        return out


def _read_member(root: Path, zf: zipfile.ZipFile | None, rel: str) -> bytes:
    if zf is not None:
        try:
            info = zf.getinfo(rel)
        except KeyError as exc:
            raise DatasetError(f"archive member not found: {rel}") from exc
        # The member is decompressed into memory: check its declared size
        # first (zipfile never reads past it), so a zip bomb is refused
        # before it is inflated.
        limit = max_extract_bytes() if os.environ.get(ENV_MAX_BYTES) else None
        check_zip(zf, [info], max_bytes=limit or MAX_MEMBER_BYTES)
        return zf.read(info)
    path = root / rel
    if not path.is_file():
        raise DatasetError(f"input file not found: {path}")
    return path.read_bytes()


def _parse_weather(raw: bytes, rel: str) -> list[WeatherWeek]:
    try:
        doc: Any = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise DatasetError(f"invalid JSON in {rel}: {exc}") from exc
    if not isinstance(doc, dict) or not isinstance(doc.get("weeks"), list):
        raise DatasetError(f"{rel}: expected an object with a 'weeks' list")
    weeks: list[WeatherWeek] = []
    for entry in doc["weeks"]:
        try:
            hourly = entry["hourly"]
            weeks.append(
                WeatherWeek(
                    site=str(entry["site"]),
                    start=str(entry["start"]),
                    url=str(entry.get("url", "")),
                    temp_c=tuple(float(v) for v in hourly["temperature_2m"]),
                    wind_kmh=tuple(float(v) for v in hourly["wind_speed_100m"]),
                    ghi_w_m2=tuple(float(v) for v in hourly["shortwave_radiation"]),
                )
            )
        except (KeyError, TypeError, ValueError) as exc:
            raise DatasetError(f"{rel}: malformed weather week: {exc}") from exc
    return weeks


def _parse_provenance(raw: bytes) -> dict[int, GpuSession]:
    try:
        doc: Any = json.loads(raw.decode("utf-8"))
        entries = doc["sessions"]
    except (UnicodeDecodeError, json.JSONDecodeError, KeyError, TypeError) as exc:
        raise DatasetError(f"invalid GPU provenance JSON: {exc}") from exc
    out: dict[int, GpuSession] = {}
    for row in entries:
        try:
            sess = int(row["session"])
            p95 = float(row["session_gpu_power_p95_w"])
        except (KeyError, TypeError, ValueError) as exc:
            raise DatasetError(f"malformed GPU provenance row: {exc}") from exc
        if p95 <= 0.0 or not math.isfinite(p95):
            raise DatasetError(f"GPU session {sess}: p95 power must be positive")
        out[sess] = GpuSession(
            session=sess,
            gpu=str(row.get("gpu", "")),
            workload=str(row.get("workload", "")),
            p95_w=p95,
        )
    if not out:
        raise DatasetError("GPU provenance lists no sessions")
    return out


def _parse_gpu_csv(
    raw: bytes, sessions: dict[int, GpuSession]
) -> dict[int, dict[int, tuple[float, ...]]]:
    text = raw.decode("utf-8")
    reader = csv.DictReader(io.StringIO(text))
    required = {"session", "window_start_s", "gpu_power_w"}
    if reader.fieldnames is None or not required.issubset(reader.fieldnames):
        raise DatasetError(f"{GPU_CSV}: missing columns {sorted(required)}")
    buckets: dict[int, dict[int, list[float]]] = {}
    for line_no, row in enumerate(reader, start=2):
        try:
            sess = int(row["session"])
            w_start = int(row["window_start_s"])
            power = float(row["gpu_power_w"])
        except (TypeError, ValueError) as exc:
            raise DatasetError(f"{GPU_CSV}:{line_no}: bad numeric field") from exc
        if sess not in sessions:
            raise DatasetError(f"{GPU_CSV}:{line_no}: session {sess} not in provenance")
        if not math.isfinite(power) or power < 0.0:
            raise DatasetError(f"{GPU_CSV}:{line_no}: invalid gpu_power_w {power}")
        buckets.setdefault(sess, {}).setdefault(w_start, []).append(power)
    return {s: {w: tuple(v) for w, v in by_w.items()} for s, by_w in buckets.items()}


def read_dataset(path: Path | str) -> DcFreqData:
    """Load ERA5 weeks and GPU telemetry from the DataPort zip or a directory."""
    root = Path(path)
    with ExitStack() as stack:
        zf: zipfile.ZipFile | None = None
        if root.is_file():
            if not zipfile.is_zipfile(root):
                raise DatasetError(f"not a directory or zip archive: {root}")
            zf = stack.enter_context(zipfile.ZipFile(root))
            source_name = root.name
        elif root.is_dir():
            source_name = root.name
        else:
            raise DatasetError(f"input path does not exist: {root}")

        weeks = _parse_weather(_read_member(root, zf, WEATHER_2025), WEATHER_2025)
        try:
            weeks.extend(
                _parse_weather(_read_member(root, zf, WEATHER_2026), WEATHER_2026)
            )
        except DatasetError as exc:
            if "not found" not in str(exc):
                raise
        sessions = _parse_provenance(_read_member(root, zf, GPU_PROVENANCE))
        windows = _parse_gpu_csv(_read_member(root, zf, GPU_CSV), sessions)
    if not weeks:
        raise DatasetError("archive contains no ERA5 weather weeks")
    return DcFreqData(
        weeks=tuple(weeks),
        gpu_sessions=tuple(sessions[k] for k in sorted(sessions)),
        gpu_windows=windows,
        source_name=source_name,
    )
