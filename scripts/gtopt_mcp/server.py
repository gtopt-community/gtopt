# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The MCP server: registers the :class:`~gtopt_mcp._tools.GtoptTools`.

Read-only tools carry ``readOnlyHint: true``.  Tools that write files or
run gtopt carry ``readOnlyHint: false`` and are refused unless the server
was started with ``--allow-run``; ``fetch_examples`` also needs
``--allow-network``.  Every path argument must resolve inside a root.
"""

from __future__ import annotations

import hmac
import json
from collections.abc import Callable
from typing import Annotated, Any, Literal, TypeVar

from mcp.server.mcpserver import MCPServer
from mcp.server.mcpserver.exceptions import ToolError
from mcp.types import ToolAnnotations
from pydantic import BaseModel, Field

from gtopt_mcp import __version__
from gtopt_mcp._models import (
    CaseList,
    DeriveResult,
    DiffResult,
    ExportResult,
    FetchResult,
    InfoResult,
    JobList,
    JobLog,
    JobStatus,
    SummaryResult,
    UnitEconomics,
    ValidationResult,
)
from gtopt_mcp._resources import DOCS, Resources
from gtopt_mcp._tools import EXAMPLES_DIRNAME, GtoptTools

INSTRUCTIONS = """\
gtopt is an open-source generation and transmission expansion planning
(GTEP) and hydrothermal dispatch solver.  These tools wrap it:

1. gtopt_info: binary, version, solver plugins and what this server allows.
2. list_cases: cases under the allowed roots, or the example cases.
3. validate_case before any run (JSON checks, sanity report, and with
   --allow-run `gtopt --lp-only`); report problems by element and field.
4. run_case starts a background solve and returns a job_id; poll
   job_status / job_log.  Solves have no timeout.
5. summarize_results, export_excel, unit_economics read a results dir.
6. derive_case copies a case and applies JSON-pointer edits; diff_cases
   compares two cases.
