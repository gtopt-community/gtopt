# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The MCP layer, in process: tool listing, annotations, calls, resources."""

from __future__ import annotations

import asyncio
import json
from pathlib import Path
from typing import Any

import pytest

pytest.importorskip("mcp")

from mcp import Client  # noqa: E402

from gtopt_mcp import server as srv  # noqa: E402
from gtopt_mcp._resources import PUBLIC_DOCS, Resources  # noqa: E402
from gtopt_mcp._tools import repo_docs_dir  # noqa: E402

from .conftest import CASES, copy_case  # noqa: E402

READ_ONLY = {
    "gtopt_info",
    "list_cases",
    "validate_case",
    "job_status",
    "job_log",
    "list_jobs",
    "summarize_results",
    "unit_economics",
    "diff_cases",
}
WRITERS = {"run_case", "cancel_job", "export_excel", "derive_case", "fetch_examples"}


def _server(tools, docs: Path | None = None):
    return srv.build_server(tools, Resources(tools.policy, docs, tools.gtopt_bin))


def _run(coro):
    return asyncio.run(coro)


async def _call(server, name: str, args: dict[str, Any] | None = None):
    async with Client(server) as client:
        return await client.call_tool(name, args or {})


def test_tool_list_and_annotations(make_tools) -> None:
    async def go():
        async with Client(_server(make_tools())) as client:
            return (await client.list_tools()).tools

    tools = {t.name: t for t in _run(go())}
    assert set(tools) == READ_ONLY | WRITERS
    for name in READ_ONLY:
        assert tools[name].annotations.read_only_hint is True, name
    for name in WRITERS:
        assert tools[name].annotations.read_only_hint is False, name
    assert tools["fetch_examples"].annotations.open_world_hint is True
    assert tools["validate_case"].output_schema is not None
    assert "path" in tools["validate_case"].input_schema["properties"]


def test_calls_return_structured_results(make_tools, ws: Path) -> None:
    server = _server(make_tools(allow_run=True))
    res = _run(_call(server, "validate_case", {"path": str(CASES / "ieee_4b_ori")}))
    assert not res.is_error and res.structured_content["ok"]
    res = _run(
        _call(
            server,
            "derive_case",
            {
                "base": str(CASES / "ieee_4b_ori"),
                "dest": "d1",
                "changes": [
                    {"op": "set", "path": "/system/name", "value": "d1"},
                    {"op": "set", "path": "/options/x", "value": None},
                ],
                "validate": False,
            },
        )
    )
    assert not res.is_error, res.content
    planning = json.loads((ws / "d1" / "ieee_4b_ori.json").read_text())
    assert planning["system"]["name"] == "d1" and planning["options"]["x"] is None
    res = _run(_call(server, "gtopt_info"))
    assert res.structured_content["allow_run"] is True
    res = _run(_call(server, "list_cases"))
    assert [c["name"] for c in res.structured_content["cases"]] == ["d1"]
    res = _run(
        _call(server, "diff_cases", {"a": str(CASES / "ieee_4b_ori"), "b": "d1"})
    )
    assert res.structured_content["total_changes"] == 2
    res = _run(
        _call(
            server,
            "summarize_results",
            {"output_dir": str(CASES / "ieee_4b_ori" / "output")},
        )
    )
    assert res.structured_content["kpi"]["obj_value"] == pytest.approx(5000.0)
    res = _run(
        _call(
            server,
            "unit_economics",
            {"output_dir": str(CASES / "exp_gen_4b" / "output"), "unit": "g1"},
        )
    )
    assert res.structured_content["bus"] == "b1"
    res = _run(
        _call(
            server,
            "export_excel",
            {"output_dir": str(CASES / "ieee_4b_ori" / "output"), "out_path": "r.xlsx"},
        )
    )
    assert res.structured_content["bytes"] > 0


def test_job_tools_over_mcp(make_tools, ws: Path) -> None:
    copy_case("ieee_4b_ori", ws / "c")
    tools = make_tools(allow_run=True)
    server = _server(tools)

    async def go():
        async with Client(server) as client:
            started = await client.call_tool("run_case", {"path": "c"})
            job_id = started.structured_content["job_id"]
            assert tools.jobs.get(job_id).done.wait(60)
            status = await client.call_tool("job_status", {"job_id": job_id})
            log = await client.call_tool("job_log", {"job_id": job_id, "tail": 1})
            jobs = await client.call_tool("list_jobs", {})
            cancel = await client.call_tool("cancel_job", {"job_id": job_id})
            return status, log, jobs, cancel

    status, log, jobs, cancel = _run(go())
    assert status.structured_content["state"] == "finished"
    assert log.structured_content["lines"] == ["line 2"]
    assert len(jobs.structured_content["jobs"]) == 1
    assert cancel.structured_content["state"] == "finished"


