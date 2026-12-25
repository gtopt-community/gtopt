#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate a CycloneDX 1.5 SBOM (JSON) of gtopt.

The SBOM lists:

* gtopt itself (version from CMakeLists.txt, git revision when available);
* the source dependencies fetched by CPM (``CPMAddPackage`` blocks in the
  CMake files): GitHub repository, release tag and the pinned commit;
* CPM.cmake itself (version + its SHA-256 pin);
* the pinned HiGHS release (version + commit) the solver plugin is built
  against;
* the Python dependencies of the hash-pinned lock files
  (``scripts/requirements-lock.txt``, ``guiservice/requirements-lock.txt``)
  with their SHA-256 digests;
* with ``--build-dir``: the system libraries found at configure time
  (versions from ``CMakeCache.txt``) and the built binaries (``gtopt`` and
  every ``libgtopt_solver_*.so``) with their SHA-256 digests;
* for a sealed static build (``GTOPT_STATIC_BUILD=ON`` in the cache): the
  linkage (``static-pie`` or static except glibc), the built-in solver
  backends and the statically linked runtime components with their
  licences (docs/security/sealed-install.md, "Licences").

Output is deterministic for a given tree (sorted components; the timestamp
comes from ``SOURCE_DATE_EPOCH`` or ``--timestamp``, else the git commit
time), so the SBOM of a release can be regenerated and compared.

Usage::

    python tools/generate_sbom.py -o gtopt.cdx.json
    python tools/generate_sbom.py --build-dir build -o gtopt.cdx.json
    python tools/generate_sbom.py --check-pins   # every CPM dep pinned by SHA
    python tools/generate_sbom.py --check-public-urls  # ... fetchable over https
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import re
import subprocess
import sys
import uuid
from pathlib import Path
from typing import Any

REPO = Path(__file__).resolve().parent.parent

# CMake files whose CPMAddPackage blocks are release dependencies (scope
# "required") or build/test-only tools (scope "optional").
CPM_FILES: dict[str, str] = {
    "CMakeLists.txt": "required",
    "test/CMakeLists.txt": "optional",
    "cmake/tools.cmake": "optional",
    "documentation/CMakeLists.txt": "optional",
}

LOCK_FILES = ("scripts/requirements-lock.txt", "guiservice/requirements-lock.txt")

# CMakeCache.txt version variables of the system libraries gtopt links.
SYSTEM_LIBS: dict[str, tuple[str, ...]] = {
    "apache-arrow": ("Arrow_VERSION", "ARROW_VERSION"),
    "apache-parquet": ("Parquet_VERSION", "PARQUET_VERSION"),
    "boost": ("Boost_VERSION", "Boost_VERSION_STRING"),
    "coin-or-cbc": ("CBC_VERSION", "Cbc_VERSION"),
    "coin-or-clp": ("CLP_VERSION", "Clp_VERSION"),
    "highs": ("HIGHS_VERSION", "highs_VERSION"),
    "zstd": ("zstd_VERSION", "ZSTD_VERSION"),
    "lz4": ("LZ4_VERSION", "lz4_VERSION"),
    "snappy": ("Snappy_VERSION", "SNAPPY_VERSION"),
    "zlib": ("ZLIB_VERSION", "ZLIB_VERSION_STRING"),
}

