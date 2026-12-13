# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""ANSI colour helpers of the gtopt check tools (plain escape codes).

``USE_COLOR`` is a module-level flag the CLI sets once before any output
(``gtopt_check_json._colors`` is this module, so setting it there is
setting it here).  Rich-based output lives in
:mod:`gtopt_shared.checks.terminal`.
"""

BOLD = "\033[1m"
RED = "\033[31m"
YELLOW = "\033[33m"
GREEN = "\033[32m"
CYAN = "\033[36m"
RESET = "\033[0m"

# Module-level flag; set once by the CLI before any output is produced.
USE_COLOR: bool = True


def c(code: str, text: str) -> str:
    """Wrap *text* in the ANSI *code* when colour is enabled."""
    return f"{code}{text}{RESET}" if USE_COLOR else text


def header(title: str) -> str:
    """Return a styled section header string."""
    if USE_COLOR:
        line = "━" * (len(title) + 4)
        return (
            f"\n{c(BOLD, f'  {line}')}\n"
            f"{c(BOLD, f'   {title}')}\n"
            f"{c(BOLD, f'  {line}')}"
        )
    line = "=" * (len(title) + 4)
    return f"\n  {line}\n   {title}\n  {line}"
