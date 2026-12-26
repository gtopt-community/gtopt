# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/options_catalog.py: extraction and staleness."""

from __future__ import annotations

import re
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import options_catalog as oc  # pylint: disable=wrong-import-position


@pytest.fixture(scope="module", name="catalog")
def fixture_catalog() -> dict:
    return oc.build_catalog(oc.load_catalog())


def test_catalog_is_not_stale(catalog: dict) -> None:
    """The committed catalogue matches the code (line numbers aside).

    Fix: ``python tools/options_catalog.py`` and commit
    docs/options-catalog.json.zst + docs/reference/options-catalog.md."""
    committed = oc.load_catalog()
    assert committed is not None, "docs/options-catalog.json.zst missing"
    assert oc.normalized(committed) == oc.normalized(catalog), (
        "options catalogue is stale: run python tools/options_catalog.py"
    )
    md = (oc.ROOT / oc.MD_OUT).read_text(encoding="utf-8")
    assert re.sub(r":\d+", "", md) == re.sub(r":\d+", "", oc.render_md(catalog) + "\n")


def _ids(catalog: dict) -> dict[str, dict]:
    return {e["id"]: e for e in catalog["options"]}


def test_every_surface_is_extracted(catalog: dict) -> None:
    surfaces = catalog["stats"]["options"]
    for s in ("gtopt-cli", "gtopt-json", "gtopt-env", "gtopt-conf", "py-cli", "py-env"):
        assert surfaces.get(s, 0) > 0, s


def test_known_options(catalog: dict) -> None:
    ids = _ids(catalog)
    lp_only = ids["gtopt-cli:gtopt:--lp-only"]
    assert lp_only["type"] == "bool"
    assert lp_only["short"] == "-c"
    assert lp_only["source"].startswith("include/gtopt/main_options.hpp:")
    mi = ids["gtopt-json:gtopt:sddp_options.max_iterations"]
    assert mi["type"] == "int"
    assert mi["default_source"].startswith("conf:share/gtopt/gtopt-defaults.conf:")
    assert mi["default"] == "100"
    method = ids["gtopt-json:gtopt:method"]
    assert method["type"] == "enum"
    assert {"monolithic", "sddp", "cascade"} <= set(method["values"])
    assert "gtopt-env:gtopt:GTOPT_SOLVER" in ids
    assert "gtopt-conf:gtopt:[gtopt] lp-only" in ids
    threads = ids["py-cli:run_gtopt:--threads"]
    assert threads["type"] == "int"


def test_entry_schema(catalog: dict) -> None:
    keys = {
        "id", "surface", "tool", "name", "set_key", "type", "enum", "values",
        "default", "default_source", "range", "unit", "source", "help",
        "documented", "doc_default", "default_conflict", "effect",
        "effect_evidence", "secure_mode", "class", "group", "moments",
        "scope", "element_fields",
    }  # fmt: skip
    for e in catalog["options"]:
        assert keys <= set(e), e["id"]
        assert e["default_source"].split(":")[0] in ("conf", "hardcoded", "none", ""), e
        assert re.match(r"^[^:]+:\d+$", e["source"]), e["source"]


def test_enum_aliases(catalog: dict) -> None:
    bm = catalog["enums"]["BuildMode"]
    assert bm["values"] and bm["aliases"]


def test_json_option_classes(catalog: dict) -> None:
    ids = _ids(catalog)
    expected = {
        "output_directory": "cosmetic",
        "output_compression": "cosmetic",
        "solver_options.threads": "numerical",
        "sddp_options.max_iterations": "numerical",
        "model_options.demand_fail_cost": "model",
        "input_options.null_cells": "model",
        "sddp_options.api_stop_auth": "security",
        "integrity_options.manifest": "security",
    }
    for name, cls in expected.items():
        assert ids[f"gtopt-json:gtopt:{name}"]["class"] == cls, name
    for e in catalog["options"]:
        if e["surface"] == "gtopt-json":
            assert e["class"] in ("model", "numerical", "cosmetic", "security"), e["id"]