# Statically linked runtime of a sealed static build: (name, SPDX licence,
# note).  The solver backends come from GTOPT_SEALED_SOLVERS; the C++
# runtime and glibc only with GTOPT_STATIC_LIBC (SEALED_STATIC_LIBC).
SEALED_STATIC_LIBC: tuple[tuple[str, str, str], ...] = (
    ("libstdc++", "GPL-3.0-or-later WITH GCC-exception-3.1", ""),
    ("libgcc", "GPL-3.0-or-later WITH GCC-exception-3.1", ""),
    ("glibc", "LGPL-2.1-or-later", "statically linked: LGPL-2.1 section 6 applies"),
)
SEALED_RUNTIME: tuple[tuple[str, str, str], ...] = (
    ("apache-arrow", "Apache-2.0", "minimal static build (tools/build_sealed_deps.sh)"),
    ("apache-parquet", "Apache-2.0", ""),
    ("apache-thrift", "Apache-2.0", "bundled by Arrow"),
    ("zstd", "BSD-3-Clause OR GPL-2.0-only", ""),
    ("lz4", "BSD-2-Clause", ""),
    ("snappy", "BSD-3-Clause", ""),
    ("zlib", "Zlib", ""),
    ("bzip2", "bzip2-1.0.6", ""),
    ("brotli", "MIT", ""),
)
SEALED_SOLVER_LICENCES: dict[str, tuple[tuple[str, str], ...]] = {
    # HiGHS with HiPO (required since gtopt 1.4.0): libhighs_extras bundles
    # METIS, AMD, QDLDL and RCM, and links the OpenBLAS it was built with.
    "highs": (
        ("highs", "MIT"),
        ("highs-hipo-metis", "Apache-2.0"),
        ("highs-hipo-amd", "BSD-3-Clause"),
        ("highs-hipo-qdldl", "Apache-2.0"),
        ("highs-hipo-rcm", "MIT"),
        ("openblas", "BSD-3-Clause"),
    ),
    "osi": (
        ("coin-or-clp", "EPL-2.0"),
        ("coin-or-cbc", "EPL-2.0"),
        ("coin-or-osi", "EPL-2.0"),
        ("coin-or-cgl", "EPL-2.0"),
        ("coin-or-coinutils", "EPL-2.0"),
        ("lapack", "BSD-3-Clause"),
        ("blas", "BSD-3-Clause"),
        ("libgfortran", "GPL-3.0-or-later WITH GCC-exception-3.1"),
    ),
    "scip": (("scip", "Apache-2.0"),),
    "cplex": (("cplex", "LicenseRef-IBM-proprietary"),),
    "gurobi": (("gurobi", "LicenseRef-Gurobi-proprietary"),),
    "mindopt": (("mindopt", "LicenseRef-MindOpt-proprietary"),),
}


# HiPO's bundled / linked components (HiGHS THIRD_PARTY_NOTICES.md; the
# OpenBLAS tag HiGHS 1.16.1 builds, commit-pinned in build_sealed_deps.sh):
# (name, version, SPDX licence, purl, vcs).
HIGHS_HIPO_COMPONENTS: tuple[tuple[str, str, str, str, str], ...] = (
    (
        "OpenBLAS",
        "0.3.30",
        "BSD-3-Clause",
        "pkg:github/openmathlib/openblas@v0.3.30",
        "https://github.com/OpenMathLib/OpenBLAS",
    ),
    ("METIS", "", "Apache-2.0", "", "https://github.com/KarypisLab/METIS"),
    (
        "AMD (SuiteSparse)",
        "",
        "BSD-3-Clause",
        "",
        "https://github.com/DrTimothyAldenDavis/SuiteSparse",
    ),
    ("QDLDL", "", "Apache-2.0", "", "https://github.com/osqp/qdldl"),
    ("RCM", "", "MIT", "", ""),
)


def _cache_on(value: str) -> bool:
    return value.strip().upper() in {"ON", "1", "TRUE", "YES", "Y"}


def sealed_build_info(cache: dict[str, str]) -> dict[str, str]:
    """Root-component properties of a sealed build (empty if not one).

    ``GTOPT_SEALED`` alone: dynamic linkage, plugins loaded only after
    verification against the signed install manifest.  ``GTOPT_STATIC_BUILD``:
    static dependencies and built-in solvers as well; with
    ``GTOPT_STATIC_LIBC`` no dynamic loader, so no external code at all.
    """
    static = _cache_on(cache.get("GTOPT_STATIC_BUILD", ""))
    if not static and not _cache_on(cache.get("GTOPT_SEALED", "")):
        return {}
    static_libc = static and _cache_on(cache.get("GTOPT_STATIC_LIBC", ""))
    solvers = (
        [s for s in cache.get("GTOPT_SEALED_SOLVERS", "").split(";") if s]
        if static
        else []
    )
    if not static:
        linkage = "dynamic"
    elif static_libc:
        linkage = "static-pie"
    else:
        linkage = "static-except-libc"
    return {
        "gtopt:sealed_build": "true",
        "gtopt:linkage": linkage,
        "gtopt:builtin_solvers": ",".join(solvers),
        "gtopt:external_code_loading": "none"
        if static_libc
        else "verified-against-signed-install-manifest",
        "gtopt:sealed_publish": "true"
        if _cache_on(cache.get("GTOPT_SEALED_PUBLISH", ""))
        else "false",
    }


