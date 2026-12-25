#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Options fuzz harness: no option value may crash or hang a tool.

Contract, for every value of every option of gtopt, run_gtopt and the
converters: the process ends with rc 0 (valid) or a clean error -- rc 1
or 2 and a message, never a signal (segfault, abort), an uncaught
exception / Python traceback, gtopt's internal-error rc 3, or a hang
(every case has a timeout).

The corpus is seeded from the options catalogue
(``docs/options-catalog.json.zst``, ``tools/options_catalog.py``) and,
for the Python tools, from the live ``argparse`` parsers (introspected
in a subprocess, so the option set of each console script is exact).
Surfaces:

* ``py-cli``      every console script of ``scripts/pyproject.toml``,
  parsed with ``--check-options`` (``gtopt_shared.check_options``);
* ``py-conf``     ``~/.gtopt.conf`` keys (a private ``HOME``) read by the
  tools, with ``--help``;
* ``py-env``      environment variables of the tools;
* ``gtopt-cli``   gtopt flags on a tiny case, solved with HiGHS;
* ``gtopt-set``   every ``--set`` key (the planning-JSON options);
* ``gtopt-json``  the same keys written into a mutated planning JSON;
* ``gtopt-conf``  ``[gtopt]`` keys of a ``--config`` file;
* ``gtopt-env``   ``GTOPT_*`` environment variables;
* ``combo``       one option from CLI + ``--set`` + JSON + conf at once,
  with conflicting values; duplicate flags.

Usage::

    python tools/fuzz_options.py --gtopt build/standalone/gtopt \\
        --budget 2000 --seed 1 -j 16 --out ~/tmp/optfuzz
    python tools/fuzz_options.py --surfaces py-cli --time 600
    python tools/fuzz_options.py --secure ...   # strict loader + sandbox

Each failure is written to ``<out>/failures/<id>/`` (``case.json``,
``repro.sh``, stdout / stderr, the core file and ``gdb`` backtrace of a
crash).  ``<out>/summary.json`` has the counts per surface.  Exit code:
0 when no failure was found, 1 otherwise.
"""

from __future__ import annotations

import argparse
import concurrent.futures as cf
import hashlib
import json
import os
import random
import re
import resource
import shlex
import shutil
import signal
import site
import subprocess
import sys
import tempfile
import time
import tomllib
from collections import Counter, defaultdict
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
#: Interpreter of the Python tools (``--python``; needs the scripts deps).
PYTHON = [sys.executable]
sys.path.insert(0, str(Path(__file__).resolve().parent))

import options_catalog  # pylint: disable=wrong-import-position

CASES = {
    "default": ROOT / "cases/ieee_4b_ori/ieee_4b_ori.json",
    "sddp": ROOT / "cases/reservoir_water_value/ecost_sddp.json",
    "cascade": ROOT / "cases/reserve_cascade_hydro/reserve_cascade_hydro.json",
}

# gtopt flags that print and exit (no case needed) or that must not be
# fuzzed with arbitrary values because they do work outside the case
# (signature checks against system keys, self-hash of the binary).
GTOPT_EARLY_EXIT = frozenset(
    {
        "--help",
        "--version",
        "--solvers",
        "--list-linear-solvers",
        "--check-solvers",
        "--show-defaults",
        "--json-schema",
        "--list-dialects",
        "--dump-case",
        "--verify-binary",
    }
)

# Values that cannot be passed in argv (NUL) are skipped by the runner.
NUMBERS = [
    "0",
    "1",
    "-1",
    "2147483648",
    "9223372036854775808",
    "1e30",
    "-1e30",
    "1e-400",
    "1e400",
    "nan",
    "inf",
    "-inf",
    "1.5",
    "0x10",
    "abc",
    "",
    " 1",
]
STRINGS = [
    "",
    "x" * 4096,
    "ñandú/漢字/🙂",
    "../../../../etc/passwd",
    "/nonexistent/dir/file",
    "a b",
    "%(home)s",
    "%",
    "-",
    "--",
    "line1\nline2",
    "$HOME",
    "'quote\"",
    "COM1",
]
BOOLS = ["true", "false", "1", "0", "yes", "maybe", "", "2", "-1"]
RAW_JSON = [
    "null",
    "[]",
    "{}",
    '"str"',
    "-1",
    "0",
    "1e308",
    "-1e308",
    "true",
    "[1, 2]",
    '{"a": 1}',
    "123456789012345678901234567890",
]


@dataclass
class FuzzCase:  # pylint: disable=too-many-instance-attributes
    """One run of one tool with one option value."""

    surface: str
    tool: str
    option: str
    value: str
    argv: list[str]
    env: dict[str, str] = field(default_factory=dict)
    files: dict[str, str] = field(default_factory=dict)  # relpath -> text
    timeout: float = 60.0
    mode: str = ""

    @property
    def key(self) -> str:
        h = hashlib.sha1(
            json.dumps(
                [
                    self.surface,
                    self.tool,
                    self.option,
                    self.value,
                    self.argv,
                    sorted(self.env.items()),
                    sorted(self.files.items()),
                ]
            ).encode(),
            usedforsecurity=False,
        ).hexdigest()[:10]
        safe = re.sub(r"[^A-Za-z0-9_.-]+", "_", f"{self.tool}_{self.option}")[:60]
        return f"{self.surface}-{safe}-{h}"


@dataclass
class Outcome:
    """Result of one case."""

    rc: int | None
    verdict: str  # ok | crash | traceback | internal | hang | bad-rc
    seconds: float
    stdout: str = ""
    stderr: str = ""
    note: str = ""
    names_option: bool = True


# ── Python tools: live argparse introspection ────────────────────────────

_INTROSPECT = r"""
import argparse, importlib, json, os, sys
def dump(p):
    out = []
    # a required mutually exclusive group: its first member stands in
    first = {id(g._group_actions[0]) for g in p._mutually_exclusive_groups
             if g.required and g._group_actions}
    for a in p._actions:
        sub = None
        if isinstance(a, argparse._SubParsersAction):
            sub = {k: dump(v) for k, v in a.choices.items()}
        out.append({
            "opts": list(a.option_strings), "dest": a.dest,
            "required": bool(a.required) or id(a) in first, "nargs": repr(a.nargs),
            "choices": None if a.choices is None or sub else [str(c) for c in a.choices],
            "type": getattr(a.type, "__name__", repr(a.type)) if a.type else None,
            "kind": type(a).__name__, "sub": sub,
        })
    return out
