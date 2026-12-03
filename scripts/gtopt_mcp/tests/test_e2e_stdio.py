# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Protocol end to end: ``gtopt-mcp`` as a stdio subprocess, driven by the
official MCP client (initialize, tools/list, tools/call, resources/read)."""

from __future__ import annotations

import asyncio
import os
import sys
from pathlib import Path

import pytest

pytest.importorskip("mcp")

from mcp import Client  # noqa: E402
from mcp.client.stdio import StdioServerParameters  # noqa: E402

from .conftest import CASES  # noqa: E402

SCRIPTS = Path(__file__).resolve().parents[2]


def _params(ws: Path, *extra: str) -> StdioServerParameters:
    env = {
        "PYTHONPATH": os.pathsep.join(
            p for p in (str(SCRIPTS), os.environ.get("PYTHONPATH", "")) if p
        ),
        "PATH": os.environ.get("PATH", ""),
    }
    # The server must import the same packages as this interpreter: keep
    # the variables that locate a per-user site-packages (``pip --user`` /
    # ``uv --prefix ~/.local`` installs), else the SDK looks missing.
    for name in ("HOME", "PYTHONUSERBASE", "VIRTUAL_ENV"):
        if name in os.environ:
            env[name] = os.environ[name]
    return StdioServerParameters(
        command=sys.executable,
        args=["-m", "gtopt_mcp", "--root", str(ws), *extra],
        env=env,
        cwd=str(ws),
    )


def test_stdio_handshake_validate_and_summarize(ws: Path) -> None:
    async def go():
        async with Client(_params(ws), read_timeout_seconds=120) as client:
            listed = await client.list_tools()
            validate = await client.call_tool(
                "validate_case", {"path": str(CASES / "ieee_4b_ori")}
            )
            summary = await client.call_tool(
                "summarize_results",
                {"output_dir": str(CASES / "ieee_4b_ori" / "output")},
            )
            refused = await client.call_tool(
                "derive_case", {"base": str(CASES / "ieee_4b_ori"), "dest": "x"}
            )
            doc = await client.read_resource("gtopt://docs/planning-options")
            return listed, validate, summary, refused, doc

    listed, validate, summary, refused, doc = asyncio.run(go())
    names = {t.name for t in listed.tools}
    assert {"validate_case", "summarize_results", "run_case"} <= names
    assert not validate.is_error and validate.structured_content["ok"]
    assert validate.structured_content["engine"]["ran"] is False  # read-only
    kpi = summary.structured_content["kpi"]
    assert kpi["obj_value"] == pytest.approx(5000.0)
    assert kpi["total_load"] == pytest.approx(250.0)
    assert refused.is_error and "--allow-run" in refused.content[0].text
    assert "Planning Options" in doc.contents[0].text
    assert not (ws / "x").exists()