def sealed_components(cache: dict[str, str]) -> list[dict[str, Any]]:
    """Statically linked components (with licences) of a sealed build."""
    info = sealed_build_info(cache)
    if not info or info["gtopt:linkage"] == "dynamic":
        return []
    entries = list(SEALED_RUNTIME)
    if info["gtopt:linkage"] == "static-pie":
        entries.extend(SEALED_STATIC_LIBC)
    for solver in filter(None, info["gtopt:builtin_solvers"].split(",")):
        for name, lic in SEALED_SOLVER_LICENCES.get(solver, ()):
            entries.append((name, lic, f"built-in solver backend '{solver}'"))
    comps = []
    for name, lic, note in entries:
        comp = _component(
            "library",
            name,
            "",
            properties={"gtopt:linkage": "static", "gtopt:note": note},
        )
        comp["bom-ref"] = f"static:{name}"
        comp["licenses"] = [{"expression": lic}]
        comps.append(comp)
    return comps


_CPM_CALL = re.compile(r"CPMAddPackage\s*\(")
_CPM_SHORT = re.compile(r'^\s*"gh:([^/#"]+)/([^#"]+)#([0-9a-fA-F]{7,40})"\s*$')


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _git(*args: str) -> str:
    try:
        out = subprocess.run(
            ["git", "-C", str(REPO), *args],
            check=True,
            capture_output=True,
            text=True,
        )
    except (OSError, subprocess.CalledProcessError):
        return ""
    return out.stdout.strip()


def gtopt_version(repo: Path = REPO) -> str:
    """``project(VERSION)`` plus ``GTOPT_VERSION_SUFFIX`` of CMakeLists.txt."""
    text = (repo / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r"project\(\s*gtopt\s+VERSION\s+([0-9.]+)", text)
    version = m.group(1) if m else "0.0.0"
    s = re.search(r'set\(GTOPT_VERSION_SUFFIX\s+"([^"]*)"\)', text)
    return version + (s.group(1) if s else "")


def _cpm_call_bodies(text: str) -> list[str]:
    """Argument text of every ``CPMAddPackage(...)`` call.

    Parentheses inside ``#`` comments and quoted strings do not count, so a
    comment such as ``# (unreleased)`` does not end the call early.
    """
    bodies: list[str] = []
    for m in _CPM_CALL.finditer(text):
        i, depth, quoted, comment = m.end(), 1, False, False
        start = i
        while i < len(text) and depth > 0:
            ch = text[i]
            if comment:
                comment = ch != "\n"
            elif quoted:
                quoted = ch != '"'
            elif ch == "#":
                comment = True
            elif ch == '"':
                quoted = True
            elif ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
            i += 1
        bodies.append(text[start : i - 1])
    return bodies


_GIT_URL_FORMS = (
    # https://host/owner/repo(.git), ssh://git@host/owner/repo(.git)
    re.compile(
        r"^(?:https?|ssh|git)://(?:[^@/]+@)?[^/]+/([^/]+)/([^/]+?)(?:\.git)?/?$"
    ),
    # scp-like git@host:owner/repo(.git)
    re.compile(r"^[^@/\s]+@[^:/\s]+:([^/]+)/([^/]+?)(?:\.git)?$"),
)


def git_url_repo_path(url: str) -> str:
    """``owner/repo`` of a git URL (https, ssh:// or scp-like), else ``""``."""
    for form in _GIT_URL_FORMS:
        m = form.match(url.strip())
        if m:
            return f"{m.group(1)}/{m.group(2)}"
    return ""


# Owners of the PRIVATE development repositories: a CPM dependency there
# cannot be fetched by a public checkout (the gtopt-lu-dev pin, 2026-12).
PRIVATE_REPO_OWNERS = frozenset({"marcelomatus"})


