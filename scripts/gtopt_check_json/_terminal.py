# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Alias of :mod:`gtopt_shared.checks.terminal` (the module moved there).

``gtopt_check_json._terminal`` IS the shared module (``sys.modules``
alias), so existing imports keep working and a monkeypatch of
``gtopt_check_json._terminal.console`` reaches every helper.
"""

import sys

from gtopt_shared.checks import terminal as _impl
from gtopt_shared.checks.terminal import (  # noqa: F401  # pylint: disable=unused-import
    CleanFormatter,
    JustifyMethod,
    console,
    fmt_num,
    get_console,
    init,
    print_connectivity_table,
    print_finding,
    print_kv_table,
    print_section,
    print_status,
    print_summary,
    print_table,
    render_kv_table,
    table_width,
)

sys.modules[__name__] = _impl
