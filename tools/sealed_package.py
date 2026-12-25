# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Policy checks of the sealed gtopt package (tools/package_sealed_release.sh).

The package holds every plugin the build produced (solver, NLP and
sparse-LU), the libraries they need, and nothing that the signed install
manifest does not list (docs/security/sealed-install.md, "Published
variants" and "Building at the site").

Subcommands (one result per line on stdout; exit 1 = policy violation):

  plugins DIR            plugin files in DIR (sorted)
  targets DIR            their CMake target names (libgtopt_x.so -> gtopt_x)
  deps PLUGIN...         libraries the plugins load that the package must
                         carry: "<soname>\\t<path>" (from ldd; the C/C++
                         runtime and glibc are left to the system), plus
                         the libraries they dlopen() by name next to
                         themselves (libhighs -> libhighs_extras.so, HiPO)
  hipo-libs LIBDIR       HiGHS files the release ships next to the plugin:
                         libhighs.so.1, libhighs_extras.so (HiPO) and the
                         OpenBLAS it links from LIBDIR ("<name>\\t<real
                         path>", symlinks resolved on both sides)
  publish-check PREFIX   proprietary / unpublished plugins or libraries
                         in an install tree marked for publication
  unlisted PREFIX        files under bin/ and lib/ that the install
                         manifest does not list (build-id sidecars aside)
  solvers                LP solver names of `gtopt --solvers` (stdin)
  ensure-solver BUILD --highs-prefix DIR [--no-fetch-highs] [--highs-src S]
                         minimum contents: when BUILD produced no LP solver
                         plugin, build the pinned HiGHS (build_sealed_deps.sh
                         --highs-only) and its plugin -- the only extra
                         build the package path ever does
  lu-check [--expect NAME]...
                         `gtopt --list-linear-solvers` (stdin) reports the
                         built-in sparse LU and every expected backend
                         available
  highs-check PREFIX [--allow-no-hipo]
                         a packaged HiGHS (the HiGHS solver plugin in
                         PREFIX/lib/gtopt/plugins) is the pinned gtopt fork
                         of tools/highs_pin.sh -- the githash the library
                         reports (Highs_githash) names HIGHS_FORK_COMMIT or
                         is HIGHS_FORK_TAG, as `build_highs_hipo.sh --check
                         --fork pinned` in release.yml -- and ships HiPO
                         (libhighs_extras.so next to it; --allow-no-hipo
                         turns that one into a warning)
"""

from __future__ import annotations

import argparse
import fnmatch
import json
import re
import subprocess
import sys
from collections.abc import Callable, Sequence
from pathlib import Path

HERE = Path(__file__).resolve().parent

PLUGIN_PATTERNS = (
    "libgtopt_solver_*.so",
    "libgtopt_nlp_*.so",
    "libgtopt_sparse_lu_*.so",
)

# Plugins that may never be part of a published (redistributed) package:
# proprietary solvers, cuOpt (its CUDA runtime is under the NVIDIA EULA)
# and SCIP (owner decision for 1.3.0: LGPL parts not reviewed).
PROPRIETARY_PLUGINS = ("cplex", "gurobi", "mindopt", "cuopt")
UNPUBLISHED_PLUGINS = ("scip",)
# Library name prefixes of vendor libraries never redistributed.
PROPRIETARY_LIBS = (
    "libcplex",
    "libgurobi",
    "libmindopt",
    "libcuopt",
    "libcuda",
    "libcudart",
    "libcublas",
    "libcusparse",
    "libcusolver",
    "libnvJitLink",
)
# Left to the system loader (glibc, the C++ runtime): never copied.
SYSTEM_RUNTIME = re.compile(
    r"^(linux-vdso|linux-gate|ld-linux[-\w.]*|libc|libm|libmvec|libdl|"
    r"libpthread|librt|libutil|libresolv|libstdc\+\+|libgcc_s)\.so"
)
_LDD_LINE = re.compile(r"^\s*(\S+)\s+=>\s+(\S+)\s+\(0x[0-9a-fA-F]+\)\s*$")


def discover_plugins(plugin_dir: Path) -> list[Path]:
    """Every plugin file (solver, NLP, sparse LU) in *plugin_dir*."""
    if not plugin_dir.is_dir():
        return []
    return sorted(
        p
        for p in plugin_dir.iterdir()
        if p.is_file()
        and not p.is_symlink()
        and any(fnmatch.fnmatch(p.name, pat) for pat in PLUGIN_PATTERNS)
    )


def target_of(plugin: Path) -> str:
    """CMake target of a plugin file: ``libgtopt_solver_highs.so`` -> name."""
    name = plugin.name
    return name.removeprefix("lib").removesuffix(".so")


def backend_of(name: str) -> str:
    """Backend id of a plugin file name (``highs``, ``ipopt``, ``klu``)."""
    stem = name.removeprefix("lib").removesuffix(".so")
    for kind in ("gtopt_solver_", "gtopt_nlp_", "gtopt_sparse_lu_"):
        if stem.startswith(kind):
            return stem.removeprefix(kind)
    return stem


def parse_ldd(text: str) -> list[tuple[str, str]]:
    """``(soname, path)`` of every resolved line of ``ldd`` output."""
    out = []
    for line in text.splitlines():
        m = _LDD_LINE.match(line)
        if m and m.group(2).startswith("/"):
            out.append((m.group(1), m.group(2)))
    return out


def dependency_libs(ldd_outputs: list[str]) -> list[tuple[str, str]]:
    """Libraries to package: every resolved dependency except the runtime.

    Raises ValueError on an unresolved dependency ("not found").
    """
    seen: dict[str, str] = {}
    for text in ldd_outputs:
        missing = [ln.strip() for ln in text.splitlines() if "not found" in ln]
        if missing:
            raise ValueError("unresolved plugin dependency: " + "; ".join(missing))
        for soname, path in parse_ldd(text):
            if SYSTEM_RUNTIME.match(soname) or soname.startswith("libgtopt_"):
                continue
            seen.setdefault(soname, path)
    return sorted(seen.items())


# OpenBLAS's run-time settings, in libhighs_extras.so only when OpenBLAS
# is linked into it (HiPO); the stub of a HiGHS without HiPO has none.
OPENBLAS_MARKER = b"OPENBLAS_NUM_THREADS"

# Libraries a packaged library dlopen()s by name from its own directory
# (no DT_NEEDED, so ldd never lists them): libhighs loads HiPO's
# libhighs_extras.so (gtopt 1.4.0 requires HiPO).
DLOPEN_COMPANIONS: dict[str, tuple[str, ...]] = {
    "libhighs.so": ("libhighs_extras.so",),
}


def companion_libs(
    libs: list[tuple[str, str]], ldd: Callable[[str], str]
) -> list[tuple[str, str]]:
    """``libs`` plus the dlopen companions next to them and their deps.

    A companion is taken from the directory of the library that loads it
    (that is where HiGHS looks); its own dependencies come from ``ldd``.
    """
    seen = dict(libs)
    for soname, path in libs:
        for prefix, names in DLOPEN_COMPANIONS.items():
            if not soname.startswith(prefix):
                continue
            for name in names:
                comp = Path(path).resolve().parent / name
                if name in seen or not comp.exists():
                    continue
                seen[name] = str(comp)
                for dep, dep_path in dependency_libs([ldd(str(comp))]):
                    seen.setdefault(dep, dep_path)
    return sorted(seen.items())


def hipo_stage_libs(libdir: Path, ldd: Callable[[str], str]) -> list[tuple[str, str]]:
    """Files to ship next to the HiGHS plugin: ``(name, real path)``.

    ``libhighs.so.1`` and ``libhighs_extras.so`` (HiPO, dlopen()ed by
    libhighs from its own directory, with OpenBLAS linked in privately by
    tools/build_highs_hipo.sh), plus any other library libhighs_extras
    needs from the same HiGHS lib dir.  Paths are compared after resolving
    symlinks: ldd prints real paths, and a HiGHS prefix may sit behind a
    symlink (``~/opt`` -> another disk).
    Raises ValueError when a file is missing, when libhighs_extras holds
    no OpenBLAS (the stub of a HiGHS built without HiPO), or when it needs
    a shared ``libopenblas``: that soname clashes with the distro OpenBLAS
    (the system liblapack.so.3 of the CLP/CBC plugin then fails to load
    after HiGHS).
    """
    real = libdir.resolve()
    out: list[tuple[str, str]] = []
    for name in ("libhighs.so.1", "libhighs_extras.so"):
        path = real / name
        if not path.exists():
            raise ValueError(f"{libdir}/{name} missing (HiGHS built without HiPO?)")
        out.append((name, str(path.resolve())))
    extras = real / "libhighs_extras.so"
    all_deps = dependency_libs([ldd(str(extras))])
    if any(soname.startswith("libopenblas") for soname, _ in all_deps):
        raise ValueError(
            f"{libdir}/libhighs_extras.so needs a shared libopenblas, which "
            "clashes with the distro OpenBLAS: rebuild HiGHS with "
            "tools/build_highs_hipo.sh (OpenBLAS linked in)"
        )
    if OPENBLAS_MARKER not in extras.read_bytes():
        raise ValueError(f"{libdir}/libhighs_extras.so holds no OpenBLAS (no HiPO)")
    deps = []
    for soname, dep in all_deps:
        dep_real = Path(dep).resolve()
        if dep_real.is_relative_to(real):
            deps.append((soname, str(dep_real)))
    return out + sorted(deps)


def publish_problems(plugin_names: list[str], lib_names: list[str]) -> list[str]:
    """Why a tree with these plugins / libraries may not be published."""
    problems = []
    for name in plugin_names:
        backend = backend_of(name)
        if backend in PROPRIETARY_PLUGINS:
            problems.append(
                f"{name}: proprietary solver plugin '{backend}' -- never in a "
                "published package (build it at the site: --site)"
            )
        elif backend in UNPUBLISHED_PLUGINS:
            problems.append(
                f"{name}: '{backend}' is not published in 1.3.0 "
                "(LGPL parts not reviewed)"
            )
    for lib in lib_names:
        if lib.startswith(PROPRIETARY_LIBS):
            problems.append(f"{lib}: proprietary vendor library -- never published")
    return problems


def manifest_subjects(prefix: Path) -> set[str]:
    """Subject names of ``share/gtopt/install-manifest.json`` under *prefix*."""
    doc = json.loads(
        (prefix / "share" / "gtopt" / "install-manifest.json").read_text(
            encoding="utf-8"
        )
    )
    return {s["name"] for s in doc.get("subject", [])}


def unlisted_files(prefix: Path) -> list[str]:
    """Files under bin/ and lib/ that the install manifest does not list."""
    listed = manifest_subjects(prefix)
    out = []
    for top in ("bin", "lib"):
        root = prefix / top
        if not root.exists():
            continue
        for p in sorted(root.rglob("*")):
            if p.is_dir() and not p.is_symlink():
                continue
            rel = p.relative_to(prefix).as_posix()
            if p.is_symlink():
                out.append(f"{rel} (symbolic link)")
            elif rel.endswith(".build-id"):
                continue
            elif rel not in listed:
                out.append(rel)
    return out


def available_solvers(text: str) -> list[str]:
    """Names of the "Available LP solvers:" block of ``gtopt --solvers``."""
    names: list[str] = []
    inside = False
    for line in text.splitlines():
        if line.startswith("Available LP solvers:"):
            inside = True
            continue
        if inside:
            if not line.startswith("  ") or not line.strip():
                break
            names.append(line.strip())
    return names


def solver_plugins(plugin_dir: Path) -> list[Path]:
    """LP solver plugins (``libgtopt_solver_*.so``) in *plugin_dir*."""
    return [
        p for p in discover_plugins(plugin_dir) if p.name.startswith("libgtopt_solver_")
    ]


def highs_bootstrap_commands(
    build: Path, highs_prefix: Path, highs_src: Path | None = None
) -> list[list[str]]:
    """Commands that add the pinned HiGHS and its plugin to *build*."""
    deps = ["bash", str(HERE / "build_sealed_deps.sh"), "--highs-only"]
    deps += ["--prefix", str(highs_prefix)]
    if highs_src is not None:
        deps += ["--highs-src", str(highs_src)]
    return [
        deps,
        [
            "cmake",
            f"-Dhighs_DIR={highs_prefix / 'lib' / 'cmake' / 'highs'}",
            str(build),
        ],
        ["ninja", "-C", str(build), "gtopt_solver_highs"],
    ]


def ensure_solver(
    build: Path,
    highs_prefix: Path,
    *,
    fetch: bool = True,
    highs_src: Path | None = None,
    run: Callable[[Sequence[str]], None] | None = None,
) -> tuple[bool, str]:
    """At least one LP solver plugin in ``build/plugins``.

    Returns ``(ok, message)``.  Builds the pinned HiGHS and its plugin only
    when no solver plugin exists at all and *fetch* is allowed.
    """
    plugin_dir = build / "plugins"
    if solver_plugins(plugin_dir):
        return True, "LP solver plugin present"
    if not fetch:
        return False, (
            f"no LP solver plugin in {plugin_dir} and fetching the pinned "
            "HiGHS is disabled: a sealed package needs at least one"
        )
    runner = run or (lambda cmd: subprocess.run(list(cmd), check=True))
    try:
        for cmd in highs_bootstrap_commands(build, highs_prefix, highs_src):
            runner(cmd)
    except (OSError, subprocess.CalledProcessError) as exc:
        return False, f"building the pinned HiGHS failed: {exc}"
    if not solver_plugins(plugin_dir):
        return False, "the pinned HiGHS was built but no solver plugin appeared"
    return True, "built the pinned HiGHS and libgtopt_solver_highs.so"


def linear_solver_status(text: str) -> dict[str, bool]:
    """``{backend: available}`` from ``gtopt --list-linear-solvers``."""
    status: dict[str, bool] = {}
    for line in text.splitlines():
        parts = line.split()
        if (
            len(parts) >= 2
            and line.startswith("  ")
            and parts[1] in ("available", "missing")
        ):
            status[parts[0]] = parts[1] == "available"
    return status


def lu_problems(text: str, expect: Sequence[str] = ()) -> list[str]:
    """Why the sparse-LU minimum is not met (builtin + *expect*)."""
    status = linear_solver_status(text)
    return [
        f"sparse LU backend '{name}' is not available"
        for name in ("builtin", *expect)
        if not status.get(name, False)
    ]


HIGHS_PIN_FILE = HERE / "highs_pin.sh"
_PIN_LINE = re.compile(r"^([A-Z_]+)=(\S+)\s*$")


def read_highs_pin(path: Path = HIGHS_PIN_FILE) -> dict[str, str]:
    """``KEY=VALUE`` assignments of tools/highs_pin.sh (comments skipped)."""
    pin: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if m := _PIN_LINE.match(line.strip()):
            pin[m.group(1)] = m.group(2).strip("'\"")
    return pin


def githash_is(githash: str, commit: str, tag: str) -> bool:
    """``githash`` names ``commit`` (a hex prefix of >= 7 characters) or is
    exactly ``tag`` -- ``githash_is`` of tools/build_highs_hipo.sh."""
    if not githash:
        return False
    if githash == tag:
        return True
    return (
        len(githash) >= 7
        and re.fullmatch(r"[0-9a-f]+", githash) is not None
        and commit.startswith(githash)
    )


def library_githash(path: Path) -> str:
    """HIGHS_GITHASH the HiGHS library at ``path`` reports (its C API
    ``Highs_githash()``), "" when it cannot be read.  Loaded in a child
    interpreter: a library that fails to load never takes this script down.
    """
    code = (
        "import ctypes, sys\n"
        "f = ctypes.CDLL(sys.argv[1]).Highs_githash\n"
        "f.restype = ctypes.c_char_p\n"
        "print((f() or b'').decode())\n"
    )
    res = subprocess.run(
        [sys.executable, "-I", "-c", code, str(path)],
        capture_output=True,
        text=True,
        check=False,
    )
    return res.stdout.strip() if res.returncode == 0 else ""


def highs_problems(
    plugin_dir: Path,
    pin: dict[str, str],
    githash_of: Callable[[Path], str] = library_githash,
    allow_no_hipo: bool = False,
) -> tuple[list[str], list[str]]:
    """``(problems, warnings)`` of the HiGHS packaged in ``plugin_dir``.

    Nothing to check without the HiGHS solver plugin.  The library that
    provides HiGHS is ``libhighs.so*`` next to the plugin, else the plugin
    itself (HiGHS linked statically into it).
    """
    plugin = plugin_dir / "libgtopt_solver_highs.so"
    if not plugin.exists():
        return [], []
    libs = sorted(
        p for p in plugin_dir.glob("libhighs.so*") if not p.name.endswith(".build-id")
    )
    lib = libs[0] if libs else plugin
    commit = pin.get("HIGHS_FORK_COMMIT", "")
    tag = pin.get("HIGHS_FORK_TAG", "")
    problems: list[str] = []
    warnings: list[str] = []
    if not commit:
        problems.append("tools/highs_pin.sh has no HIGHS_FORK_COMMIT")
    gh = githash_of(lib)
    if commit and not githash_is(gh, commit, tag):
        problems.append(
            f"{lib.name} is not the pinned HiGHS fork {tag or '?'} "
            f"(githash '{gh}', want {commit[:9]}; tools/highs_pin.sh): "
            "never upstream or another fork"
        )
    if not (plugin_dir / "libhighs_extras.so").exists():
        why = (
            f"HiGHS packaged without libhighs_extras.so in {plugin_dir} "
            "(no HiPO: barrier would run the serial IPX)"
        )
        (warnings if allow_no_hipo else problems).append(why)
    return problems, warnings


def _ldd(path: str) -> str:
    return subprocess.run(
        ["ldd", path], check=True, capture_output=True, text=True
    ).stdout


def main(argv: list[str] | None = None) -> int:
    """Command-line entry point."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    for cmd in ("plugins", "targets"):
        sub.add_parser(cmd).add_argument("dir", type=Path)
    sub.add_parser("deps").add_argument("plugins", nargs="+")
    sub.add_parser("hipo-libs").add_argument("libdir", type=Path)
    for cmd in ("publish-check", "unlisted"):
        sub.add_parser(cmd).add_argument("prefix", type=Path)
    sub.add_parser("solvers")
    ens = sub.add_parser("ensure-solver")
    ens.add_argument("build", type=Path)
    ens.add_argument("--highs-prefix", type=Path, required=True)
    ens.add_argument("--highs-src", type=Path)
    ens.add_argument("--no-fetch-highs", action="store_true")
    lu = sub.add_parser("lu-check")
    lu.add_argument("--expect", action="append", default=[])
    hc = sub.add_parser("highs-check")
    hc.add_argument("prefix", type=Path)
    hc.add_argument("--allow-no-hipo", action="store_true")
    args = ap.parse_args(argv)

    if args.cmd in ("plugins", "targets"):
        for p in discover_plugins(args.dir):
            print(p if args.cmd == "plugins" else target_of(p))
        return 0
    if args.cmd == "deps":
        try:
            libs = companion_libs(
                dependency_libs([_ldd(p) for p in args.plugins]), _ldd
            )
        except ValueError as exc:
            print(f"sealed_package: {exc}", file=sys.stderr)
            return 1
        for soname, path in libs:
            print(f"{soname}\t{path}")
        return 0
    if args.cmd == "hipo-libs":
        try:
            staged = hipo_stage_libs(args.libdir, _ldd)
        except ValueError as exc:
            print(f"sealed_package: {exc}", file=sys.stderr)
            return 1
        for name, path in staged:
            print(f"{name}\t{path}")
        return 0
    if args.cmd == "publish-check":
        plugin_dir = args.prefix / "lib" / "gtopt" / "plugins"
        plugins = [p.name for p in discover_plugins(plugin_dir)]
        lib_names = [
            p.name
            for p in sorted(plugin_dir.glob("*"))
            if p.name not in plugins and not p.name.endswith(".build-id")
        ]
        lib_names += [p.name for p in sorted((args.prefix / "lib").glob("*.so*"))]
        problems = publish_problems(plugins, lib_names)
        for why in problems:
            print(why, file=sys.stderr)
        return 1 if problems else 0
    if args.cmd == "unlisted":
        extra = unlisted_files(args.prefix)
        for rel in extra:
            print(f"not in the install manifest: {rel}", file=sys.stderr)
        return 1 if extra else 0
    if args.cmd == "ensure-solver":
        ok, msg = ensure_solver(
            args.build,
            args.highs_prefix,
            fetch=not args.no_fetch_highs,
            highs_src=args.highs_src,
        )
        print(f"sealed_package: {msg}", file=sys.stdout if ok else sys.stderr)
        return 0 if ok else 1
    if args.cmd == "highs-check":
        problems, warnings = highs_problems(
            args.prefix / "lib" / "gtopt" / "plugins",
            read_highs_pin(),
            allow_no_hipo=args.allow_no_hipo,
        )
        for why in warnings:
            print(f"WARNING: {why}", file=sys.stderr)
        for why in problems:
            print(why, file=sys.stderr)
        return 1 if problems else 0
    if args.cmd == "lu-check":
        problems = lu_problems(sys.stdin.read(), args.expect)
        for why in problems:
            print(why, file=sys.stderr)
        return 1 if problems else 0
    for name in available_solvers(sys.stdin.read()):
        print(name)
    return 0


if __name__ == "__main__":
    sys.exit(main())
