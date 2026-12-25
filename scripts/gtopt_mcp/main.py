# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-mcp``: run the gtopt MCP server (stdio by default).

Examples::

    gtopt-mcp --root ~/gtopt-workspace                  # read-only, stdio
    gtopt-mcp --root ~/gtopt-workspace --allow-run      # + runs and writes
    GTOPT_MCP_TOKEN=... gtopt-mcp --root DIR --http --port 8765
    gtopt-mcp --root DIR --list-tools                   # print tools, exit
"""

from __future__ import annotations

import argparse
import asyncio
import atexit
import json
import logging
import os
import sys
from pathlib import Path

from gtopt_mcp import __version__
from gtopt_mcp._policy import MIB, Policy, PolicyError
from gtopt_mcp._resources import Resources
from gtopt_mcp._tools import GtoptTools, repo_docs_dir, repo_examples_dir
from gtopt_shared.check_options import parse_args_checked

DEFAULT_TOKEN_ENV = "GTOPT_MCP_TOKEN"  # noqa: S105 - env var name, not a secret
DEFAULT_PORT = 8765
#: Shortest bearer token accepted for --http.
MIN_TOKEN_CHARS = 16

log = logging.getLogger("gtopt_mcp")


def build_parser() -> argparse.ArgumentParser:
    """The command-line parser."""
    parser = argparse.ArgumentParser(
        prog="gtopt-mcp",
        description=(
            "gtopt MCP server: gtopt's validation, runs, result summaries "
            "and case tools for MCP clients (Claude Code / Desktop, Cursor, "
            "Codex, ...).  Read-only by default."
        ),
        epilog="See docs/mcp.md for registration examples and the security model.",
    )
    parser.add_argument(
        "--root",
        action="append",
        default=[],
        metavar="DIR",
        help="allowed directory (repeatable; required): every path must "
        "resolve inside a root",
    )
    parser.add_argument(
        "--examples",
        action="append",
        default=[],
        metavar="DIR",
        help="extra read-only example-case directory (repeatable; the "
        "bundled cases/ of a source checkout is added automatically)",
    )
    parser.add_argument(
        "--no-bundled-examples",
        action="store_true",
        help="do not add the bundled cases/ as a read-only root",
    )
    parser.add_argument(
        "--allow-run",
        action="store_true",
        help="enable tools that write files or run gtopt "
        "(run_case, derive_case, export_excel, validate's --lp-only step)",
    )
    parser.add_argument(
        "--allow-network",
        action="store_true",
        help="enable fetch_examples (clones the public gtopt-cases repo)",
    )
    parser.add_argument(
        "--max-jobs",
        type=int,
        default=1,
        metavar="N",
        help="gtopt runs at the same time (default 1; more wait in a queue)",
    )
    parser.add_argument(
        "--gtopt-bin",
        metavar="PATH",
        help="gtopt binary (default: $GTOPT_BIN, then PATH, then build dirs)",
    )
    parser.add_argument(
        "--docs-dir", metavar="DIR", help="gtopt docs/ directory for the resources"
    )
    parser.add_argument(
        "--max-read-mb",
        type=int,
        default=2048,
        metavar="MB",
        help="largest results / case tree a tool reads or copies (default 2048)",
    )
    parser.add_argument(
        "--max-json-mb",
        type=int,
        default=64,
        metavar="MB",
        help="largest JSON file read (default 64)",
    )
    parser.add_argument(
        "--http",
        action="store_true",
        help="serve streamable HTTP on 127.0.0.1 instead of stdio "
        "(needs a bearer token in the env var given by --token-env)",
    )
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="HTTP port")
    parser.add_argument(
        "--token-env",
        default=DEFAULT_TOKEN_ENV,
        metavar="NAME",
        help=f"env var holding the HTTP bearer token (default {DEFAULT_TOKEN_ENV})",
    )
    parser.add_argument(
        "--list-tools",
        action="store_true",
        help="print the tools (name, read-only flag) as JSON and exit",
    )
    parser.add_argument(
        "--version", action="version", version=f"gtopt-mcp {__version__}"
    )
    return parser


def make_tools(args: argparse.Namespace) -> tuple[GtoptTools, Resources]:
    """Policy, tools and resources from parsed arguments."""
    examples: list[str | Path] = list(args.examples)
    bundled = None if args.no_bundled_examples else repo_examples_dir()
    if bundled is not None:
        examples.append(bundled)
    policy = Policy.create(
        args.root,
        examples,
        allow_run=args.allow_run,
        allow_network=args.allow_network,
        max_jobs=args.max_jobs,
        max_tree_bytes=max(1, args.max_read_mb) * MIB,
        max_json_bytes=max(1, args.max_json_mb) * MIB,
    )
    docs = Path(args.docs_dir) if args.docs_dir else repo_docs_dir()
    tools = GtoptTools(policy, gtopt_bin=args.gtopt_bin, docs_dir=docs)
    return tools, Resources(policy, docs, args.gtopt_bin)


async def _tool_listing(server) -> list[dict[str, object]]:
    listed = await server.list_tools()
    out: list[dict[str, object]] = []
    for tool in listed:
        ann = tool.annotations
        out.append(
            {
                "name": tool.name,
                "read_only": bool(ann and ann.read_only_hint),
                "open_world": bool(ann and ann.open_world_hint),
            }
        )
    return out


def main(argv: list[str] | None = None) -> int:
    """Entry point of the ``gtopt-mcp`` console script."""
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.INFO, stream=sys.stderr, format="gtopt-mcp: %(message)s"
    )
    if not args.root:
        print(
            "gtopt-mcp: give at least one --root DIR (the allowed workspace)",
            file=sys.stderr,
        )
        return 2
    try:
        tools, resources = make_tools(args)
    except PolicyError as exc:
        print(f"gtopt-mcp: {exc}", file=sys.stderr)
        return 2

    try:
        from gtopt_mcp.server import build_server, run_http  # noqa: PLC0415
    except ImportError as exc:
        print(
            f"gtopt-mcp: the MCP SDK is missing ({exc}); install it with "
            "pip install 'gtopt-scripts[mcp]' (Python >= 3.10)",
            file=sys.stderr,
        )
        return 2
    server = build_server(tools, resources)
    if args.list_tools:
        print(json.dumps(asyncio.run(_tool_listing(server)), indent=2))
        return 0
    atexit.register(tools.jobs.shutdown)
    policy = tools.policy
    log.info(
        "roots: %s; allow_run=%s allow_network=%s",
        ", ".join(str(r) for r in policy.roots),
        policy.allow_run,
        policy.allow_network,
    )
    if args.http:
        token = os.environ.get(args.token_env, "")
        if len(token) < MIN_TOKEN_CHARS:
            print(
                f"gtopt-mcp: --http needs a bearer token of at least "
                f"{MIN_TOKEN_CHARS} characters in ${args.token_env}",
                file=sys.stderr,
            )
            return 2
        log.info("serving http://127.0.0.1:%d/mcp", args.port)
        run_http(server, args.port, token)
        return 0
    server.run("stdio")
    return 0