def non_public_cpm_dependency(dep: dict[str, str]) -> str:
    """Why a parsed CPM dependency is not publicly fetchable ("" when it is).

    A public checkout must fetch every dependency anonymously: only
    ``https://`` URLs, never ``git@`` / ``ssh://`` (needs a key), and
    never a repository of the private development owner or a ``-dev``
    repository.
    """
    url = dep.get("url", "")
    owner, _, name = dep.get("repo", "").partition("/")
    if url and not url.startswith("https://"):
        return f"not an anonymous https URL: {url}"
    if owner.lower() in PRIVATE_REPO_OWNERS or name.lower().endswith("-dev"):
        return f"private repository: {dep.get('repo')}"
    return ""


def non_public_cpm_dependencies(repo: Path = REPO) -> list[str]:
    """CPM dependencies a public checkout could not fetch (see above)."""
    bad: list[str] = []
    for rel in CPM_FILES:
        path = repo / rel
        if not path.is_file():
            continue
        for dep in parse_cpm_blocks(path.read_text(encoding="utf-8")):
            why = non_public_cpm_dependency(dep)
            if why:
                bad.append(f"{rel}: {dep['name']}: {why}")
    return bad


def parse_cpm_blocks(text: str) -> list[dict[str, str]]:
    """Return ``{name, repo, version, commit}`` per CPMAddPackage call.

    Both the keyword form (``NAME`` / ``GITHUB_REPOSITORY`` or
    ``GIT_REPOSITORY`` / ``VERSION`` / ``GIT_TAG <sha> # vX``) and the short
    ``"gh:owner/repo#sha"`` form are understood.  ``GIT_REPOSITORY`` takes
    ``https://host/owner/repo[.git]``, ``ssh://git@host/owner/repo`` and
    ``git@host:owner/repo[.git]``; ``url`` keeps the URL as written (the
    public-URL check reads it).  Local ``SOURCE_DIR`` packages (gtopt
    itself) are skipped.
    """
    out: list[dict[str, str]] = []
    for block in _cpm_call_bodies(text):
        if "SOURCE_DIR" in block:
            continue
        short = _CPM_SHORT.match(block)
        if short:
            owner, name, commit = short.groups()
            out.append(
                {
                    "name": name,
                    "repo": f"{owner}/{name}",
                    "version": "",
                    "commit": commit.lower(),
                    "url": f"https://github.com/{owner}/{name}",
                }
            )
            continue
        fields: dict[str, str] = {}
        tag_comment = ""
        for line in block.splitlines():
            code, _, comment = line.partition("#")
            parts = code.split()
            if len(parts) >= 2 and parts[0] in {
                "NAME",
                "GITHUB_REPOSITORY",
                "GIT_REPOSITORY",
                "VERSION",
                "GIT_TAG",
            }:
                fields[parts[0]] = parts[1].strip('"')
                if parts[0] == "GIT_TAG" and comment.strip():
                    tag_comment = comment.strip().split()[0]
        if "GITHUB_REPOSITORY" in fields:
            repo_path = fields["GITHUB_REPOSITORY"]
            url = f"https://github.com/{repo_path}"
        elif "GIT_REPOSITORY" in fields:
            url = fields["GIT_REPOSITORY"]
            repo_path = git_url_repo_path(url)
            if not repo_path:
                continue
        else:
            continue
        commit = fields.get("GIT_TAG", "")
        version = fields.get("VERSION", "") or tag_comment.lstrip("v")
        out.append(
            {
                "name": fields.get("NAME", repo_path.split("/")[1]),
                "repo": repo_path,
                "url": url,
                "version": version,
                "commit": commit.lower()
                if re.fullmatch(r"[0-9a-fA-F]{40}", commit)
                else "",
                "tag": "" if re.fullmatch(r"[0-9a-fA-F]{40}", commit) else commit,
            }
        )
    return out