Paths must lie inside the server's roots.  Example cases are read-only:
derive_case copies one into a root first.
"""

READ_ONLY = ToolAnnotations(read_only_hint=True, open_world_hint=False)
WRITES = ToolAnnotations(
    read_only_hint=False,
    destructive_hint=False,
    idempotent_hint=False,
    open_world_hint=False,
)
OVERWRITES = ToolAnnotations(
    read_only_hint=False,
    destructive_hint=True,
    idempotent_hint=True,
    open_world_hint=False,
)
NETWORK = ToolAnnotations(
    read_only_hint=False,
    destructive_hint=False,
    idempotent_hint=False,
    open_world_hint=True,
)

T = TypeVar("T")

PathArg = Annotated[
    str,
    Field(description="Path inside an allowed root (absolute or root-relative)"),
]


class Edit(BaseModel):
    """One JSON-pointer edit of the planning JSON."""

    op: Literal["add", "replace", "remove", "set"] = Field(
        description="add / replace / remove (RFC 6902) or set (replace or add)"
    )
    path: str = Field(
        description="JSON pointer, e.g. /system/generator_array/name=g1/pmax "
        "(arrays: index, '-' to append, or field=value to select one element)"
    )
    value: Any = Field(default=None, description="New value (not for remove)")


def _call(fn: Callable[..., T], *args: Any, **kwargs: Any) -> T:
    """Run a tool; errors the caller can fix become MCP tool errors."""
    try:
        return fn(*args, **kwargs)
    except (ValueError, OSError, KeyError) as exc:
        raise ToolError(str(exc)) from exc


def build_server(tools: GtoptTools, resources: Resources) -> MCPServer:
    """An :class:`MCPServer` exposing *tools* and *resources*."""
    server: MCPServer = MCPServer(
        name="gtopt",
        title="gtopt",
        instructions=INSTRUCTIONS,
        version=__version__,
        website_url="https://github.com/gtopt-community/gtopt",
    )

    @server.tool(annotations=READ_ONLY)
    def gtopt_info() -> InfoResult:
        """gtopt binary path and version, its LP solver plugins, and this
        server's roots and permissions (allow_run, allow_network, max_jobs)."""
        return _call(tools.gtopt_info)

    @server.tool(annotations=READ_ONLY)
    def list_cases(
        root: Annotated[
            str | None, Field(description="Directory to scan (default: first root)")
        ] = None,
        source: Annotated[
            Literal["local", "examples"],
            Field(
                description="local: cases under root; examples: bundled and "
                "fetched public example cases"
            ),
        ] = "local",
        max_depth: Annotated[int, Field(ge=0, le=8)] = 4,
    ) -> CaseList:
        """Find gtopt cases (directories holding a planning JSON)."""
        return _call(tools.list_cases, root, source, max_depth)

    @server.tool(annotations=READ_ONLY)
    def validate_case(
        path: PathArg,
        engine: Annotated[
            bool,
            Field(
                description="Also run `gtopt --lp-only` (load-time C++ checks, "
                "LP build, no solve; needs --allow-run)"
            ),
        ] = True,
    ) -> ValidationResult:
        """Validate a case before solving: gtopt_check_json checks, the data
        sanity report and the gtopt engine's own validation.  Issues are
        located by element type, element name and field where possible."""
        return _call(tools.validate_case, path, engine)

    @server.tool(annotations=WRITES)
    def run_case(
        path: PathArg,
        output_dir: Annotated[
            str | None, Field(description="Results directory (default <case>/results)")
        ] = None,
        solver: Annotated[
            str | None, Field(description="LP solver plugin, e.g. highs, cbc, cplex")
        ] = None,
        options: Annotated[
            dict[str, str | int | float | bool] | None,
            Field(
                description="Planning options passed as --set key=value, e.g. "
                '{"model_options.use_single_bus": true}; path options are refused'
            ),
        ] = None,
    ) -> JobStatus:
        """Start gtopt on a case in the background and return its job_id
        (needs --allow-run).  No timeout: poll job_status / job_log."""
        return _call(tools.run_case, path, output_dir, solver, options)

    @server.tool(annotations=READ_ONLY)
    def job_status(job_id: str) -> JobStatus:
        """State of a run_case job; once it ended, the solution status and
        objective read from solution.csv."""
        return _call(tools.job_status, job_id)

    @server.tool(annotations=READ_ONLY)
    def job_log(job_id: str, tail: Annotated[int, Field(ge=1, le=2000)] = 50) -> JobLog:
        """Last lines gtopt printed (stdout + stderr) for a job."""
        return _call(tools.job_log, job_id, tail)

    @server.tool(annotations=OVERWRITES)
    def cancel_job(job_id: str) -> JobStatus:
        """Stop a queued or running job (needs --allow-run)."""
        return _call(tools.cancel_job, job_id)

    @server.tool(annotations=READ_ONLY)
    def list_jobs() -> JobList:
        """Every job started by this server session."""
        return _call(tools.list_jobs)

    @server.tool(annotations=READ_ONLY)
    def summarize_results(
        output_dir: PathArg, top: Annotated[int, Field(ge=1, le=1000)] = 20
    ) -> SummaryResult:
        """KPIs of a results directory: objective, costs, LMP range, load,
        unserved energy, dispatch per generator, installed capacity of
        expansion projects and emission totals."""
        return _call(tools.summarize_results, output_dir, top)

    @server.tool(annotations=OVERWRITES)
    def export_excel(
        output_dir: PathArg,
        out_path: Annotated[str, Field(description=".xlsx path inside a root")],
        tables: Annotated[
            list[str] | None,
            Field(description="Tables like Bus/balance_dual (default: all)"),
        ] = None,
        overwrite: bool = False,
    ) -> ExportResult:
        """Write results to one Excel workbook (Overview + one sheet per
        table; needs --allow-run)."""
        return _call(tools.export_excel, output_dir, out_path, tables, overwrite)

    @server.tool(annotations=READ_ONLY)
    def unit_economics(
        output_dir: PathArg,
        unit: Annotated[str, Field(description="Element name (or uid)")],
        planning: Annotated[
            str | None,
            Field(description="Case JSON (default: planning.json of the run)"),
        ] = None,
        per_year: bool = False,
    ) -> UnitEconomics:
        """Marginal revenue, capture price, opex, capex and profit (cost
        recovery) of one unit at the solved LMPs; assumptions included."""
        return _call(tools.unit_economics, output_dir, unit, planning, per_year)

    @server.tool(annotations=READ_ONLY)
    def diff_cases(
        a: PathArg,
        b: PathArg,
        max_changes: Annotated[int, Field(ge=1, le=5000)] = 200,
    ) -> DiffResult:
        """Differences between two cases' planning JSON (options, and
        elements matched by name: added / removed / changed fields)."""
        return _call(tools.diff_cases, a, b, max_changes)

    @server.tool(annotations=WRITES)
    def derive_case(
        base: PathArg,
        dest: Annotated[str, Field(description="New case directory inside a root")],
        changes: Annotated[
            list[Edit] | None, Field(description="Edits applied in order")
        ] = None,
        validate: bool = True,
        add_unit: Annotated[
            dict[str, Any] | None,
            Field(
                description="Optional new unit: {kind: solar|wind|thermal|gas|"
                "bess, bus: uid or name, capacity [MW], energy [MWh, bess], "
                "gcost, efficiency, profile_from, cf, capex, energy_capex, "
                "fixed_om, life, wacc, name, uid}"
            ),
        ] = None,
    ) -> DeriveResult:
        """Copy a case (without its results) to a new directory, apply the
        edits to its planning JSON (and optionally add one new unit), record
        provenance.yml and validate it (needs --allow-run)."""
        edits = [e.model_dump(exclude_unset=True) for e in changes or []]
        return _call(tools.derive_case, base, dest, edits, validate, add_unit)

    @server.tool(annotations=NETWORK)
    def fetch_examples(
        dest: Annotated[
            str, Field(description="New directory inside a root")
        ] = EXAMPLES_DIRNAME,
    ) -> FetchResult:
        """Clone the public gtopt-cases example collection (pinned release;
        needs --allow-network and --allow-run)."""
        return _call(tools.fetch_examples, dest)

    for uri, (_rel, title, description) in DOCS.items():
        _register_doc(server, resources, uri, title, description)

    @server.resource(
        "gtopt://schema/case",
        name="case_schema",
        title="gtopt case JSON schema",
        description="JSON schema of the planning file (gtopt --json-schema)",
        mime_type="application/json",
    )
    def case_schema() -> str:
        return resources.case_schema()

    @server.resource(
        "gtopt://schema/json-contracts",
        name="json_contracts",
        title="gtopt JSON contracts",
        description="Field names of every element type (bundled snapshot)",
        mime_type="application/json",
    )
    def json_contracts() -> str:
        return resources.contracts()

    return server


