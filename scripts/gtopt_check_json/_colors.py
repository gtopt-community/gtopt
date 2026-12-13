# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Alias of :mod:`gtopt_shared.checks.colors` (the module moved there).

``gtopt_check_json._colors`` IS the shared module (``sys.modules``
alias), so ``col.USE_COLOR = False`` set by the CLI reaches ``c()``.
"""

import sys

from gtopt_shared.checks import colors as _impl
from gtopt_shared.checks.colors import (  # noqa: F401  # pylint: disable=unused-import
    BOLD,
    CYAN,
    GREEN,
    RED,
    RESET,
    USE_COLOR,
    YELLOW,
    c,
    header,
)

sys.modules[__name__] = _impl