def test_errors_become_tool_errors(make_tools) -> None:
    server = _server(make_tools())
    res = _run(_call(server, "summarize_results", {"output_dir": "/etc"}))
    assert res.is_error and "not inside any allowed root" in res.content[0].text
    res = _run(_call(server, "run_case", {"path": "x"}))
    assert res.is_error and "--allow-run" in res.content[0].text
    res = _run(_call(server, "fetch_examples", {}))
    assert res.is_error and "--allow-network" in res.content[0].text
    res = _run(_call(server, "job_status", {"job_id": "nope"}))
    assert res.is_error and "unknown job_id" in res.content[0].text
    res = _run(_call(server, "list_cases", {"source": "web"}))
    assert res.is_error  # rejected by the input schema


def test_resources(make_tools, tmp_path: Path, no_gtopt) -> None:
    tools = make_tools(gtopt_bin=None)

    async def read(server, uri):
        async with Client(server) as client:
            listed = await client.list_resources()
            got = await client.read_resource(uri)
            return [str(r.uri) for r in listed.resources], got.contents[0].text

    with_docs = _server(tools, repo_docs_dir())
    uris, text = _run(read(with_docs, "gtopt://docs/planning-options"))
    assert {
        "gtopt://docs/planning-options",
        "gtopt://docs/formulation",
        "gtopt://docs/mcp",
        "gtopt://schema/case",
        "gtopt://schema/json-contracts",
    } <= set(uris)
    assert text.startswith("# ")
    _, formulation = _run(read(with_docs, "gtopt://docs/formulation"))
    assert len(formulation) > 1000
    no_docs = _server(tools, tmp_path)
    _, text = _run(read(no_docs, "gtopt://docs/formulation"))
    assert PUBLIC_DOCS in text
    _, schema = _run(read(no_docs, "gtopt://schema/case"))
    assert "contracts" in json.loads(schema)
    _, contracts = _run(read(no_docs, "gtopt://schema/json-contracts"))
    assert "types" in json.loads(contracts)


def test_case_schema_from_binary(make_tools, monkeypatch) -> None:
    calls: list[Any] = []

    def fake_schema(binary=None):
        calls.append(binary)
        return {"$defs": {"x": 1}} if binary is None else None

    monkeypatch.setattr("gtopt_shared.json_contracts.gtopt_json_schema", fake_schema)
    res = Resources(make_tools().policy, None, "/some/gtopt")
    assert json.loads(res.case_schema()) == {"$defs": {"x": 1}}
    assert calls == ["/some/gtopt", None]


# -- HTTP -----------------------------------------------------------------------


class _Recorder:
    def __init__(self) -> None:
        self.sent: list[dict[str, Any]] = []
        self.app_called = False

    async def app(self, scope, receive, send) -> None:
        self.app_called = True

    async def send(self, message) -> None:
        self.sent.append(message)


async def _receive() -> dict[str, Any]:
    return {"type": "http.request"}


@pytest.mark.parametrize(
    ("header", "ok"),
    [
        (b"Bearer secret-token-123456", True),
        (b"bearer secret-token-123456", True),
        (b"Bearer wrong", False),
        (b"Basic secret-token-123456", False),
        (None, False),
    ],
)
def test_bearer_middleware(header: bytes | None, ok: bool) -> None:
    rec = _Recorder()
    mw = srv.BearerTokenMiddleware(rec.app, "secret-token-123456")
    headers = [(b"authorization", header)] if header is not None else []
    _run(mw({"type": "http", "headers": headers}, _receive, rec.send))
    assert rec.app_called is ok
    if not ok:
        assert rec.sent[0]["status"] == 401


def test_middleware_passes_lifespan() -> None:
    rec = _Recorder()
    mw = srv.BearerTokenMiddleware(rec.app, "secret-token-123456")
    _run(mw({"type": "lifespan"}, _receive, rec.send))
    assert rec.app_called


def test_run_http_binds_localhost(make_tools, monkeypatch) -> None:
    seen: dict[str, Any] = {}

    class FakeServer:
        def __init__(self, config) -> None:
            seen["config"] = config

        def run(self) -> None:
            seen["ran"] = True

    import uvicorn

    monkeypatch.setattr(uvicorn, "Server", FakeServer)
    srv.run_http(_server(make_tools()), 9999, "secret-token-123456")
    cfg = seen["config"]
    assert seen["ran"] and cfg.host == "127.0.0.1" and cfg.port == 9999
    assert isinstance(cfg.app, srv.BearerTokenMiddleware)
