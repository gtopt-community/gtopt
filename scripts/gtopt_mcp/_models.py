# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Typed results of the gtopt MCP tools (their MCP output schemas)."""

from __future__ import annotations

from typing import Any

# pydantic needs typing_extensions.TypedDict on Python < 3.12.
from typing_extensions import NotRequired, TypedDict


class InfoResult(TypedDict):
    """``gtopt_info``: the binary, its solvers and the server policy."""

    gtopt_mcp_version: str
    gtopt_binary: str | None
    gtopt_binary_source: str | None
    gtopt_version: str | None
    solvers: list[str]
    roots: list[str]
    example_roots: list[str]
    allow_run: bool
    allow_network: bool
    max_jobs: int
    running_jobs: int


class CaseEntry(TypedDict):
    """One case found by ``list_cases``."""

    name: str
    path: str
    json: str | None
    has_output: bool
    source: str
    details: NotRequired[dict[str, Any]]


class CaseList(TypedDict):
    """``list_cases`` result."""

    source: str
    searched: list[str]
    cases: list[CaseEntry]
    truncated: bool
    notes: list[str]


class Issue(TypedDict):
    """One validation finding, located by element and field when known."""

    source: str
    check: str
    severity: str
    element_type: str | None
    element: str | None
    field: str | None
    message: str
    action: str | None
    details: dict[str, Any] | None


class EngineCheck(TypedDict):
    """The ``gtopt --lp-only`` step of ``validate_case``."""

    ran: bool
    reason: str | None
    returncode: int | None
    ok: bool | None
    errors: list[str]


class ValidationResult(TypedDict):
    """``validate_case`` result."""

    case_json: str
    ok: bool
    counts: dict[str, int]
    issues: list[Issue]
    engine: EngineCheck


class JobStatus(TypedDict):
    """``run_case`` / ``job_status`` / ``cancel_job`` result."""

    job_id: str
    state: str
    case_json: str
    output_dir: str
    command: list[str]
    returncode: int | None
    exit: str | None
    error: str | None
    elapsed_s: float
    log_path: str | None
    solution: dict[str, Any]


class JobList(TypedDict):
    """``list_jobs`` result."""

    max_jobs: int
    jobs: list[JobStatus]


class JobLog(TypedDict):
    """``job_log`` result."""

    job_id: str
    state: str
    log_path: str | None
    lines: list[str]


class SummaryResult(TypedDict):
    """``summarize_results`` result."""

    output_dir: str
    kpi: dict[str, Any]
    dispatch: list[dict[str, Any]]
    investments: list[dict[str, Any]]
    emissions: dict[str, Any]
    tables: list[str]
    notes: list[str]


class ExportResult(TypedDict):
    """``export_excel`` result."""

    path: str
    tables: list[str]
    bytes: int


class UnitEconomics(TypedDict):
    """``unit_economics`` result."""

    output_dir: str
    unit: dict[str, Any]
    bus: str | None
    energy_mwh: float | None
    capture_price: float | None
    mean_lmp: float | None
    capture_ratio: float | None
    assumptions: list[str]


class DiffResult(TypedDict):
    """``diff_cases`` result."""

    a: str
    b: str
    identical: bool
    total_changes: int
    truncated: bool
    arrays: dict[str, Any]
    changes: list[dict[str, Any]]


class DeriveResult(TypedDict):
    """``derive_case`` result."""

    path: str
    case_json: str
    edits_applied: int
    copied_bytes: int
    unit: dict[str, Any] | None
    validation: ValidationResult | None


class FetchResult(TypedDict):
    """``fetch_examples`` result."""

    path: str
    url: str
    ref: str
