# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Brazilian hydro test systems of IEEE DataPort 10.21227/8pp1-dq41 to gtopt.

The dataset "Hydro Plant Data" (K. Almeida, UFSC, CC BY 4.0) holds five
partitions of the Brazilian hydro system (SSE2, SSP4, SUL7, SSE15, SSE23)
and their monthly natural inflow histories (ONS).  They are the test
systems of F. Cicconet and K. C. Almeida, "Moment-SOS relaxation of the
medium term hydrothermal dispatch problem", IJEPES 104 (2019) 124-133,
doi:10.1016/j.ijepes.2018.06.004.

:mod:`almeida2gtopt.reader` parses the MATLAB-style text files and
:mod:`almeida2gtopt.convert` builds a monthly, 12-stage stochastic
hydrothermal gtopt planning (one scene per historical hydrological year,
SDDP apertures).  See ``docs/scripts/almeida2gtopt.md``.
"""

from __future__ import annotations

__version__ = "0.1.0"

#: Citation of the source dataset (CC BY 4.0).
DATASET_DOI = "10.21227/8pp1-dq41"
#: Citation of the paper the systems come from.
PAPER_DOI = "10.1016/j.ijepes.2018.06.004"