def parse_lock_file(text: str) -> list[dict[str, Any]]:
    """``name==version`` entries of a pip-compile / uv lock with hashes."""
    entries: list[dict[str, Any]] = []
    current: dict[str, Any] | None = None
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        m = re.match(r"^([A-Za-z0-9_.\-\[\]]+)==([^\s;\\]+)", line)
        if m:
            name = re.sub(r"\[.*\]", "", m.group(1)).lower()
            current = {"name": name, "version": m.group(2), "hashes": []}
            entries.append(current)
        for h in re.findall(r"--hash=sha256:([0-9a-f]{64})", line):
            if current is not None:
                current["hashes"].append(h)
    return entries


def unpinned_cpm_dependencies(repo: Path = REPO) -> list[str]:
    """CPM dependencies not pinned by a full 40-hex commit SHA."""
    bad: list[str] = []
    for rel in CPM_FILES:
        path = repo / rel
        if not path.is_file():
            continue
        for dep in parse_cpm_blocks(path.read_text(encoding="utf-8")):
            if not dep["commit"]:
                bad.append(f"{rel}: {dep['repo']} ({dep.get('tag') or 'no GIT_TAG'})")
    return bad


def read_cmake_cache(build_dir: Path) -> dict[str, str]:
    cache = build_dir / "CMakeCache.txt"
    values: dict[str, str] = {}
    if not cache.is_file():
        return values
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        m = re.match(r"^([A-Za-z0-9_]+):[A-Z]+=(.*)$", line)
        if m:
            values[m.group(1)] = m.group(2)
    return values


def read_highs_pin(repo: Path = REPO) -> dict[str, str]:
    """KEY=VALUE pairs of tools/highs_pin.sh (the one HiGHS pin)."""
    path = repo / "tools" / "highs_pin.sh"
    if not path.is_file():
        return {}
    pairs: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        hit = re.fullmatch(r"([A-Z][A-Z0-9_]*)=(\S+)", line.strip())
        if hit:
            pairs[hit.group(1)] = hit.group(2)
    return pairs


def _component(
    ctype: str,
    name: str,
    version: str,
    *,
    purl: str = "",
    scope: str = "required",
    hashes: list[tuple[str, str]] | None = None,
    vcs: str = "",
    properties: dict[str, str] | None = None,
) -> dict[str, Any]:
    comp: dict[str, Any] = {
        "type": ctype,
        "name": name,
        "version": version or "unknown",
        "scope": scope,
    }
    if purl:
        comp["purl"] = purl
        comp["bom-ref"] = purl
    else:
        comp["bom-ref"] = f"{ctype}:{name}@{version or 'unknown'}"
    if hashes:
        comp["hashes"] = [{"alg": a, "content": c} for a, c in hashes]
    if vcs:
        comp["externalReferences"] = [{"type": "vcs", "url": vcs}]
    if properties:
        comp["properties"] = [
            {"name": k, "value": v} for k, v in sorted(properties.items()) if v
        ]
    return comp


