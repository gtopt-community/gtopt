# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The ``gtopt-mcp`` command line."""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any

import pytest

from gtopt_mcp import main as cli

pytest.importorskip("mcp")


def test_requires_root(capsys) -> None:
    assert cli.main([]) == 2
    assert "--root" in capsys.readouterr().err


def test_bad_root(tmp_path: Path, capsys) -> None:
    assert cli.main(["--root", str(tmp_path / "missing")]) == 2
    assert "does not exist" in capsys.readouterr().err


def test_list_tools(tmp_path: Path, capsys) -> None:
    assert cli.main(["--root", str(tmp_path), "--list-tools"]) == 0
    tools = {t["name"]: t for t in json.loads(capsys.readouterr().out)}
    assert tools["validate_case"]["read_only"] is True
    assert tools["run_case"]["read_only"] is False
    assert tools["fetch_examples"]["open_world"] is True


def test_make_tools_options(tmp_path: Path) -> None:
    extra = tmp_path / "ex"
    extra.mkdir()
    args = cli.build_parser().parse_args(
        [
            "--root",
            str(tmp_path),
            "--examples",
            str(extra),
            "--no-bundled-examples",
            "--allow-run",
            "--allow-network",
            "--max-jobs",
            "2",
            "--gtopt-bin",
            "/x/gtopt",
            "--docs-dir",
            str(tmp_path),
            "--max-read-mb",
            "5",
            "--max-json-mb",
            "1",
        ]
    )
    tools, res = cli.make_tools(args)
    pol = tools.policy
    assert pol.example_roots == (extra.resolve(),)
    assert pol.allow_run and pol.allow_network and pol.max_jobs == 2
    assert pol.max_tree_bytes == 5 * 1024 * 1024 and pol.max_json_bytes == 1024 * 1024
    assert tools.gtopt_bin == "/x/gtopt" and res.docs_dir == tmp_path
    bundled = cli.make_tools(cli.build_parser().parse_args(["--root", str(tmp_path)]))
    assert bundled[0].policy.example_roots  # the checkout's cases/


def test_stdio_and_http(tmp_path: Path, monkeypatch, capsys) -> None:
    calls: dict[str, Any] = {}
    from mcp.server.mcpserver import MCPServer

    monkeypatch.setattr(MCPServer, "run", lambda self, t: calls.setdefault("run", t))
    assert cli.main(["--root", str(tmp_path)]) == 0
    assert calls["run"] == "stdio"

    monkeypatch.delenv("GTOPT_MCP_TOKEN", raising=False)
    assert cli.main(["--root", str(tmp_path), "--http"]) == 2
    assert "bearer token" in capsys.readouterr().err

    monkeypatch.setattr(
        "gtopt_mcp.server.run_http",
        lambda server, port, token: calls.update(http=(port, token)),
    )
    monkeypatch.setenv("MY_TOKEN", "x" * 20)
    rc = cli.main(
        ["--root", str(tmp_path), "--http", "--port", "9000", "--token-env", "MY_TOKEN"]
    )
    assert rc == 0 and calls["http"] == (9000, "x" * 20)


def test_missing_sdk(tmp_path: Path, monkeypatch, capsys) -> None:
    monkeypatch.setitem(sys.modules, "gtopt_mcp.server", None)
    assert cli.main(["--root", str(tmp_path)]) == 2
    assert "gtopt-scripts[mcp]" in capsys.readouterr().err


def test_version(capsys) -> None:
    with pytest.raises(SystemExit) as exc:
        cli.main(["--version"])
    assert exc.value.code == 0
    assert "gtopt-mcp" in capsys.readouterr().out


def test_python_m_entry(monkeypatch, capsys) -> None:
    import runpy

    monkeypatch.setattr(sys, "argv", ["gtopt_mcp", "--version"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_mcp", run_name="__main__")
    assert exc.value.code == 0
