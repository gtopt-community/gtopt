# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read an AMEBA input package (element tables, time series, time config).

An AMEBA package is a directory with

* element tables ``<case>_<Class>.csv`` (``Busbar``, ``Branch``,
  ``ThermalGenerator``, ``HydroGenerator``, ``PvGenerator``,
  ``WindGenerator``, ``CSPGenerator``, ``ESS``, ``Load``, ``Fuel``,
  ``Dam``, ``HydroConnection``, ``HydroGroup``, ``HydroNode``,
  ``Inflow``, ``Irrigation``, ``LoadProjection``, ``System``,
  ``ControlArea``), elements referenced by name;
* time series ``<case>_<param>.csv`` or ``<case>_<param>.zip`` (a zip
  holding one CSV) in one of three layouts: long ``name,time,value``,
  long with scenario ``name,time,scenario,value``, or wide
  ``time[,scenario],<element>...``;
* ``<case>_Time_config.zip`` with ``<case>_blocksTable.csv``,
  ``<case>_scenario_tuples.csv`` and nested ``stages.zip`` /
  ``paths.zip``.

Times are ``YYYY-MM-DD-HH:MM``.  A series value holds from its time until
the next entry of the same element (step function).

Element names may carry U+FFFD replacement characters (a Latin-1 table
decoded as UTF-8 upstream).  :func:`clean_name` drops them, which gives
the names AMEBA itself used in the published run (its
``*_Generator_ARREGLADO`` table and every output table).  A file that is
not UTF-8 is read as Windows-1252 / Latin-1 (``José`` stays ``José``),
and two distinct names that clean to the same one are an error.
"""

from __future__ import annotations

import io
import logging
import zipfile
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np
import pandas as pd

from gtopt_shared.safe_archive import check_zip

logger = logging.getLogger("ameba2gtopt")

#: AMEBA timestamp format.
TIME_FORMAT = "%Y-%m-%d-%H:%M"
#: Boolean spellings of the AMEBA tables.
_TRUE = ["true", "True", "TRUE"]
_FALSE = ["false", "False", "FALSE"]
#: Columns of element tables that hold element names (foreign keys).
NAME_COLUMNS = (
    "name",
    "busbar",
    "busbari",
    "busbarf",
    "fuel_name",
    "zone",
    "hydro_group_name",
    "ini",
    "end",
    "projection_type",
    "control_areas",
)


def clean_name(name: object) -> str:
    """Element name without U+FFFD replacement characters and padding."""
    return str(name).replace("�", "").strip()


def parse_times(values: pd.Series | list[str]) -> np.ndarray:
    """Parse AMEBA ``YYYY-MM-DD-HH:MM`` timestamps to ``datetime64[s]``.

    AMEBA's open end is ``3000-01-01-00:00``, beyond pandas' nanosecond
    range, hence numpy seconds.
    """
    text = [str(v).strip() for v in values]
    iso = [f"{t[:10]}T{t[11:16]}" if len(t) >= 16 else t[:10] for t in text]
    try:
        return np.array(iso, dtype="datetime64[s]")
    except ValueError as exc:
        raise ValueError(f"bad AMEBA timestamp in {text[:3]}...: {exc}") from exc


def _decode(data: bytes, what: str) -> str:
    """UTF-8 (with or without BOM), else Windows-1252, else Latin-1.

    ``errors="replace"`` used to turn every Latin-1 accent into U+FFFD,
    which :func:`clean_name` then dropped (``José`` -> ``Jos``)."""
    try:
        return data.decode("utf-8-sig")
    except UnicodeDecodeError:
        pass
    for codec in ("cp1252", "latin-1"):
        try:
            text = data.decode(codec)
        except UnicodeDecodeError:
            continue
        logger.info("%s: not UTF-8, read as %s", what, codec)
        return text
    raise AssertionError("latin-1 decodes every byte")  # pragma: no cover


def _clean_names(values: object, what: str) -> dict[object, str]:
    """``{raw: clean_name(raw)}``; two raw names cleaning to one is an
    error (``Jos\ufffd`` and ``Jos`` would silently merge two elements)."""
    out: dict[object, str] = {}
    seen: dict[str, object] = {}
    for raw in values:  # type: ignore[attr-defined]
        if pd.isna(raw):
            continue
        clean = clean_name(raw)
        other = seen.setdefault(clean, raw)
        if other != raw:
            raise ValueError(
                f"{what}: names {other!r} and {raw!r} are both {clean!r} "
                "once replacement characters are dropped"
            )
        out[raw] = clean
    return out


def _read_csv_bytes(data: bytes, what: str) -> pd.DataFrame:
    text = _decode(data, what)
    first = text.split("\n", 1)[0]
    sep = ";" if first.count(";") > first.count(",") else ","
    try:
        return pd.read_csv(
            io.StringIO(text),
            sep=sep,
            true_values=_TRUE,
            false_values=_FALSE,
            keep_default_na=False,
            na_values=[""],
        )
    except (pd.errors.ParserError, ValueError) as exc:
        raise ValueError(f"{what}: cannot parse CSV: {exc}") from exc


def _zip_members(data: bytes, what: str) -> dict[str, bytes]:
    """Members of a zip (nested ``.zip`` members flattened), by base name."""
    out: dict[str, bytes] = {}
    try:
        with zipfile.ZipFile(io.BytesIO(data)) as zf:
            check_zip(zf)
            for info in zf.infolist():
                if info.is_dir():
                    continue
                base = Path(info.filename).name
                payload = zf.read(info)
                if base.lower().endswith(".zip"):
                    out.update(_zip_members(payload, f"{what}/{base}"))
                else:
                    out[base] = payload
    except (zipfile.BadZipFile, zipfile.LargeZipFile, EOFError) as exc:
        raise ValueError(f"{what}: not a readable zip archive: {exc}") from exc
    return out


def read_csv_file(path: str | Path) -> pd.DataFrame:
    """A CSV file, or the first CSV member of a ``.zip``."""
    path = Path(path)
    data = path.read_bytes()
    if path.suffix.lower() == ".zip":
        members = _zip_members(data, str(path))
        csvs = sorted(k for k in members if k.lower().endswith(".csv"))
        if not csvs:
            raise ValueError(f"{path}: no CSV member")
        return _read_csv_bytes(members[csvs[0]], f"{path}/{csvs[0]}")
    return _read_csv_bytes(data, str(path))


@dataclass
class Series:
    """A step-function time series per element, in the long layout."""

    param: str
    frame: pd.DataFrame  # columns: name, time, value
    cyclic: bool = False
    _cache: dict[str, tuple[np.ndarray, np.ndarray]] = field(
        default_factory=dict, repr=False
    )

    def _index(self) -> dict[str, tuple[np.ndarray, np.ndarray]]:
        if not self._cache:
            frame = self.frame.sort_values(["name", "time"], kind="stable")
            for name, sub in frame.groupby("name", sort=False):
                self._cache[str(name)] = (
                    sub["time"].to_numpy().astype("datetime64[m]"),
                    sub["value"].to_numpy(dtype=float),
                )
        return self._cache

    @property
    def names(self) -> list[str]:
        """Element names of the series."""
        return sorted(self._index())

    def __contains__(self, name: object) -> bool:
        return name in self._index()

    def _arrays(self, name: str) -> tuple[np.ndarray, np.ndarray]:
        try:
            return self._index()[name]
        except KeyError:
            raise KeyError(f"{self.param}: no series for {name!r}") from None

    def at(
        self,
        name: str,
        stamps: np.ndarray,
        default: float | None = None,
    ) -> np.ndarray:
        """Values of *name* at *stamps* (``datetime64``), step-held.

        Before the first entry the result is *default* (when given), else
        the first value.  A cyclic series whose entries all lie in one
        year is a yearly pattern: *stamps* are moved to that year first.
        """
        times, values = self._arrays(name)
        stamps = np.asarray(stamps, dtype="datetime64[m]")
        if self.cyclic:
            years = times.astype("datetime64[Y]")
            if (years == years[0]).all():
                stamps = _move_to_year(stamps, int(str(years[0])))
        idx = np.searchsorted(times, stamps, side="right") - 1
        out = values[np.clip(idx, 0, None)].astype(float)
        if default is not None:
            out = np.where(idx < 0, default, out)
        return out


def _move_to_year(stamps: np.ndarray, year: int) -> np.ndarray:
    """*stamps* moved to *year*, keeping month, day and time of day."""
    months = stamps.astype("datetime64[M]")
    month_of_year = months - stamps.astype("datetime64[Y]").astype("datetime64[M]")
    within = stamps - months.astype("datetime64[m]")
    base = np.datetime64(f"{year:04d}-01", "M")
    return (base + month_of_year).astype("datetime64[m]") + within


@dataclass
class TimeConfig:
    """AMEBA stages, block durations and the scenario tuple table."""

    stages: pd.DataFrame  # s_id, start (datetime), end, num_blocks
    blocks: pd.DataFrame  # stage, block, duration (hours)
    tuples: pd.DataFrame  # name, iid, <param> -> scenario name


@dataclass
class AmebaPackage:
    """An AMEBA input package on disk."""

    root: Path
    prefix: str
    _tables: dict[str, pd.DataFrame] = field(default_factory=dict, repr=False)

    def path(self, stem: str) -> Path:
        """Path of ``<prefix>_<stem>``."""
        return self.root / f"{self.prefix}_{stem}"

    def has_table(self, cls: str) -> bool:
        """Whether the element table of *cls* exists."""
        return self.path(f"{cls}.csv").is_file()

    def table(self, cls: str) -> pd.DataFrame:
        """The element table of *cls*, names cleaned (empty if absent)."""
        if cls not in self._tables:
            path = self.path(f"{cls}.csv")
            if not path.is_file():
                self._tables[cls] = pd.DataFrame(columns=["name"])
            else:
                frame = _read_csv_bytes(path.read_bytes(), str(path))
                if "name" in frame.columns:
                    _clean_names(frame["name"].unique(), f"{path}: name")
                for col in NAME_COLUMNS:
                    if col in frame.columns:
                        frame[col] = frame[col].map(
                            lambda v: v if pd.isna(v) else clean_name(v)
                        )
                self._tables[cls] = frame
        return self._tables[cls]

    def raw_series(self, param: str) -> pd.DataFrame | None:
        """The CSV of a time series (``.csv`` first, then ``.zip``)."""
        csv_path = self.path(f"{param}.csv")
        if csv_path.is_file():
            return _read_csv_bytes(csv_path.read_bytes(), str(csv_path))
        zip_path = self.path(f"{param}.zip")
        if zip_path.is_file():
            members = _zip_members(zip_path.read_bytes(), str(zip_path))
            csvs = {k: v for k, v in members.items() if k.lower().endswith(".csv")}
            if not csvs:
                raise ValueError(f"{zip_path}: no CSV member")
            name = f"{param}.csv" if f"{param}.csv" in csvs else sorted(csvs)[0]
            return _read_csv_bytes(csvs[name], f"{zip_path}/{name}")
        return None

    def series(
        self, param: str, scenario: str | None = None, *, cyclic: bool = False
    ) -> Series | None:
        """A time series in the long layout, filtered to *scenario*."""
        raw = self.raw_series(param)
        if raw is None:
            return None
        frame = to_long(raw, param, scenario)
        return Series(param=param, frame=frame, cyclic=cyclic)

    def time_config(self) -> TimeConfig:
        """Stages, block durations and scenario tuples of the case."""
        zip_path = self.path("Time_config.zip")
        if not zip_path.is_file():
            raise FileNotFoundError(f"{zip_path} not found")
        members = _zip_members(zip_path.read_bytes(), str(zip_path))

        def pick(suffix: str) -> pd.DataFrame:
            for name, data in members.items():
                if name.endswith(suffix):
                    return _read_csv_bytes(data, f"{zip_path}/{name}")
            raise FileNotFoundError(f"{zip_path}: no member *{suffix}")

        stages = pick("stages.csv")
        if stages.empty:
            raise ValueError(f"{zip_path}: stages.csv has no stage")
        stages = pd.DataFrame(
            {
                "s_id": stages["s_id"].astype(int),
                "start": parse_times(stages["start_time"]),
                "end": parse_times(stages["end_time"]),
                "num_blocks": stages["num_blocks"].astype(int),
            }
        )
        blocks = pick("blocksTable.csv")
        blocks.columns = ["stage", "block", "duration"]
        tuples = pick("scenario_tuples.csv")
        return TimeConfig(stages=stages, blocks=blocks, tuples=tuples)


def to_long(raw: pd.DataFrame, param: str, scenario: str | None) -> pd.DataFrame:
    """Normalise a series CSV to ``name, time, value``."""
    cols = list(raw.columns)
    if "scenario" in cols:
        found = sorted(str(s) for s in raw["scenario"].unique())
        if scenario is None:
            if len(found) > 1:
                raise ValueError(
                    f"{param}: several scenarios {found}; choose one "
                    "(scenario tuple or --series-scenario)"
                )
            scenario = found[0]
        if scenario not in found:
            raise ValueError(f"{param}: scenario {scenario!r} not in {found}")
        raw = raw[raw["scenario"].astype(str) == scenario]
    if "name" in cols and "value" in cols:
        frame = raw[["name", "time", "value"]].copy()
        names = _clean_names(frame["name"].unique(), param)
        frame["name"] = frame["name"].map(names)
    else:
        value_cols = [c for c in cols if c not in ("time", "scenario")]
        wide = raw[["time", *value_cols]].rename(
            columns=_clean_names(value_cols, param)
        )
        frame = wide.melt(id_vars=["time"], var_name="name", value_name="value")
    stamps = {t: parse_times([t])[0] for t in frame["time"].unique()}
    frame["time"] = frame["time"].map(stamps).astype("datetime64[s]")
    # AMEBA samples series on the hour: an entry off the hour is ignored.
    # The published run's yearly PV / wind build caps hold their 2020
    # value through 2025 (wind built exactly 1108 MW in 2025) although the
    # package lists 2021..2025 values stamped 00:01..00:05.
    off = frame["time"].dt.minute != 0
    if off.any():
        logger.warning(
            "%s: %d entries off the hour ignored (AMEBA samples on the hour)",
            param,
            int(off.sum()),
        )
        frame = frame[~off]
    frame["value"] = pd.to_numeric(frame["value"], errors="raise").astype(float)
    bad = ~np.isfinite(frame["value"].to_numpy())
    if bad.any():
        row = frame[bad].iloc[0]
        raise ValueError(
            f"{param}: {int(bad.sum())} empty or non-finite value(s), first "
            f"{row['name']!r} at {row['time']} = {row['value']}"
        )
    return frame.reset_index(drop=True)


def find_prefix(root: Path) -> str:
    """The case prefix of the package in *root* (from ``*_System.csv``)."""
    hits = sorted(root.glob("*_System.csv"))
    if not hits:
        raise FileNotFoundError(f"{root}: no <case>_System.csv (not an AMEBA package)")
    if len(hits) > 1:
        names = [h.name for h in hits]
        raise ValueError(f"{root}: several cases {names}; pass --prefix")
    return hits[0].name[: -len("_System.csv")]


def read_package(root: str | Path, prefix: str | None = None) -> AmebaPackage:
    """Open the AMEBA package in *root*."""
    path = Path(root)
    if not path.is_dir():
        raise FileNotFoundError(f"{path}: not a directory")
    return AmebaPackage(root=path, prefix=prefix or find_prefix(path))
