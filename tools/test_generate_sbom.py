# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/generate_sbom.py."""

from __future__ import annotations

import importlib.util
import json
import sys
from pathlib import Path

import pytest

_PATH = Path(__file__).resolve().parent / "generate_sbom.py"
_SPEC = importlib.util.spec_from_file_location("generate_sbom", _PATH)
assert _SPEC is not None and _SPEC.loader is not None
sbom = importlib.util.module_from_spec(_SPEC)
sys.modules["generate_sbom"] = sbom
_SPEC.loader.exec_module(sbom)

SHA_A = "a" * 40


def test_parse_cpm_keyword_form_with_parenthesised_comment() -> None:
    text = f"""
CPMAddPackage(
  NAME foo
  GITHUB_REPOSITORY owner/foo
  # Pin a tag (never master): see the note (2026-11)
  GIT_TAG {SHA_A} # v1.2.3
  OPTIONS "X (y)"
)
CPMAddPackage(NAME gtopt SOURCE_DIR "${{CMAKE_CURRENT_LIST_DIR}}/..")
"""
    deps = sbom.parse_cpm_blocks(text)
    assert len(deps) == 1
    assert deps[0]["name"] == "foo"
    assert deps[0]["repo"] == "owner/foo"
    assert deps[0]["version"] == "1.2.3"
    assert deps[0]["commit"] == SHA_A


def test_parse_cpm_short_form_and_tag_pin() -> None:
    text = (
        f'CPMAddPackage("gh:Owner/bar#{SHA_A.upper()}")\n'
        "CPMAddPackage(\n  NAME baz\n  GITHUB_REPOSITORY o/baz\n"
        "  VERSION 2.0\n  GIT_TAG v2.0\n)\n"
    )
    deps = sbom.parse_cpm_blocks(text)
    assert deps[0] == {
        "name": "bar",
        "repo": "Owner/bar",
        "version": "",
        "commit": SHA_A,
    }
    assert deps[1]["commit"] == ""
    assert deps[1]["tag"] == "v2.0"
    assert deps[1]["version"] == "2.0"


def test_parse_lock_file() -> None:
    text = (
        "# header\n"
        "foo[extra]==1.0 \\\n"
        "    --hash=sha256:" + "1" * 64 + " \\\n"
        "    --hash=sha256:" + "2" * 64 + "\n"
        "    # via bar\n"
        "Bar==2.1 ; python_version >= '3.10' \\\n"
        "    --hash=sha256:" + "3" * 64 + "\n"
    )
    entries = sbom.parse_lock_file(text)
    assert [(e["name"], e["version"]) for e in entries] == [
        ("foo", "1.0"),
        ("bar", "2.1"),
    ]
    assert entries[0]["hashes"] == ["1" * 64, "2" * 64]


def test_repository_cpm_dependencies_are_pinned_by_commit() -> None:
    assert sbom.unpinned_cpm_dependencies() == []


def test_unpinned_dependency_is_reported(tmp_path: Path) -> None:
    (tmp_path / "CMakeLists.txt").write_text(
        "CPMAddPackage(\n  NAME x\n  GITHUB_REPOSITORY o/x\n  GIT_TAG v1\n)\n",
        encoding="utf-8",
    )
    assert sbom.unpinned_cpm_dependencies(tmp_path) == ["CMakeLists.txt: o/x (v1)"]


def test_build_sbom_is_cyclonedx_and_deterministic(tmp_path: Path) -> None:
    build = tmp_path / "build"
    (build / "standalone").mkdir(parents=True)
    (build / "standalone" / "gtopt").write_bytes(b"binary")
    (build / "plugins").mkdir()
    (build / "plugins" / "libgtopt_solver_highs.so").write_bytes(b"plugin")
    (build / "CMakeCache.txt").write_text(
        "Arrow_VERSION:STRING=23.0.1\nZLIB_VERSION:STRING=1.3\n", encoding="utf-8"
    )
    a = sbom.build_sbom(build_dir=build, timestamp="2026-01-01T00:00:00Z")
    b = sbom.build_sbom(build_dir=build, timestamp="2026-01-01T00:00:00Z")
    assert a == b
    assert a["bomFormat"] == "CycloneDX"
    assert a["specVersion"] == "1.5"
    assert a["metadata"]["component"]["name"] == "gtopt"
    names = {c["name"]: c for c in a["components"]}
    assert "spdlog" in names
    assert names["spdlog"]["purl"].startswith("pkg:github/gabime/spdlog@")
    assert "HiGHS" in names
    # HiPO (required since 1.4.0): the bundled / linked components.
    lic = {
        k: v["licenses"][0]["expression"] for k, v in names.items() if "licenses" in v
    }
    assert lic["OpenBLAS"] == "BSD-3-Clause"
    assert lic["METIS"] == "Apache-2.0"
    assert lic["AMD (SuiteSparse)"] == "BSD-3-Clause"
    assert names["apache-arrow"]["version"] == "23.0.1"
    plugin = names["libgtopt_solver_highs.so"]
    assert plugin["type"] == "file"
    assert plugin["hashes"][0]["alg"] == "SHA-256"
    refs = {c["bom-ref"] for c in a["components"]}
    assert set(a["dependencies"][0]["dependsOn"]) == refs
    json.dumps(a)  # serialisable


