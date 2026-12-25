# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``ameba2gtopt`` -- convert an AMEBA (SPEC) expansion case to gtopt.

AMEBA is the generation and transmission expansion model of SPEC
(Chile).  Its input package is a set of CSV tables, one per element class
(``<case>_Busbar.csv``, ``<case>_ThermalGenerator.csv``, ...), plus time
series (``<case>_demand.csv`` or ``.zip``, ...) and a ``Time_config``
archive with the stages, blocks and scenario tuples.

The first target is the Chilean 2020-2060 case of IEEE DataPort
10.21227/32pz-5z38 (PELP scenario "Rumbo a la Carbono Neutralidad").
See ``docs/scripts/ameba2gtopt.md`` for the element mapping and the
features gtopt does not model.
"""

from ameba2gtopt.convert import ConvertOptions, convert
from ameba2gtopt.reader import AmebaPackage, clean_name, read_package
from ameba2gtopt.timegrid import TimeGrid, build_time_grid

__all__ = [
    "AmebaPackage",
    "ConvertOptions",
    "TimeGrid",
    "build_time_grid",
    "clean_name",
    "convert",
    "read_package",
]
