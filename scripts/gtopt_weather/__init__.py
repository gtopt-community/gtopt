# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared weather-scenario layer for transmission and distribution studies.

One manifest (:mod:`gtopt_weather._manifest`) fixes the weather years,
their mapping to hydrology years, the scenario probabilities, the
warming pathway, the sources and the bias-correction version.  Every
level (transmission ``GeneratorProfile`` / demand temperature, VAD
rooftop PV / PMGD / temperature-driven demand / derated ratings) is
built from that manifest, on the same weather hours at every location,
so the spatial and cross-variable correlation of a weather year is kept
by construction.  See ``docs/scripts/gtopt_weather.md``.
"""

__version__ = "0.1.0"