def test_main_writes_file_and_check_pins(tmp_path: Path) -> None:
    out = tmp_path / "sbom.json"
    assert sbom.main(["-o", str(out), "--timestamp", "2026-01-01T00:00:00Z"]) == 0
    assert json.loads(out.read_text(encoding="utf-8"))["bomFormat"] == "CycloneDX"
    assert sbom.main(["--check-pins"]) == 0


@pytest.mark.parametrize("epoch", ["0", "1700000000"])
def test_source_date_epoch(monkeypatch: pytest.MonkeyPatch, epoch: str) -> None:
    monkeypatch.setenv("SOURCE_DATE_EPOCH", epoch)
    ts = sbom.build_sbom()["metadata"]["timestamp"]
    assert ts.endswith("Z")
    assert ts.startswith("1970" if epoch == "0" else "2023")


def _cache(tmp_path: Path, **values: str) -> Path:
    lines = [f"{k}:STRING={v}" for k, v in values.items()]
    (tmp_path / "CMakeCache.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return tmp_path


def test_sealed_build_properties_and_licences(tmp_path: Path) -> None:
    build = _cache(
        tmp_path,
        GTOPT_STATIC_BUILD="ON",
        GTOPT_STATIC_LIBC="ON",
        GTOPT_SEALED_SOLVERS="highs;osi",
    )
    doc = sbom.build_sbom(build_dir=build, timestamp="2026-01-01T00:00:00Z")
    props = {p["name"]: p["value"] for p in doc["metadata"]["component"]["properties"]}
    assert props["gtopt:linkage"] == "static-pie"
    assert props["gtopt:builtin_solvers"] == "highs,osi"
    assert props["gtopt:external_code_loading"] == "none"
    assert props["gtopt:sealed_publish"] == "false"
    static = {
        c["name"]: c["licenses"][0]["expression"]
        for c in doc["components"]
        if c["bom-ref"].startswith("static:")
    }
    assert static["glibc"] == "LGPL-2.1-or-later"
    assert static["coin-or-clp"] == "EPL-2.0" and static["highs"] == "MIT"
    assert static["openblas"] == "BSD-3-Clause"
    assert static["highs-hipo-metis"] == "Apache-2.0"
    assert static["highs-hipo-amd"] == "BSD-3-Clause"
    assert not any("proprietary" in lic for lic in static.values())


def test_sealed_build_without_libc_and_with_publish() -> None:
    cache = {
        "GTOPT_STATIC_BUILD": "ON",
        "GTOPT_STATIC_LIBC": "OFF",
        "GTOPT_SEALED_SOLVERS": "highs;cplex",
        "GTOPT_SEALED_PUBLISH": "ON",
    }
    info = sbom.sealed_build_info(cache)
    assert info["gtopt:linkage"] == "static-except-libc"
    assert info["gtopt:sealed_publish"] == "true"
    assert info["gtopt:external_code_loading"].startswith("verified")
    names = {c["name"]: c for c in sbom.sealed_components(cache)}
    assert "glibc" not in names and "libstdc++" not in names
    assert names["cplex"]["licenses"][0]["expression"].startswith("LicenseRef-")


def test_sealed_dynamic_build() -> None:
    cache = {"GTOPT_SEALED": "ON", "GTOPT_SEALED_SOLVERS": "highs;osi"}
    info = sbom.sealed_build_info(cache)
    assert info["gtopt:linkage"] == "dynamic"
    assert info["gtopt:builtin_solvers"] == ""
    assert info["gtopt:external_code_loading"].startswith("verified")
    assert sbom.sealed_components(cache) == []


def test_default_build_has_no_sealed_entries(tmp_path: Path) -> None:
    assert sbom.sealed_build_info({}) == {}
    assert sbom.sealed_build_info({"GTOPT_SEALED": "OFF"}) == {}
    assert sbom.sealed_components({"GTOPT_STATIC_BUILD": "OFF"}) == []
    build = _cache(tmp_path, GTOPT_STATIC_BUILD="OFF")
    doc = sbom.build_sbom(build_dir=build, timestamp="2026-01-01T00:00:00Z")
    props = {p["name"] for p in doc["metadata"]["component"]["properties"]}
    assert "gtopt:linkage" not in props