def test_class_follows_option_class_cpp() -> None:
    """A class recorded in the previous catalogue never shadows
    source/option_class.cpp (else a reclassification never makes the
    committed catalogue stale)."""
    previous = oc.load_catalog()
    assert previous is not None
    target = "gtopt-json:gtopt:model_options.demand_fail_cost"
    for e in previous["options"]:
        if e["id"] == target:
            e["class"] = "cosmetic"
    rebuilt = {e["id"]: e for e in oc.build_catalog(previous)["options"]}
    assert rebuilt[target]["class"] == "model"


def test_host_paths_are_redacted() -> None:
    """Evidence kept from the previous catalogue loses its host paths,
    also one cut short by the message limit."""
    evidence = {
        "refused": ["x: outside the sandbox root '/root/tmp/c-1'", "y: '/root/tm"],
        "count": 2,
    }
    clean = {
        "refused": ["x: outside the sandbox root '<path>'", "y: '<path>"],
        "count": 2,
    }
    assert oc.redact_host_paths(evidence) == clean
    previous = oc.build_catalog(None)
    entry = next(
        e for e in previous["options"] if e["id"] == "gtopt-json:gtopt:input_directory"
    )
    entry["secure_mode_evidence"] = evidence
    rebuilt = {e["id"]: e for e in oc.build_catalog(previous)["options"]}
    assert rebuilt[entry["id"]]["secure_mode_evidence"] == clean


def test_normalized_ignores_line_numbers() -> None:
    a = {"options": [{"source": "include/x.hpp:10"}]}
    b = {"options": [{"source": "include/x.hpp:12"}]}
    assert oc.normalized(a) == oc.normalized(b)


def test_norm_default() -> None:
    assert oc._norm_default("`true`") is True  # pylint: disable=protected-access
    assert oc._norm_default('"zstd"') == "zstd"  # pylint: disable=protected-access
    assert oc._norm_default("1e3") == 1000.0  # pylint: disable=protected-access
    assert oc._norm_default("auto") is None  # pylint: disable=protected-access
    assert oc._norm_default("a long prose default") is None  # pylint: disable=protected-access


@pytest.mark.slow
def test_cli_check_mode(tmp_path: Path) -> None:
    out = tmp_path / "cat.json"
    md = tmp_path / "cat.md"
    assert oc.main(["--json-out", str(out), "--md-out", str(md)]) == 0
    assert oc.main(["--check", "--json-out", str(out), "--md-out", str(md)]) == 0
    cat = oc.load_catalog(out)
    assert cat is not None
    cat["options"].pop()
    oc.save_catalog(cat, out)
    assert oc.main(["--check", "--json-out", str(out), "--md-out", str(md)]) == 1


def test_shared_flags_are_catalogued_per_tool(catalog: dict) -> None:
    """[regresión] ``--check-options`` (added through the constant
    ``CHECK_OPTIONS_FLAG`` by ``parse_args_checked``) and the flags of the
    shared ``add_*_argument`` helpers were missing from every tool."""
    ids = _ids(catalog)
    for tool in ("ercsv2gtopt", "ameba2gtopt", "plp2gtopt", "run_gtopt"):
        check = ids[f"py-cli:{tool}:--check-options"]
        assert check["type"] == "bool" and check["default"] is False, tool
        assert check["source"].startswith(f"scripts/{tool}/"), check["source"]
    scale = ids["py-cli:ercsv2gtopt:--scale-objective"]
    assert scale["type"] == "real" and scale["default"] == 1000.0
    assert scale["source"].startswith("scripts/ercsv2gtopt/")
    # a call-site default= wins over the helper's
    assert ids["py-cli:pbcep2gtopt:--demand-fail-cost"]["default"] is None
    assert ids["py-cli:ccucpdf2gtopt:--demand-fail-cost"]["default"] == 1000.0