def fake(self, args=None, namespace=None):
    print("@@ARGPARSE@@" + json.dumps(dump(self)))
    sys.stdout.flush(); os._exit(0)
argparse.ArgumentParser.parse_args = fake
argparse.ArgumentParser.parse_known_args = lambda self, *a, **k: fake(self)
mod, func = sys.argv[1].split(":")
sys.argv = [sys.argv[2], "--check-options"]
getattr(importlib.import_module(mod), func)()
"""

_RUN = r"""
import importlib, sys
mod, func = sys.argv[1].split(":")
sys.argv = [sys.argv[2]] + sys.argv[3:]
r = getattr(importlib.import_module(mod), func)()
sys.exit(r if isinstance(r, int) else 0)
"""


# In-process batch runner of one console script: every case of the
# script in one interpreter (imports once).  stdin: JSON list of argv
# tails; stdout: one JSON line per case.  A case is a SystemExit (clean,
# with its code) or any other exception (a traceback = a failure); an
# alarm marks a hang.
_BATCH = r"""
import contextlib, importlib, io, json, signal, sys, traceback
class Hang(BaseException):
    pass
def on_alarm(*_):
    raise Hang()
signal.signal(signal.SIGALRM, on_alarm)
mod, func, prog, tmo = sys.argv[1].split(":")[0], sys.argv[1].split(":")[1], sys.argv[2], int(sys.argv[3])
fn = getattr(importlib.import_module(mod), func)
real_out = sys.stdout
for line in sys.stdin:
    tail = json.loads(line)
    out, err = io.StringIO(), io.StringIO()
    rc, tb = None, ""
    sys.argv = [prog] + tail
    signal.alarm(tmo)
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            r = fn()
        rc = r if isinstance(r, int) else 0
    except SystemExit as e:
        c = e.code
        rc = c if isinstance(c, int) else (0 if c is None else 1)
        if not isinstance(c, (int, type(None))):
            err.write(str(c) + "\n")
    except Hang:
        rc, tb = None, "HANG"
    except BaseException:
        rc, tb = 1, traceback.format_exc()
    finally:
        signal.alarm(0)
    text = out.getvalue()
    try:
        doc = json.loads(text[text.find("{"):]) if "{" in text else None
    except ValueError:
        doc = None
    ok = isinstance(doc, dict) and isinstance(doc.get("options"), dict)
    real_out.write(json.dumps({"rc": rc, "tb": tb, "out": text[-2000:], "json": ok,
                               "err": err.getvalue()[-2000:]}) + "\n")
    real_out.flush()
