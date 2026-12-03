# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read-only MCP resources: the case schema and the reference docs."""

from __future__ import annotations

import json
from dataclasses import dataclass
from pathlib import Path

from gtopt_mcp._policy import Policy

#: Where the docs live when this install has no ``docs/`` directory.
PUBLIC_DOCS = "https://github.com/gtopt-community/gtopt/blob/master/docs"

#: ``uri -> (docs-relative path, title, description)``.
DOCS: dict[str, tuple[str, str, str]] = {
    "gtopt://docs/planning-options": (
        "planning-options.md",
        "gtopt planning options",
        "Every option of the case JSON (options / model_options / "
        "sddp_options / ...) with defaults and meaning.",
    ),
    "gtopt://docs/formulation": (
        "formulation/mathematical-formulation.md",
        "gtopt mathematical formulation",
        "The LP/MIP model gtopt builds: variables, constraints, objective.",
    ),
    "gtopt://docs/mcp": (
        "mcp.md",
        "gtopt MCP server",
        "This server: tools, security model and registration.",
    ),
}


@dataclass
class Resources:
    """Serves the documents with the server's size cap."""

    policy: Policy
    docs_dir: Path | None
    gtopt_bin: str | None = None

    def doc(self, uri: str) -> str:
        """The Markdown of a ``gtopt://docs/...`` resource."""
        relpath, title, _ = DOCS[uri]
        if self.docs_dir is not None:
            path = self.docs_dir / relpath
            if path.is_file():
                return self.policy.read_text(path)
        return (
            f"# {title}\n\nThis install has no local copy of the docs. "
            f"Read it at {PUBLIC_DOCS}/{relpath}\n"
        )

    def case_schema(self) -> str:
        """JSON schema of the case file (``gtopt --json-schema``) or the snapshot."""
        from gtopt_shared.json_contracts import (  # noqa: PLC0415
            gtopt_json_schema,
            load_snapshot,
        )

        schema = gtopt_json_schema(self.gtopt_bin) if self.gtopt_bin else None
        if schema is None:
            schema = gtopt_json_schema()
        if schema is not None:
            return json.dumps(schema)
        return json.dumps(
            {
                "note": "`gtopt --json-schema` is not available (no gtopt "
                "binary, or an older one): this is the JSON-contract snapshot "
                "bundled with the Python tools (field names per element type), "
                "not the full JSON schema",
                "contracts": load_snapshot(),
            }
        )

    @staticmethod
    def contracts() -> str:
        """The bundled JSON-contract snapshot (fields of every element type)."""
        from gtopt_shared.json_contracts import load_snapshot  # noqa: PLC0415

        return json.dumps(load_snapshot())
