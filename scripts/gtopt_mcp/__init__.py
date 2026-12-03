# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt MCP server: gtopt's tools for any MCP-capable AI assistant.

A thin Model Context Protocol wrapper over the existing gtopt binary and
Python packages (validation, runs, result summaries, Excel export, unit
economics, case diff / derivation).  Read-only by default; tools that
write files or run gtopt need ``--allow-run``.  See ``docs/mcp.md``.
"""

__version__ = "0.1.0"

__all__ = ["__version__"]