"""


def console_scripts() -> dict[str, str]:
    data = tomllib.loads((ROOT / "scripts/pyproject.toml").read_text(encoding="utf-8"))
    return dict(sorted(data["project"]["scripts"].items()))


def py_env() -> dict[str, str]:
    env = dict(os.environ)
    env["PYTHONPATH"] = os.pathsep.join(
        p for p in (str(ROOT / "scripts"), env.get("PYTHONPATH", "")) if p
    )
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env.setdefault("NO_COLOR", "1")
    # The cases run under a private HOME; pin the user base, or the child
    # loses the user site-packages (numpy / pandas installed with
    # `pip install --user`) and every import-time CLI dies with
    # ModuleNotFoundError instead of exercising its options.
    env.setdefault("PYTHONUSERBASE", site.getuserbase())
    return env


def introspect(
    script: str, target: str, timeout: float = 60
) -> list[dict[str, Any]] | None:
    try:
        cp = subprocess.run(
            [PYTHON[0], "-c", _INTROSPECT, target, script],
            capture_output=True,
            text=True,
            timeout=timeout,
            env=py_env(),
            cwd=ROOT / "scripts",
            check=False,
        )
    except subprocess.TimeoutExpired:
        return None
    for line in cp.stdout.splitlines():
        if line.startswith("@@ARGPARSE@@"):
            return json.loads(line[len("@@ARGPARSE@@") :])
    return None


def _placeholder(action: dict[str, Any]) -> list[str]:
    if action["choices"]:
        return [action["choices"][0]]
    typ = action["type"] or ""
    if typ == "int":
        return ["1"]
    if typ == "float":
        return ["1.0"]
    low = typ.lower()
    if "year_month" in low:
        return ["2026-01"]
    if "date" in low or "day" in low or "isoformat" in low:
        return ["2026-01-01"]
    if "year" in low:
        return ["2026"]
    n = action["nargs"]
    if n in ("'+'",):
        return ["x"]
    return ["x"]


def _values_for(action: dict[str, Any]) -> list[str]:
    if action["choices"]:
        return [*action["choices"], "BOGUS", "", "ÑANDÚ"]
    typ = action["type"] or ""
    if typ in ("int", "float") or "int" in typ or "float" in typ:
        return NUMBERS
    return STRINGS[:3] + STRINGS[3:]


def _base_args(actions: list[dict[str, Any]]) -> tuple[list[str], list[str]]:
    """(leading option args, positional args) filling the required ones."""
    opts: list[str] = []
    pos: list[str] = []
    for a in actions:
        if a["sub"]:
            continue
        if not a["opts"]:
            if a["nargs"] not in ("'?'", "'*'") and a["kind"] != "_SubParsersAction":
                pos += _placeholder(a)
        elif a["required"]:
            takes_value = a["nargs"] != "0" and not a["kind"].startswith(
                ("_StoreTrue", "_StoreFalse", "_StoreConst", "_Count")
            )
            opts += [a["opts"][-1], *(_placeholder(a) if takes_value else [])]
    return opts, pos


def _sub_tail(actions: list[dict[str, Any]]) -> list[str]:
    """A valid subcommand invocation for a parser with subcommands (its
    first one, with its required arguments, recursively), else []."""
    for a in actions:
        if a["sub"]:
            name, sub = next(iter(a["sub"].items()))
            opts, pos = _base_args(sub)
            return [name, *opts, *pos, *_sub_tail(sub)]
    return []


def _filled_flags(actions: list[dict[str, Any]]) -> list[str]:
    """The required options :func:`_base_args` fills with a placeholder."""
    return [
        a["opts"][-1]
        for a in actions
        if a["opts"] and a["required"] and not a["sub"] and not a["choices"]
    ]


def gen_py_cli(scripts: dict[str, str], parsers: dict[str, Any]) -> list[FuzzCase]:
    """One ``--check-options`` case per value of every option, plus one
    ``<baseline>`` case per parser (top level and each subcommand) with
    only the required arguments, which must succeed (rc 0 + the JSON).

    ``--check-options`` goes AFTER the subcommand for subcommand options
    (where users type it) and a top-level option of a tool with
    subcommands is followed by a valid subcommand, so an rc 2 for "no
    subcommand" / "unrecognized --check-options" is never read as a
    clean rejection of the fuzzed value."""
    cases: list[FuzzCase] = []
    for script, target in scripts.items():
        actions = parsers.get(script)
        if actions is None:
            continue
        if not any("--check-options" in a["opts"] for a in actions):
            # a parser without the flag (the sealed-install tools import
            # nothing from gtopt_shared): nothing to check
            continue
        groups: list[tuple[list[str], list[dict[str, Any]]]] = [([], actions)]
        for a in actions:
            for name, sub in (a["sub"] or {}).items():
                groups.append(([name], sub))
        for prefix, acts in groups:
            opts, pos = _base_args(acts)
            tail = _sub_tail(acts)

            head = [PYTHON[0], "-c", _RUN, target, script, *prefix, "--check-options"]

            def argv_for(
                extra: list[str], head=head, opts=opts, pos=pos, tail=tail
            ) -> list[str]:
                return [*head, *opts, *extra, *pos, *tail]

            cases.append(
                FuzzCase(
                    "py-cli",
                    script,
                    " ".join(["<baseline>", *prefix]),
                    " ".join(_filled_flags(acts)),
                    argv_for([]),
                    timeout=60,
                    mode="check-baseline",
                )
            )
            for a in acts:
                if not a["opts"] or a["kind"] in ("_HelpAction", "_VersionAction"):
                    continue
                if "--check-options" in a["opts"]:
                    continue
                flag = a["opts"][-1]
                zero = a["kind"] in (
                    "_StoreTrueAction",
                    "_StoreFalseAction",
                    "_CountAction",
                    "_StoreConstAction",
                    "_AppendConstAction",
                    "BooleanOptionalAction",
                )
                vals = [] if zero else _values_for(a)
                argvs: list[tuple[str, list[str]]] = []
                if zero:
                    argvs.append(("<flag>", [flag]))
                    argvs.append(("<flag twice>", [flag, flag]))
                    argvs.append(("<flag=value>", [f"{flag}=1"]))
                for v in vals:
                    argvs.append(
                        (v, [flag, v] if not v.startswith("-") else [f"{flag}={v}"])
                    )
                if vals:
                    argvs.append(
                        (
                            f"dup {vals[0]}|{vals[-1]}",
                            [f"{flag}={vals[0]}", f"{flag}={vals[-1]}"],
                        )
                    )
                for value, extra in argvs:
                    cases.append(
                        FuzzCase(
                            "py-cli",
                            script,
                            flag,
                            value,
                            argv_for(extra),
                            timeout=60,
                            mode="check",
                        )
                    )
    return cases


def gen_py_conf(scripts: dict[str, str], catalog: dict[str, Any]) -> list[FuzzCase]:
    by_pkg: dict[str, list[str]] = defaultdict(list)
    for script, target in scripts.items():
        by_pkg[target.split(".")[0].split(":")[0]].append(script)
    cases = []
    for e in catalog["options"]:
        if e["surface"] != "py-conf":
            continue
        section, key = e["name"][1:].split("] ")
        for script in by_pkg.get(e["tool"], [])[:1]:
            target = scripts[script]
            for v in ["abc", "-1", "%(x)s", "%", "1e400", "nan", "", "ñ" * 3, "[x"]:
                text = f"[{section}]\n{key} = {v}\n"
                argv = [PYTHON[0], "-c", _RUN, target, script, "--help"]
                cases.append(
                    FuzzCase(
                        "py-conf",
                        script,
                        e["name"],
                        v,
                        argv,
                        files={"home/.gtopt.conf": text},
                        mode="help",
                    )
                )
    return cases


def gen_py_env(scripts: dict[str, str], catalog: dict[str, Any]) -> list[FuzzCase]:
    by_pkg: dict[str, list[str]] = defaultdict(list)
    for script, target in scripts.items():
        by_pkg[target.split(".")[0].split(":")[0]].append(script)
    cases = []
    for e in catalog["options"]:
        if e["surface"] != "py-env" or e.get("external"):
            continue
        for script in by_pkg.get(e["tool"], [])[:1]:
            for v in ["abc", "-1", "0", "1e400", "", "../x", "ñ"]:
                argv = [PYTHON[0], "-c", _RUN, scripts[script], script, "--help"]
                cases.append(
                    FuzzCase(
                        "py-env",
                        script,
                        e["name"],
                        v,
                        argv,
                        env={e["name"]: v},
                        mode="help",
                    )
                )
    return cases


# ── gtopt ────────────────────────────────────────────────────────────────


def _case_for(name: str) -> Path:
    n = name.lstrip("-")
    if n.startswith(("sddp", "aperture")) or n in (
        "hot-start",
        "recover",
        "cut-directory",
        "infeasibility-dump-after",
        "fcut-log",
        "lp-dump-backward",
    ):
        return CASES["sddp"]
    if n.startswith("cascade"):
        return CASES["cascade"]
    return CASES["default"]


def _gtopt_values(e: dict[str, Any]) -> list[str]:
    t = e["type"]
    if t == "enum" or e.get("values"):
        return [*e["values"], *e.get("aliases", [])[:2], "BOGUS", "", "ÑANDÚ", "1"]
    if t in ("int", "real", "number"):
        return NUMBERS
    if t == "bool":
        return BOOLS
    if t == "list":
        return ["", "a,b", "[1,2]", "1"]
    return STRINGS


def gtopt_base(gtopt: Path, case: Path, secure: bool) -> list[str]:
    """gtopt on *case*, HiGHS, outputs and logs in the case work dir.

    Secure mode (the hardened setup of docs/security.md): strict plugin
    loader and a path sandbox rooted at the work dir (``.``: outputs,
    logs) with the case directory and ``share/`` read-only."""
    argv = [
        str(gtopt),
        str(case),
        "--solver",
        "highs",
        "--output-directory",
        "out",
        "--log-directory",
        "log",
    ]
    if case == CASES["cascade"]:
        # The case trains 200 iterations per level to a 1e-8 gap: more than
        # the case timeout with binaries on, reported as a hang.
        for level in range(2):
            argv += [
                "--set",
                f"cascade_options.level_array.{level}.sddp_options.max_iterations=10",
            ]
    if secure:
        argv += [
            "--strict-loader",
            "--sandbox-root",
            ".",
            "--sandbox-read-root",
            str(case.parent),
            "--sandbox-read-root",
            str(ROOT / "share"),
        ]
    return argv


def gen_gtopt_cli(gtopt: Path, catalog: dict[str, Any], secure: bool) -> list[FuzzCase]:
    cases = []
    for e in catalog["options"]:
        if e["surface"] != "gtopt-cli" or e["name"] in GTOPT_EARLY_EXIT:
            continue
        flag = e["name"]
        if flag in ("--system-file",):
            continue
        base = gtopt_base(gtopt, _case_for(flag), secure)
        if e["type"] == "flag":
            vals = [("<flag>", [flag]), ("<flag twice>", [flag, flag])]
        else:
            vals = [(v, [f"{flag}={v}"]) for v in _gtopt_values(e)]
            if e.get("implicit_value") is not None:
                vals.append(("<implicit>", [flag]))
            vals.append(
                (
                    "dup",
                    [f"{flag}={_gtopt_values(e)[0]}", f"{flag}={_gtopt_values(e)[-1]}"],
                )
            )
        for value, extra in vals:
            cases.append(
                FuzzCase("gtopt-cli", "gtopt", flag, value, [*base, *extra], mode="run")
            )
    return cases


def gen_gtopt_set(gtopt: Path, catalog: dict[str, Any], secure: bool) -> list[FuzzCase]:
    cases = []
    for e in catalog["options"]:
        if e["surface"] != "gtopt-json" or e["type"] in ("object", "variant"):
            continue
        key = e["name"].replace(".N.", ".0.")
        case = (
            CASES["sddp"]
            if key.startswith("sddp_options")
            else (
                CASES["cascade"]
                if key.startswith("cascade_options")
                else CASES["default"]
            )
        )
        base = gtopt_base(gtopt, case, secure)
        for v in _gtopt_values(e):
            cases.append(
                FuzzCase(
                    "gtopt-set",
                    "gtopt",
                    key,
                    v,
                    [*base, "--set", f"{key}={v}"],
                    mode="run",
                )
            )
        cases.append(
            FuzzCase(
                "gtopt-set",
                "gtopt",
                key,
                "dup",
                [
                    *base,
                    "--set",
                    f"{key}={_gtopt_values(e)[0]}",
                    "--set",
                    f"{key}={_gtopt_values(e)[-1]}",
                ],
                mode="run",
            )
        )
    return cases


def _mutated_json(case: Path, key: str, raw: str) -> str:
    doc = json.loads(case.read_text(encoding="utf-8"))
    doc.setdefault("options", {})
    node = doc["options"]
    parts = key.split(".")
    for p in parts[:-1]:
        if p == "0" and isinstance(node, list):
            node = node[0] if node else node
            continue
        if not isinstance(node, dict):
            return ""
        nxt = node.get(p)
        if nxt is None:
            nxt = [{}] if p.endswith("_array") else {}
            node[p] = nxt
        node = nxt[0] if isinstance(nxt, list) and nxt else nxt
    if not isinstance(node, dict):
        return ""
    text = json.dumps(doc)
    marker = '"@@FUZZ@@"'
    node[parts[-1]] = "@@FUZZ@@"
    text = json.dumps(doc)
    return text.replace(marker, raw)


def gen_gtopt_json(
    gtopt: Path, catalog: dict[str, Any], secure: bool
) -> list[FuzzCase]:
    cases = []
    for e in catalog["options"]:
        if e["surface"] != "gtopt-json":
            continue
        key = e["name"].replace(".N.", ".0.")
        src = (
            CASES["sddp"]
            if key.startswith("sddp_options")
            else (
                CASES["cascade"]
                if key.startswith("cascade_options")
                else CASES["default"]
            )
        )
        for raw in RAW_JSON:
            text = _mutated_json(src, key, raw)
            if not text:
                continue
            argv = gtopt_base(gtopt, src.parent / "fuzz_case.json", secure)
            argv[1] = "fuzz_case.json"
            argv += ["--input-directory", str(src.parent)]
            cases.append(
                FuzzCase(
                    "gtopt-json",
                    "gtopt",
                    key,
                    raw,
                    argv,
                    files={"fuzz_case.json": text},
                    mode="run",
                )
            )
    return cases


def gen_gtopt_conf(
    gtopt: Path, catalog: dict[str, Any], secure: bool
) -> list[FuzzCase]:
    cases = []
    for e in catalog["options"]:
        if e["surface"] != "gtopt-conf":
            continue
        key = e["name"].split("] ")[1]
        vals = {"bool": BOOLS, "int": NUMBERS, "real": NUMBERS}.get(
            e["type"], STRINGS[:9]
        )
        for v in vals:
            if "\n" in v:
                continue
            base = gtopt_base(gtopt, CASES["default"], secure)
            cases.append(
                FuzzCase(
                    "gtopt-conf",
                    "gtopt",
                    e["name"],
                    v,
                    [*base, "--config", "fuzz.conf"],
                    files={"fuzz.conf": f"[gtopt]\n{key} = {v}\n"},
                    mode="run",
                )
            )
    return cases


def gen_gtopt_env(gtopt: Path, catalog: dict[str, Any], secure: bool) -> list[FuzzCase]:
    cases = []
    for e in catalog["options"]:
        if e["surface"] != "gtopt-env" or e.get("external"):
            continue
        name = e["name"]
        for v in ["abc", "-1", "0", "1", "1e400", "", "../../x", "ñ" * 200]:
            base = gtopt_base(
                gtopt, _case_for(name.lower().removeprefix("gtopt_")), secure
            )
            cases.append(
                FuzzCase("gtopt-env", "gtopt", name, v, base, env={name: v}, mode="run")
            )
    return cases


def gen_combo(gtopt: Path, secure: bool) -> list[FuzzCase]:
    """The same option from CLI + --set + conf + env, conflicting."""
    base = gtopt_base(gtopt, CASES["default"], secure)
    combos = [
        (
            "use_single_bus",
            ["--use-single-bus=false", "--set", "model_options.use_single_bus=true"],
            "[gtopt]\nuse-single-bus = yes\n",
            {},
        ),
        (
            "output_format",
            [
                "--output-format=csv",
                "--set",
                "output_format=parquet",
                "--output-format=parquet",
            ],
            "[gtopt]\noutput-format = csv\n",
            {},
        ),
        (
            "solver",
            [
                "--solver",
                "highs",
                "--solver",
                "clp",
                "--set",
                "solver_options.algorithm=barrier",
            ],
            "",
            {"GTOPT_SOLVER": "bogus"},
        ),
        (
            "signal_handling",
            ["--signal-handling", "os", "--set", "signal_handling=graceful"],
            "",
            {"GTOPT_SIGNAL_HANDLING": "bogus"},
        ),
        (
            "lp_only",
            ["--lp-only=false", "--lp-only", "--set", "lp_only=false"],
            "[gtopt]\nlp-only = maybe\n",
            {},
        ),
    ]
    out = []
    for name, extra, conf, env in combos:
        argv = [*base, *extra]
        files = {}
        if conf:
            argv += ["--config", "fuzz.conf"]
            files["fuzz.conf"] = conf
        out.append(
            FuzzCase(
                "combo",
                "gtopt",
                name,
                "conflict",
                argv,
                env=env,
                files=files,
                mode="run",
            )
        )
    return out


# ── runner ───────────────────────────────────────────────────────────────


def _limits() -> None:
    """Core dumps on (inherited by the children; `ulimit -c unlimited`)."""
    _, hard = resource.getrlimit(resource.RLIMIT_CORE)
    resource.setrlimit(resource.RLIMIT_CORE, (hard, hard))


_TRACEBACK = re.compile(r"^Traceback \(most recent call last\):", re.MULTILINE)


def classify(
    case: FuzzCase,
    rc: int | None,
    out: str,
    err: str,
    *,
    json_ok: bool | None = None,
) -> tuple[str, str]:
    """Verdict of one run.  *json_ok*: whether the full stdout was the
    ``--check-options`` JSON (the batch runner keeps only its tail);
    ``None`` = judge from *out*."""
    text = out + err
    has_json = _check_json(out) if json_ok is None else json_ok
    if rc is None:
        return "hang", f"timeout {case.timeout}s"
    if rc < 0:
        return "crash", f"signal {-rc} ({signal.Signals(-rc).name})"
    if _TRACEBACK.search(text):
        last = [ln for ln in err.strip().splitlines() if ln.strip()][-1:] or [""]
        return "traceback", last[0][:200]
    if case.tool == "gtopt" or case.surface.startswith("gtopt"):
        if rc == 3:
            return "internal", "gtopt internal error (rc 3)"
        if rc in (0, 1, 2, 4, 5, 7, 8):
            return "ok", ""
        return "bad-rc", f"rc {rc}"
    if case.mode == "check-baseline":
        # only the required arguments: --check-options must succeed
        if rc != 0:
            last = [ln for ln in err.strip().splitlines() if ln.strip()][-1:] or [""]
            # a placeholder the option's own type refuses (a date, a list
            # of years): a harness limit, not a --check-options failure
            if rc == 2 and any(
                f"argument {flag}:" in last[0] for flag in case.value.split()
            ):
                return "ok", f"placeholder refused: {last[0][:120]}"
            return "baseline", f"rc {rc}: {last[0][:160]}"
        if not has_json:
            return "no-json", "rc 0 without the --check-options JSON"
        return "ok", ""
    if case.mode == "check" and rc == 0 and not has_json:
        return "no-json", "rc 0 without the --check-options JSON"
    if rc in (0, 1, 2):
        return "ok", ""
    return "bad-rc", f"rc {rc}"


def _check_json(out: str) -> bool:
    """*out* holds the ``{"tool": ..., "options": {...}}`` document."""
    start = out.find("{")
    if start < 0:
        return False
    try:
        doc = json.loads(out[start:])
    except ValueError:
        return False
    return isinstance(doc, dict) and isinstance(doc.get("options"), dict)


def _names_option(case: FuzzCase, out: str, err: str) -> bool:
    words = {
        case.option.lstrip("-"),
        case.option.split(".")[-1],
        case.option.split("] ")[-1],
    }
    words |= {w.replace("_", "-") for w in words} | {w.replace("-", "_") for w in words}
    text = (out + err).lower()
    return any(w.lower() in text for w in words if w)


def run_case(case: FuzzCase, workdir: Path, gtopt: Path | None) -> Outcome:
    wd = Path(tempfile.mkdtemp(prefix="c-", dir=workdir))
    for rel, text in case.files.items():
        p = wd / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text, encoding="utf-8")
    env = py_env()
    env["HOME"] = str(wd / "home")
    (wd / "home").mkdir(exist_ok=True)
    env["TMPDIR"] = str(wd)
    env.update(case.env)
    if any("\x00" in a for a in case.argv):
        return Outcome(0, "ok", 0.0, note="skipped (NUL)")
    t0 = time.monotonic()
    try:
        _limits()
        proc = subprocess.Popen(  # pylint: disable=consider-using-with
            case.argv,
            cwd=wd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            stdin=subprocess.DEVNULL,
            start_new_session=True,
        )
        try:
            out_b, err_b = proc.communicate(timeout=case.timeout)
            rc: int | None = proc.returncode
        except subprocess.TimeoutExpired:
            os.killpg(proc.pid, signal.SIGKILL)
            out_b, err_b = proc.communicate()
            rc = None
    except OSError as exc:
        return Outcome(None, "ok", 0.0, note=f"not runnable: {exc}")
    secs = time.monotonic() - t0
    out = out_b.decode("utf-8", "replace")
    err = err_b.decode("utf-8", "replace")
    verdict, note = classify(case, rc, out, err)
    names = True
    if verdict == "ok" and rc not in (0, None):
        names = _names_option(case, out, err) or _names_option(
            case, "", _gtopt_log_text(wd)
        )
    o = Outcome(rc, verdict, secs, out[-4000:], err[-4000:], note, names)
    if verdict == "ok":
        shutil.rmtree(wd, ignore_errors=True)
    else:
        o.note += f" [workdir {wd}]"
        _attach_core(wd, case, gtopt, o)
    return o


def _gtopt_log_text(wd: Path) -> str:
    texts = []
    for p in (wd / "log").glob("gtopt_*.log") if (wd / "log").exists() else []:
        texts.append(p.read_text(encoding="utf-8", errors="replace")[-4000:])
    return "\n".join(texts)


def _attach_core(wd: Path, case: FuzzCase, gtopt: Path | None, o: Outcome) -> None:
    cores = sorted(wd.glob("core*"))
    if not cores or o.verdict != "crash":
        return
    binary = case.argv[0] if case.argv[0] != PYTHON[0] else PYTHON[0]
    if gtopt and case.argv[0] == str(gtopt):
        binary = str(gtopt)
    try:
        bt = subprocess.run(
            ["gdb", binary, str(cores[0]), "-batch", "-ex", "bt"],
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
        ).stdout
        (wd / "gdb_bt.txt").write_text(bt, encoding="utf-8")
        o.note += " [bt in gdb_bt.txt]"
    except (OSError, subprocess.TimeoutExpired):
        pass


def run_py_batch(cases: list[FuzzCase], workdir: Path) -> list[Outcome]:
    """Run the py-cli cases of ONE console script in one interpreter."""
    first = cases[0]
    target, prog = first.argv[3], first.argv[4]
    tmo = int(first.timeout)
    wd = Path(tempfile.mkdtemp(prefix="b-", dir=workdir))
    (wd / "home").mkdir()
    env = py_env()
    env["HOME"] = str(wd / "home")
    env["TMPDIR"] = str(wd)
    payload = "".join(json.dumps(c.argv[5:]) + "\n" for c in cases)
    outs: list[Outcome] = []
    t0 = time.monotonic()
    try:
        cp = subprocess.run(
            [PYTHON[0], "-c", _BATCH, target, prog, str(tmo)],
            input=payload,
            capture_output=True,
            text=True,
            cwd=wd,
            env=env,
            timeout=tmo * len(cases) + 120,
            check=False,
            start_new_session=True,
        )
        lines = [json.loads(ln) for ln in cp.stdout.splitlines() if ln.startswith("{")]
    except subprocess.TimeoutExpired:
        lines = []
        cp = None
    secs = (time.monotonic() - t0) / max(1, len(cases))
    for i, c in enumerate(cases):
        if i >= len(lines):
            # the interpreter died on this case (or earlier): re-run it alone
            outs.append(run_case(c, workdir, None))
            continue
        r = lines[i]
        if r["tb"] == "HANG":
            o = Outcome(None, "hang", secs, r["out"], r["err"], f"timeout {tmo}s")
        elif r["tb"]:
            last = r["tb"].strip().splitlines()[-1][:200]
            o = Outcome(r["rc"], "traceback", secs, r["out"], r["tb"][-4000:], last)
        else:
            verdict, note = classify(
                c, r["rc"], r["out"], r["err"], json_ok=r.get("json")
            )
            o = Outcome(r["rc"], verdict, secs, r["out"], r["err"], note)
            if verdict == "ok" and r["rc"] not in (0, None):
                o.names_option = _names_option(c, r["out"], r["err"])
        outs.append(o)
    shutil.rmtree(wd, ignore_errors=True)
    return outs


def write_failure(outdir: Path, case: FuzzCase, o: Outcome) -> None:
    d = outdir / "failures" / case.key
    d.mkdir(parents=True, exist_ok=True)
    (d / "case.json").write_text(
        json.dumps({"case": asdict(case), "outcome": asdict(o)}, indent=1),
        encoding="utf-8",
    )
    lines = [
        "#!/bin/bash",
        "# options fuzz reproducer",
        "set -u",
        "ulimit -c unlimited",
        'd=$(mktemp -d -p "${TMPDIR:-$HOME/tmp}")',
        'cd "$d"',
    ]
    for rel, text in case.files.items():
        lines.append(f'mkdir -p "$(dirname {shlex.quote(rel)})"')
        lines.append(f"printf '%s' {shlex.quote(text)} > {shlex.quote(rel)}")
    lines.append(f"export PYTHONUSERBASE={shlex.quote(py_env()['PYTHONUSERBASE'])}")
    lines.append('export HOME="$d/home"; mkdir -p "$HOME"')
    lines.append(f"export PYTHONPATH={shlex.quote(str(ROOT / 'scripts'))}")
    for k, v in case.env.items():
        lines.append(f"export {k}={shlex.quote(v)}")
    lines.append(shlex.join(case.argv))
    lines.append('echo "rc=$?  (workdir $d)"')
    (d / "repro.sh").write_text("\n".join(lines) + "\n", encoding="utf-8")
    (d / "repro.sh").chmod(0o755)
    (d / "stdout.txt").write_text(o.stdout, encoding="utf-8")
    (d / "stderr.txt").write_text(o.stderr, encoding="utf-8")
    m = re.search(r"\[workdir (\S+)\]", o.note)
    if m:
        for f in Path(m.group(1)).glob("*"):
            if f.name.startswith("core") or f.name == "gdb_bt.txt":
                shutil.move(str(f), d / f.name)


# ── driver ───────────────────────────────────────────────────────────────

SURFACES = (
    "py-cli",
    "py-conf",
    "py-env",
    "gtopt-cli",
    "gtopt-set",
    "gtopt-json",
    "gtopt-conf",
    "gtopt-env",
    "combo",
)


def build_corpus(args: argparse.Namespace) -> list[FuzzCase]:
    catalog = options_catalog.load_catalog() or options_catalog.build_catalog()
    want = set(args.surfaces)
    cases: list[FuzzCase] = []
    scripts = console_scripts()
    if args.tools:
        scripts = {
            k: v for k, v in scripts.items() if any(re.search(t, k) for t in args.tools)
        }
    if want & {"py-cli"}:
        with cf.ThreadPoolExecutor(args.jobs) as ex:
            parsers = dict(
                zip(scripts, ex.map(lambda kv: introspect(*kv), scripts.items()))
            )
        missing = [s for s, p in parsers.items() if p is None]
        if missing:
            print(
                f"introspection failed (no parse_args reached): {missing}",
                file=sys.stderr,
            )
        cases += gen_py_cli(scripts, parsers)
    if "py-conf" in want:
        cases += gen_py_conf(scripts, catalog)
    if "py-env" in want:
        cases += gen_py_env(scripts, catalog)
    if args.gtopt:
        g = Path(args.gtopt).resolve()
        gens = {
            "gtopt-cli": gen_gtopt_cli,
            "gtopt-set": gen_gtopt_set,
            "gtopt-json": gen_gtopt_json,
            "gtopt-conf": gen_gtopt_conf,
            "gtopt-env": gen_gtopt_env,
        }
        for s, fn in gens.items():
            if s in want:
                cases += fn(g, catalog, args.secure)
        if "combo" in want:
            cases += gen_combo(g, args.secure)
    if args.options:
        cases = [c for c in cases if any(re.search(o, c.option) for o in args.options)]
    for c in cases:
        c.timeout = args.case_timeout
    return cases


_OUTSIDE = ("../../../../etc/passwd", "/nonexistent/dir/file", "../x", "../../x")
_PATHY = re.compile(
    r"(file|dir|directory|path|root|config|key)s?\b|_FILE$|_DIR$", re.IGNORECASE
)
_SANDBOX_MSG = re.compile(r"sandbox|outside the sandbox|refus", re.IGNORECASE)


def _load_results(path: Path) -> list[dict[str, Any]]:
    with path.open(encoding="utf-8") as fh:
        return [json.loads(line) for line in fh if line.strip()]


def secure_mode_report(normal: Path, secure: Path) -> dict[str, dict[str, Any]]:
    """Per option: what secure mode (strict loader + path sandbox) does.

    ``refused``: a value accepted in the normal run is refused in secure
    mode (or a path outside the sandbox is refused with a sandbox error);
    ``allowed``: accepted the same in both; ``allowed-outside-path``: a
    path outside the sandbox root was accepted (rc 0) -- either the
    option never opens the path on this case or it escapes the sandbox
    (a security bug to triage); ``n/a``: not exercised in secure mode."""
    by_key: dict[tuple[str, str], dict[str, list[dict[str, Any]]]] = defaultdict(
        lambda: {"normal": [], "secure": []}
    )
    for kind, path in (("normal", normal), ("secure", secure)):
        for row in _load_results(path / "results.jsonl"):
            if row["surface"].startswith(("gtopt", "combo")):
                by_key[(row["surface"], row["option"])][kind].append(row)
    out: dict[str, dict[str, Any]] = {}
    for (surface, option), runs in sorted(by_key.items()):
        sec = runs["secure"]
        if not sec:
            continue
        ok_normal = {str(r["value"]) for r in runs["normal"] if r["rc"] == 0}
        # only options that name a path: an enum / number field that
        # silently accepts "../x" is a validation gap, not a sandbox one
        outside_ok = (
            [r["value"] for r in sec if r["rc"] == 0 and str(r["value"]) in _OUTSIDE]
            if _PATHY.search(option)
            else []
        )
        refused = [
            r
            for r in sec
            if r["rc"] != 0
            and (
                str(r["value"]) in ok_normal
                or (str(r["value"]) in _OUTSIDE and _SANDBOX_MSG.search(r["message"]))
            )
        ]
        if outside_ok:
            verdict = "allowed-outside-path"
        elif refused:
            verdict = "refused"
        else:
            verdict = "allowed"
        out[f"{surface}:{option}"] = {
            "secure_mode": verdict,
            "outside_accepted": outside_ok[:3],
            "refused": [
                f"{r['value']!s:.40}: "
                f"{options_catalog.redact_host_paths(r['message']):.160}"
                for r in refused[:3]
            ],
        }
    return out


def update_catalog_secure_mode(report: dict[str, dict[str, Any]]) -> int:
    """Write ``secure_mode`` (+ evidence) into the catalogue entries the
    fuzz keys name: ``gtopt-set`` / ``gtopt-json`` -> the planning
    option, ``gtopt-cli`` / ``gtopt-conf`` / ``gtopt-env`` -> their own
    entries.  The most restrictive verdict over the surfaces wins for a
    planning option.  Returns the number of entries updated."""
    rank = {"allowed-outside-path": 3, "refused": 2, "allowed": 1}
    per_id: dict[str, dict[str, Any]] = {}
    for key, val in report.items():
        surface, option = key.split(":", 1)
        surface = "gtopt-json" if surface in ("gtopt-set", "gtopt-json") else surface
        cid = f"{surface}:gtopt:{option}"
        old = per_id.get(cid)
        if old is None or rank[val["secure_mode"]] > rank[old["secure_mode"]]:
            per_id[cid] = val
    catalog = options_catalog.load_catalog()
    if catalog is None:
        return 0
    n = 0
    for e in catalog["options"]:
        found = per_id.get(e["id"])
        if found:
            e["secure_mode"] = found["secure_mode"]
            e["secure_mode_evidence"] = {
                k: v for k, v in found.items() if k != "secure_mode" and v
            }
            n += 1
    options_catalog.save_catalog(catalog)
    return n


def _runnable(exe: str) -> bool:
    """*exe* is an executable file (a path, or a name found on PATH)."""
    path = Path(exe)
    if path.parent == Path() and not exe.startswith("."):
        found = shutil.which(exe)
        return found is not None
    return path.is_file() and os.access(path, os.X_OK)


def _default_workdir() -> Path:
    """``$GTOPT_FUZZ_WORKDIR``, else ``$TMPDIR``, else ``~/tmp``: point it
    at a local disk (on NFS the output fsyncs of a loaded host take tens
    of seconds and read as hangs)."""
    for var in ("GTOPT_FUZZ_WORKDIR", "TMPDIR"):
        if os.environ.get(var):
            return Path(os.environ[var])
    return Path.home() / "tmp"


def main(argv: list[str] | None = None) -> int:  # pylint: disable=too-many-locals
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--gtopt", help="gtopt binary (omit to skip the gtopt surfaces)")
    ap.add_argument("--surfaces", nargs="+", default=list(SURFACES), choices=SURFACES)
    ap.add_argument("--tools", nargs="+", help="regexes selecting console scripts")
    ap.add_argument("--options", nargs="+", help="regexes selecting options")
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--budget", type=int, default=0, help="max cases (0 = all)")
    ap.add_argument(
        "--time", type=float, default=0, help="wall-clock budget, s (0 = none)"
    )
    ap.add_argument(
        "-j", "--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2)
    )
    ap.add_argument("--case-timeout", type=float, default=60.0)
    ap.add_argument(
        "--secure",
        action="store_true",
        help="gtopt with --strict-loader + --sandbox-root (secure mode)",
    )
    ap.add_argument("--out", type=Path, default=Path.home() / "tmp" / "optfuzz")
    ap.add_argument(
        "--workdir",
        type=Path,
        default=_default_workdir(),
        help="local-disk directory of the per-case scratch dirs",
    )
    ap.add_argument(
        "--python",
        default=sys.executable,
        help="interpreter with the scripts/ dependencies installed",
    )
    ap.add_argument(
        "--secure-report",
        nargs=2,
        type=Path,
        metavar=("NORMAL_OUT", "SECURE_OUT"),
        help="compare a normal and a --secure run (their --out dirs), write "
        "secure_mode.json into SECURE_OUT and exit",
    )
    ap.add_argument(
        "--update-catalog",
        action="store_true",
        help="with --secure-report: write secure_mode into the catalogue",
    )
    ap.add_argument(
        "--list", action="store_true", help="print the corpus size and exit"
    )
    args = ap.parse_args(argv)
    if args.secure_report:
        normal, secure = args.secure_report
        sec_report = secure_mode_report(normal, secure)
        (secure / "secure_mode.json").write_text(
            json.dumps(sec_report, indent=1, ensure_ascii=False), encoding="utf-8"
        )
        print(json.dumps(Counter(v["secure_mode"] for v in sec_report.values())))
        if args.update_catalog:
            update_catalog_secure_mode(sec_report)
        return 0
    PYTHON[0] = args.python
    # A wrong path must fail the run: run_case() reads a Popen OSError as
    # "not runnable" (ok), so a missing binary would pass every case.
    for flag, exe in (("--gtopt", args.gtopt), ("--python", args.python)):
        if exe and not _runnable(exe):
            ap.error(f"{flag} {exe!r}: not an executable file")
    if args.jobs < 1 or args.budget < 0 or args.time < 0 or args.case_timeout <= 0:
        ap.error("--jobs >= 1, --budget >= 0, --time >= 0, --case-timeout > 0")

    cases = build_corpus(args)
    rng = random.Random(args.seed)
    rng.shuffle(cases)
    if args.budget:
        # the per-parser baselines always run (one per parser, cheap):
        # they are what catches a --check-options that never succeeds
        base = [c for c in cases if c.mode == "check-baseline"]
        rest = [c for c in cases if c.mode != "check-baseline"]
        cases = base + rest[: max(0, args.budget - len(base))]
    if args.list:
        print(json.dumps(Counter(c.surface for c in cases), indent=1))
        return 0
    args.out.mkdir(parents=True, exist_ok=True)
    # Case dirs on a LOCAL disk: on NFS the output fsyncs of a loaded host
    # take tens of seconds and read as hangs.
    args.workdir.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="optfuzz-work-", dir=args.workdir))
    deadline = time.monotonic() + args.time if args.time else None
    stats: dict[str, Counter[str]] = defaultdict(Counter)
    unnamed: list[dict[str, str]] = []
    failures = 0
    gtopt = Path(args.gtopt).resolve() if args.gtopt else None
    batches: dict[str, list[FuzzCase]] = defaultdict(list)
    singles: list[FuzzCase] = []
    for c in cases:
        if c.surface == "py-cli":
            batches[c.tool].append(c)
        else:
            singles.append(c)
    units: list[list[FuzzCase]] = [
        b[i : i + 400] for b in batches.values() for i in range(0, len(b), 400)
    ]
    units += [[c] for c in singles]
    rng.shuffle(units)

    results = (args.out / "results.jsonl").open("w", encoding="utf-8")

    def report(c: FuzzCase, o: Outcome) -> None:
        nonlocal failures
        stats[c.surface][o.verdict] += 1
        last = o.stderr.strip().splitlines()[-1:] or [""]
        results.write(
            json.dumps(
                {
                    "surface": c.surface,
                    "tool": c.tool,
                    "option": c.option,
                    "value": c.value,
                    "env": c.env,
                    "rc": o.rc,
                    "verdict": o.verdict,
                    "secure": args.secure,
                    "seconds": round(o.seconds, 3),
                    "message": last[0][:300],
                },
                ensure_ascii=False,
            )
            + "\n"
        )
        if o.verdict != "ok":
            failures += 1
            write_failure(args.out, c, o)
            print(
                f"FAIL {o.verdict:<9} {c.surface:<10} {c.tool} "
                f"{c.option}={c.value!r:.40} {o.note}",
                flush=True,
            )
        elif not o.names_option:
            last = o.stderr.strip().splitlines()[-1:] or [""]
            unnamed.append(
                {
                    "surface": c.surface,
                    "tool": c.tool,
                    "option": c.option,
                    "value": c.value,
                    "rc": str(o.rc),
                    "stderr": last[0][:200],
                }
            )

    def run_unit(unit: list[FuzzCase]) -> list[Outcome]:
        if unit[0].surface == "py-cli":
            return run_py_batch(unit, work)
        return [run_case(unit[0], work, gtopt)]

    with cf.ThreadPoolExecutor(args.jobs) as ex:
        futs = {}
        it = iter(units)

        def submit_next() -> bool:
            if deadline and time.monotonic() > deadline:
                return False
            c = next(it, None)
            if c is None:
                return False
            futs[ex.submit(run_unit, c)] = c
            return True

        for _ in range(args.jobs * 2):
            if not submit_next():
                break
        while futs:
            done, _ = cf.wait(futs, return_when=cf.FIRST_COMPLETED)
            for f in done:
                unit = futs.pop(f)
                for c, o in zip(unit, f.result(), strict=True):
                    report(c, o)
                submit_next()

    results.close()
    shutil.rmtree(work, ignore_errors=True)
    summary = {
        "seed": args.seed,
        "secure": args.secure,
        "cases": sum(sum(v.values()) for v in stats.values()),
        "per_surface": {k: dict(v) for k, v in sorted(stats.items())},
        "failures": failures,
        "errors_not_naming_option": len(unnamed),
    }
    (args.out / "summary.json").write_text(
        json.dumps(summary, indent=1), encoding="utf-8"
    )
    (args.out / "unnamed_errors.json").write_text(
        json.dumps(unnamed, indent=1), encoding="utf-8"
    )
    print(json.dumps(summary, indent=1))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