def collect_components(
    repo: Path = REPO, build_dir: Path | None = None
) -> list[dict[str, Any]]:
    comps: list[dict[str, Any]] = []

    for rel, scope in CPM_FILES.items():
        path = repo / rel
        if not path.is_file():
            continue
        for dep in parse_cpm_blocks(path.read_text(encoding="utf-8")):
            ref = dep["commit"] or dep.get("tag", "")
            comps.append(
                _component(
                    "library",
                    dep["name"],
                    dep["version"] or ref,
                    purl=f"pkg:github/{dep['repo'].lower()}@{ref}",
                    scope=scope,
                    vcs=dep.get("url") or f"https://github.com/{dep['repo']}",
                    properties={
                        "gtopt:git_commit": dep["commit"],
                        "gtopt:declared_in": rel,
                    },
                )
            )

    cpm = repo / "cmake/CPM.cmake"
    if cpm.is_file():
        text = cpm.read_text(encoding="utf-8")
        ver = re.search(r"set\(CPM_DOWNLOAD_VERSION\s+([0-9.]+)\)", text)
        sha = re.search(r'set\(CPM_HASH_SUM\s+"([0-9a-f]{64})"\)', text)
        if ver:
            comps.append(
                _component(
                    "library",
                    "CPM.cmake",
                    ver.group(1),
                    purl=f"pkg:github/cpm-cmake/cpm.cmake@v{ver.group(1)}",
                    scope="optional",
                    hashes=[("SHA-256", sha.group(1))] if sha else None,
                    vcs="https://github.com/cpm-cmake/CPM.cmake",
                )
            )

    pin = read_highs_pin(repo)
    if pin.get("HIGHS_FORK_TAG"):
        version = pin.get("HIGHS_PIN_VERSION", "")
        fork_tag = pin["HIGHS_FORK_TAG"]
        fork_url = pin.get("HIGHS_FORK_URL", "").removesuffix(".git")
        up_url = pin.get("HIGHS_UPSTREAM_URL", "").removesuffix(".git")
        up_tag = pin.get("HIGHS_UPSTREAM_TAG", "")
        comp = _component(
            "library",
            "HiGHS-dse",
            fork_tag,
            purl=f"pkg:github/gtopt-community/highs-dse@{fork_tag}",
            vcs=fork_url,
            properties={
                "gtopt:git_commit": pin.get("HIGHS_FORK_COMMIT", ""),
                "gtopt:upstream": f"{up_url} {up_tag}".strip(),
                "gtopt:upstream_commit": pin.get("HIGHS_UPSTREAM_COMMIT", ""),
                "gtopt:note": (
                    "the HiGHS the release ships: the gtopt fork of HiGHS "
                    f"{version} (DSE weight carry-over, MIP user interrupt "
                    "forwarded to the inner LP solves), built with HiPO"
                ),
            },
        )
        comp["group"] = "gtopt-community"
        comp["licenses"] = [{"expression": "MIT"}]
        if up_tag:
            comp["pedigree"] = {
                "ancestors": [
                    _component(
                        "library",
                        "HiGHS",
                        up_tag.removeprefix("v"),
                        purl=f"pkg:github/ergo-code/highs@{up_tag}",
                        vcs=up_url,
                        properties={
                            "gtopt:git_commit": pin.get("HIGHS_UPSTREAM_COMMIT", "")
                        },
                    )
                ]
            }
        comps.append(comp)
        # HiPO (required since gtopt 1.4.0): what HiGHS's libhighs_extras
        # bundles, and the OpenBLAS it links; shipped next to libhighs
        # (release.yml, the sealed package).
        for name, hipo_ver, lic, purl, vcs in HIGHS_HIPO_COMPONENTS:
            hipo = _component(
                "library",
                name,
                hipo_ver,
                purl=purl,
                vcs=vcs,
                properties={
                    "gtopt:note": f"{fork_tag} HiPO (libhighs_extras)",
                },
            )
            hipo["licenses"] = [{"expression": lic}]
            comps.append(hipo)

    for rel in LOCK_FILES:
        path = repo / rel
        if not path.is_file():
            continue
        for entry in parse_lock_file(path.read_text(encoding="utf-8")):
            comps.append(
                _component(
                    "library",
                    entry["name"],
                    entry["version"],
                    purl=f"pkg:pypi/{entry['name']}@{entry['version']}",
                    hashes=[("SHA-256", h) for h in sorted(entry["hashes"])],
                    properties={"gtopt:declared_in": rel},
                )
            )

    if build_dir is not None:
        cache = read_cmake_cache(build_dir)
        for lib, keys in SYSTEM_LIBS.items():
            version = next((cache[k] for k in keys if cache.get(k)), "")
            if version:
                comps.append(
                    _component(
                        "library",
                        lib,
                        version,
                        properties={"gtopt:source": "system (CMakeCache.txt)"},
                    )
                )
        comps += sealed_components(cache)
        binaries = [build_dir / "standalone" / "gtopt"]
        binaries += sorted(build_dir.rglob("libgtopt_solver_*.so"))
        seen: set[str] = set()
        for b in binaries:
            if not b.is_file() or b.name in seen:
                continue
            seen.add(b.name)
            comps.append(
                _component(
                    "file",
                    b.name,
                    gtopt_version(repo),
                    hashes=[("SHA-256", _sha256_file(b))],
                )
            )

    # De-duplicate by bom-ref (a package declared twice) and sort.
    unique: dict[str, dict[str, Any]] = {}
    for c in comps:
        unique.setdefault(c["bom-ref"], c)
    return sorted(unique.values(), key=lambda c: (c["type"], c["name"].lower()))


