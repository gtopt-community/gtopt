# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Where the raw weather downloads live.

Raw source files are kept in a permanent data directory, one sub-directory
per source, each with a ``SOURCES.txt`` (URL, retrieval date, terms):

* ``explorador_solar/`` -- Explorador Solar hourly CSVs (DHC_E);
* ``open_meteo/``       -- Open-Meteo archive (ERA5) JSON replies;
* ``arclim/``           -- reserved for ARClim (Atlas de Riesgos
  Climáticos, Chile) climate-change deltas.

Root: ``$GTOPT_WEATHER_DIR``; else ``~/data/fuentes/clima`` when that
directory exists; else ``~/.cache/gtopt/weather``.  Nothing here is ever
committed: the files are fetched by script, cited and not redistributed.
"""

from __future__ import annotations

import os
from collections.abc import Callable, Mapping
from datetime import date
from pathlib import Path

from dlr2gtopt._towers import HttpGet, PoliteCache

ENV_VAR = "GTOPT_WEATHER_DIR"
DATA_DIR = Path("data") / "fuentes" / "clima"
FALLBACK_DIR = Path(".cache") / "gtopt" / "weather"
KEY_ROUTES = {"wxsrc_om/": "open_meteo/"}
"""Cache-key prefix (``gtopt_shared.weather_source``) -> source sub-directory."""

SOURCE_NOTES: dict[str, str] = {
    "explorador_solar": (
        "Explorador Solar, Ministerio de Energia de Chile / DGF Universidad de "
        "Chile (with GIZ). URL: https://solar.minenergia.cl (python-router "
        "DHC_E hourly 2004-2016, then /temp/<file>).\n"
        "Terms: public open-access, open-use tool of the Ministerio de "
        "Energia (no licence text). Cite the tool and Molina, Falvey & "
        "Rondanelli (2017), Sci. Rep. 7:14823, doi:10.1038/s41598-017-13761-x. "
        "Each hourly download carries the user's download-profile "
        "declaration. Raw series are fetched by script, not committed; "
        "derived data are withdrawn if the owner asks.\n"
    ),
    "open_meteo": (
        "Open-Meteo historical weather API (ERA5 / ERA5-Land / ECMWF IFS). "
        "URL: https://archive-api.open-meteo.com/v1/archive "
        "(docs https://open-meteo.com/en/docs/historical-weather-api).\n"
        "Terms: data CC BY 4.0 ('Weather data by Open-Meteo.com'); ERA5 "
        "contains modified Copernicus Climate Change Service information. "
        "The free API is for NON-COMMERCIAL use only "
        "(https://open-meteo.com/en/terms); commercial use needs an API "
        "subscription or an own server. Cite Zippenfenig (2023), "
        "doi:10.5281/zenodo.7970649, and ERA5: Hersbach et al. (2020), "
        "Q. J. R. Meteorol. Soc. 146:1999-2049, doi:10.1002/qj.3803. "
        "Derived data are withdrawn if the owner asks.\n"
    ),
    "arclim": (
        "ARClim, Atlas de Riesgos Climaticos para Chile (Ministerio del Medio "
        "Ambiente). URL: https://arclim.mma.gob.cl\n"
        "Terms: check the site before use; nothing downloaded yet.\n"
    ),
}


def weather_root(
    env: Mapping[str, str] | None = None, home: Path | None = None
) -> Path:
    """The raw-download root (see the module text)."""
    e = os.environ if env is None else env
    if e.get(ENV_VAR):
        return Path(e[ENV_VAR]).expanduser()
    h = home or Path.home()
    data = h / DATA_DIR
    return data if data.is_dir() else h / FALLBACK_DIR


def route(key: str) -> str:
    """The key under its source sub-directory."""
    for prefix, sub in KEY_ROUTES.items():
        if key.startswith(prefix):
            return sub + key[len(prefix) :]
    return key


def write_sources(root: Path, sub: str, today: str | None = None) -> Path:
    """Create ``<root>/<sub>/SOURCES.txt`` (kept when it exists)."""
    path = root / sub / "SOURCES.txt"
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            SOURCE_NOTES[sub]
            + f"First retrieved: {today or date.today().isoformat()}\n",
            encoding="utf-8",
        )
    return path


class WeatherCache(PoliteCache):
    """A :class:`PoliteCache` that files each source in its sub-directory
    and keeps that directory's ``SOURCES.txt``."""

    def __init__(
        self,
        cache_dir: Path,
        get: HttpGet | None = None,
        pause: float = 3.0,
        sleep: Callable[[float], None] | None = None,
        retries: int = 2,
        backoff: float = 30.0,
    ) -> None:
        kw = {} if sleep is None else {"sleep": sleep}
        super().__init__(cache_dir, get, pause, retries=retries, backoff=backoff, **kw)

    def fetch(self, key: str, url: str) -> bytes:
        """Body of ``url`` under the routed key; notes the source."""
        k = route(key)
        sub = k.split("/", 1)[0]
        if sub in SOURCE_NOTES and not (self.cache_dir / k).exists():
            write_sources(self.cache_dir, sub)
        return super().fetch(k, url)
