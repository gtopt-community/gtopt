# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""leap2gtopt -- LEAP energy models to gtopt multi-carrier balance cases.

Reads LEAP data tables and results exports (Excel/CSV; the ``.leap`` area
itself is an encrypted NexusDB archive that only LEAP opens, see
``docs/scripts/leap2gtopt.md``), projects the final-energy demand D0 per
sector x fuel x year with LEAP's own accounting, and writes a gtopt
planning (one stage per year, LEAP time slices as blocks) plus a
national-balance report for the comparison with LEAP and the BNE.
"""

__version__ = "0.1.0"