def _register_doc(
    server: MCPServer, resources: Resources, uri: str, title: str, description: str
) -> None:
    @server.resource(
        uri,
        name=uri.rsplit("/", 1)[-1],
        title=title,
        description=description,
        mime_type="text/markdown",
    )
    def _doc() -> str:
        return resources.doc(uri)


# ---------------------------------------------------------------------------
# streamable HTTP with a bearer token
# ---------------------------------------------------------------------------


class BearerTokenMiddleware:
    """ASGI middleware: every HTTP request needs ``Authorization: Bearer <token>``."""

    def __init__(self, app: Any, token: str) -> None:
        self.app = app
        self._token = token.encode()

    async def __call__(self, scope: Any, receive: Any, send: Any) -> None:
        if scope.get("type") == "http":
            headers = dict(scope.get("headers") or [])
            auth = headers.get(b"authorization", b"")
            scheme, _, given = auth.partition(b" ")
            if scheme.lower() != b"bearer" or not hmac.compare_digest(
                given.strip(), self._token
            ):
                body = json.dumps({"error": "unauthorized"}).encode()
                await send(
                    {
                        "type": "http.response.start",
                        "status": 401,
                        "headers": [
                            (b"content-type", b"application/json"),
                            (b"www-authenticate", b"Bearer"),
                        ],
                    }
                )
                await send({"type": "http.response.body", "body": body})
                return
        await self.app(scope, receive, send)


HTTP_HOST = "127.0.0.1"


def http_app(server: MCPServer, token: str) -> BearerTokenMiddleware:
    """The streamable-HTTP app of *server*, behind the token check."""
    return BearerTokenMiddleware(server.streamable_http_app(host=HTTP_HOST), token)


def run_http(server: MCPServer, port: int, token: str) -> None:
    """Serve over streamable HTTP on 127.0.0.1:*port* (blocking)."""
    import uvicorn  # noqa: PLC0415

    config = uvicorn.Config(
        http_app(server, token), host=HTTP_HOST, port=port, log_level="warning"
    )
    uvicorn.Server(config).run()
