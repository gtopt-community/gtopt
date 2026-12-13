# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``osemosys2gtopt`` -- convert an OSeMOSYS model (GNU MathProg data) to gtopt.

The first target is the OSeMOSYS UTOPIA test model (Apache-2.0,
https://github.com/OSeMOSYS/OSeMOSYS_GNU_MathProg): the literature
validation case of gtopt's multi-carrier long-term expansion.  See
``docs/design/osemosys-mapping.md`` for the element-by-element mapping.
"""

from osemosys2gtopt._convert import ConvertOptions, convert
from osemosys2gtopt._reader import OsemosysData, parse_data, read_data

__all__ = ["ConvertOptions", "OsemosysData", "convert", "parse_data", "read_data"]