def build_sbom(
    repo: Path = REPO,
    build_dir: Path | None = None,
    timestamp: str | None = None,
) -> dict[str, Any]:
    version = gtopt_version(repo)
    revision = _git("rev-parse", "HEAD")
    if timestamp is None:
        epoch = os.environ.get("SOURCE_DATE_EPOCH") or _git("log", "-1", "--format=%ct")
        when = (
            dt.datetime.fromtimestamp(int(epoch), tz=dt.UTC)
            if epoch.isdigit()
            else dt.datetime(1970, 1, 1, tzinfo=dt.UTC)
        )
        timestamp = when.strftime("%Y-%m-%dT%H:%M:%SZ")
    components = collect_components(repo, build_dir)
    sealed = sealed_build_info(read_cmake_cache(build_dir)) if build_dir else {}
    # Deterministic serial number: a UUID5 of the content.
    seed = json.dumps([version, revision, components], sort_keys=True)
    serial = uuid.uuid5(uuid.NAMESPACE_URL, "gtopt-sbom:" + seed)
    root = _component(
        "application",
        "gtopt",
        version,
        purl=f"pkg:github/gtopt-community/gtopt@{revision or version}",
        vcs="https://github.com/gtopt-community/gtopt",
        properties={"gtopt:git_commit": revision, **sealed},
    )
    return {
        "bomFormat": "CycloneDX",
        "specVersion": "1.5",
        "serialNumber": f"urn:uuid:{serial}",
        "version": 1,
        "metadata": {
            "timestamp": timestamp,
            "tools": {
                "components": [
                    {
                        "type": "application",
                        "name": "gtopt tools/generate_sbom.py",
                        "version": version,
                    }
                ]
            },
            "component": root,
            "licenses": [
                {"expression": "AGPL-3.0-or-later OR LicenseRef-gtopt-commercial"}
            ],
        },
        "components": components,
        "dependencies": [
            {
                "ref": root["bom-ref"],
                "dependsOn": [c["bom-ref"] for c in components],
            }
        ],
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n", maxsplit=1)[0])
    parser.add_argument("-o", "--output", type=Path, help="output file (stdout)")
    parser.add_argument(
        "--build-dir",
        type=Path,
        help="build directory: add system library versions and binary hashes",
    )
    parser.add_argument("--timestamp", help="ISO-8601 metadata timestamp")
    parser.add_argument(
        "--check-pins",
        action="store_true",
        help="only check that every CPM dependency is pinned by commit SHA",
    )
    parser.add_argument(
        "--check-public-urls",
        action="store_true",
        help="only check that every CPM dependency is fetchable anonymously "
        "over https (no git@ / ssh, no private repository)",
    )
    parser.add_argument(
        "--warn",
        action="store_true",
        help="with --check-public-urls: report but exit 0 (pre-commit, dev CI)",
    )
    parser.add_argument(
        "--required-cpm-names",
        action="store_true",
        help="print the CPM names of the dependencies compiled into the "
        "shipped binary (CMakeLists.txt), one per line",
    )
    args = parser.parse_args(argv)
    if args.required_cpm_names:
        for rel, scope in CPM_FILES.items():
            path = REPO / rel
            if scope != "required" or not path.is_file():
                continue
            for dep in parse_cpm_blocks(path.read_text(encoding="utf-8")):
                print(dep["name"])
        return 0
    if args.check_public_urls:
        bad = non_public_cpm_dependencies(REPO)
        for line in bad:
            print(f"not publicly fetchable: {line}", file=sys.stderr)
        return 1 if bad and not args.warn else 0
    if args.check_pins:
        bad = unpinned_cpm_dependencies(REPO)
        for line in bad:
            print(f"not pinned by commit: {line}", file=sys.stderr)
        return 1 if bad else 0
    sbom = build_sbom(REPO, args.build_dir, args.timestamp)
    text = json.dumps(sbom, indent=2, sort_keys=False) + "\n"
    if args.output:
        args.output.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
