# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-sealed-install``: install the gtopt Python tools as a sealed tree.

Steps (docs/security/sealed-install.md, "Python: sealed install"):

1. build the ``gtopt-scripts`` wheel from ``scripts/`` (or take a given,
   already verified wheel) and record its SHA-256;
2. install the runtime dependencies from the sealed hash lock with
   ``uv pip install --target <prefix>/lib --require-hashes --no-deps
   --only-binary :all:`` (``--no-index --find-links <wheelhouse>`` on an
   air-gapped host), then the gtopt wheel, hash-checked the same way;
3. drop the installer's own console scripts (they would start Python
   without isolation) and compile every module to *checked-hash* ``.pyc``
   (PEP 552), so the code that runs is always the code of the listed
   ``.py`` files;
4. write one isolated launcher per tool (``python -I -B -S``), the
   configuration ``sealed.json`` (interpreter and gtopt binary pins);
5. normalise permissions (directories 0755, files 0644, launchers 0755;
   owner root when run as root), write the manifest of every file and sign
   it with ``minisign`` when a key is given;
6. verify the result exactly as a launcher does.

The default development install (``uv pip install -e "./scripts[dev]"``)
is not affected: this is a separate, explicit path.
"""

from __future__ import annotations

import argparse
import configparser
import datetime as dt
import json
import os
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Sequence

from gtopt_sealed._lock import lock_problems
from gtopt_sealed._manifest import (
    CONFIG_NAME,
    MANIFEST_NAME,
    SIG_SUFFIX,
    STATE_DIR,
    SUMS_NAME,
    ManifestError,
    hash_file,
    verify_tree,
    write_manifest,
)
from gtopt_sealed._runtime import CONFIG_FORMAT

MIN_PYTHON = (3, 11)  # -I implies -P (safe_path) from 3.11 on
DIST_NAME = "gtopt_scripts"
#: The launcher of ``gtopt-verify-install`` reports instead of refusing.
VERIFY_TOOL = "gtopt-verify-install"

Runner = Callable[[Sequence[str], dict[str, str] | None], None]


class InstallError(RuntimeError):
    """The sealed install cannot be made."""


def default_runner(cmd: Sequence[str], env: dict[str, str] | None = None) -> None:
    """Run *cmd*, raising :class:`InstallError` on failure."""
    try:
        subprocess.run(list(cmd), check=True, env=env)  # noqa: S603 - argv list
    except (OSError, subprocess.CalledProcessError) as exc:
        raise InstallError(f"command failed: {' '.join(cmd)} ({exc})") from exc


@dataclass
class Options:
    """What to install and where."""

    prefix: Path
    python: Path
    lock: Path
    main_lock: Path | None = None
    wheel: Path | None = None
    source: Path | None = None
    wheelhouse: Path | None = None
    gtopt_bin: Path | None = None
    sign_key: Path | None = None
    require_signature: bool = False
    tools: list[str] = field(default_factory=list)
    uv: str = "uv"
    minisign: str = "minisign"
    epoch: int | None = None


def source_date_epoch(opts: Options) -> int:
    """``SOURCE_DATE_EPOCH`` of the install (option, environment, else now)."""
    if opts.epoch is not None:
        return opts.epoch
    env = os.environ.get("SOURCE_DATE_EPOCH", "")
    if env.isdigit():
        return int(env)
    return int(dt.datetime.now(tz=dt.timezone.utc).timestamp())


def iso_time(epoch: int) -> str:
    """UTC ISO-8601 of an epoch."""
    return dt.datetime.fromtimestamp(epoch, tz=dt.timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%SZ"
    )


def check_target(prefix: Path) -> None:
    """The prefix must be absent or an empty directory."""
    if prefix.exists() and (not prefix.is_dir() or any(prefix.iterdir())):
        raise InstallError(
            f"{prefix} exists and is not empty: a sealed install is made into a "
            "fresh prefix (remove the old one, or install side by side and "
            "switch over)"
        )
    if not prefix.is_absolute():
        raise InstallError(f"the prefix must be an absolute path: {prefix}")


def python_info(python: Path) -> dict[str, Any]:
    """Interpreter path, real path, SHA-256 and version (>= 3.11)."""
    try:
        out = subprocess.run(  # noqa: S603 - argument list, no shell
            [
                str(python),
                "-I",
                "-c",
                "import sys, json; print(json.dumps(list(sys.version_info[:3])))",
            ],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        version = tuple(json.loads(out))
    except (OSError, subprocess.CalledProcessError, ValueError) as exc:
        raise InstallError(f"cannot run the interpreter {python}: {exc}") from exc
    if version < MIN_PYTHON:
        raise InstallError(
            f"{python} is Python {'.'.join(map(str, version))}; a sealed install "
            f"needs >= {'.'.join(map(str, MIN_PYTHON))} (-I implies -P)"
        )
    real = Path(os.path.realpath(python))
    return {
        "executable": str(python),
        "realpath": str(real),
        "sha256": hash_file(real),
        "version": ".".join(map(str, version)),
    }


def build_wheel(source: Path, out_dir: Path, opts: Options, runner: Runner) -> Path:
    """Build the ``gtopt-scripts`` wheel of *source* (reproducible mtimes)."""
    env = dict(os.environ, SOURCE_DATE_EPOCH=str(source_date_epoch(opts)))
    runner(
        [
            opts.uv,
            "build",
            "--quiet",
            "--wheel",
            "--out-dir",
            str(out_dir),
            str(source),
        ],
        env,
    )
    wheels = sorted(out_dir.glob(f"{DIST_NAME}-*.whl"))
    if len(wheels) != 1:
        raise InstallError(f"expected one {DIST_NAME} wheel in {out_dir}, got {wheels}")
    return wheels[0]


def _uv_install(opts: Options, lib: Path, requirements: Path) -> list[str]:
    cmd = [
        opts.uv,
        "pip",
        "install",
        "--quiet",
        "--target",
        str(lib),
        "--python",
        str(opts.python),
        "--require-hashes",
        "--no-deps",
        "--only-binary",
        ":all:",  # uv: implies no source builds (excludes --no-build)
    ]
    if opts.wheelhouse is not None:
        cmd += ["--no-index", "--find-links", str(opts.wheelhouse)]
    return cmd + ["-r", str(requirements)]


def install_packages(
    opts: Options, lib: Path, wheel: Path, work: Path, runner: Runner
) -> str:
    """Dependencies from the lock, then the gtopt wheel (hash-checked)."""
    runner(_uv_install(opts, lib, opts.lock), None)
    sha = hash_file(wheel)
    req = work / "gtopt-scripts.req"
    req.write_text(
        f"gtopt-scripts @ {wheel.resolve().as_uri()} --hash=sha256:{sha}\n",
        encoding="utf-8",
    )
    wopts = Options(**{**opts.__dict__, "wheelhouse": wheel.parent})
    runner(_uv_install(wopts, lib, req), None)
    return sha


def strip_installer_scripts(lib: Path) -> None:
    """Remove ``<lib>/bin`` (console scripts that start Python unisolated)."""
    shutil.rmtree(lib / "bin", ignore_errors=True)


def compile_bytecode(opts: Options, lib: Path, runner: Runner) -> None:
    """Checked-hash ``.pyc`` for every module (PEP 552).

    A few third-party files never compile (test fixtures written for other
    Python versions); compileall reports them and exits non-zero, which is
    not an error here: such a file is never imported.
    """
    try:
        runner(
            [
                str(opts.python),
                "-I",
                "-m",
                "compileall",
                "-q",
                "-j",
                "0",
                "--invalidation-mode",
                "checked-hash",
                str(lib),
            ],
            None,
        )
    except InstallError as exc:
        print(f"warning: {exc}", file=sys.stderr)


def console_scripts(lib: Path) -> dict[str, tuple[str, str]]:
    """``{tool: (module, attr)}`` of the gtopt wheel's console scripts."""
    found = sorted(lib.glob(f"{DIST_NAME}-*.dist-info/entry_points.txt"))
    if len(found) != 1:
        raise InstallError(f"no single {DIST_NAME} dist-info in {lib}")
    cfg = configparser.ConfigParser(delimiters=("=",), interpolation=None)
    cfg.optionxform = str  # type: ignore[assignment,method-assign]
    cfg.read(found[0], encoding="utf-8")
    out: dict[str, tuple[str, str]] = {}
    if cfg.has_section("console_scripts"):
        for name, target in cfg.items("console_scripts"):
            module, _, attr = target.strip().partition(":")
            out[name] = (module.strip(), attr.strip())
    return out


LAUNCHER = """#!{python} -IBS
# gtopt sealed launcher: {tool}.  Generated by gtopt-sealed-install; the
# whole install is verified against its signed manifest at every start.
import sys
sys.path.append({lib!r})
from gtopt_sealed._runtime import run
run({module!r}, {attr!r}, {prefix!r}{extra})
"""


def write_launchers(
    prefix: Path,
    python: str,
    scripts: dict[str, tuple[str, str]],
    tools: list[str],
) -> list[str]:
    """One launcher per selected tool in ``<prefix>/bin``."""
    wanted = tools or sorted(scripts)
    unknown = sorted(set(wanted) - set(scripts))
    if unknown:
        raise InstallError(f"unknown tools: {', '.join(unknown)}")
    if VERIFY_TOOL in scripts and VERIFY_TOOL not in wanted:
        wanted = [*wanted, VERIFY_TOOL]
    bindir = prefix / "bin"
    bindir.mkdir(parents=True, exist_ok=True)
    for tool in wanted:
        module, attr = scripts[tool]
        text = LAUNCHER.format(
            python=python,
            tool=tool,
            lib=str(prefix / "lib"),
            module=module,
            attr=attr,
            prefix=str(prefix),
            extra=", check=False" if tool == VERIFY_TOOL else "",
        )
        (bindir / tool).write_text(text, encoding="utf-8")
    return sorted(wanted)


def write_config(
    prefix: Path, info: dict[str, Any], opts: Options, extra: dict[str, Any]
) -> dict[str, Any]:
    """``share/gtopt-python/sealed.json``."""
    cfg = {
        "format": CONFIG_FORMAT,
        "format_version": 1,
        "prefix": str(prefix),
        "python": info,
        "gtopt_bin": str(opts.gtopt_bin.resolve()) if opts.gtopt_bin else "",
        "require_signature": opts.require_signature,
        **extra,
    }
    state = prefix / STATE_DIR
    state.mkdir(parents=True, exist_ok=True)
    (state / CONFIG_NAME).write_text(
        json.dumps(cfg, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return cfg


def set_permissions(prefix: Path) -> None:
    """Directories 0755, files 0644, launchers 0755; root-owned as root."""
    as_root = hasattr(os, "geteuid") and os.geteuid() == 0
    for root, dirs, files in os.walk(prefix):
        rpath = Path(root)
        os.chmod(rpath, 0o755)  # noqa: S103 - public read-only tree
        if as_root:
            os.chown(rpath, 0, 0)
        for d in dirs:
            if not (rpath / d).is_symlink():  # chmod would follow it
                os.chmod(rpath / d, 0o755)  # noqa: S103 - public read-only tree
        for f in files:
            p = rpath / f
            if p.is_symlink():  # left for the manifest scan to refuse
                continue
            os.chmod(p, 0o755 if rpath == prefix / "bin" else 0o644)
            if as_root:
                os.chown(p, 0, 0)


def sign(prefix: Path, opts: Options, runner: Runner, comment: str) -> None:
    """``minisign -S`` the manifest and the sums file."""
    if opts.sign_key is None:
        return
    if shutil.which(opts.minisign) is None:
        raise InstallError(
            f"--sign-key given but {opts.minisign} is not installed "
            "(https://jedisct1.github.io/minisign/)"
        )
    for name in (MANIFEST_NAME, SUMS_NAME):
        target = prefix / STATE_DIR / name
        runner(
            [
                opts.minisign,
                "-S",
                "-s",
                str(opts.sign_key),
                "-m",
                str(target),
                "-t",
                f"{comment} file:{name}",
            ],
            None,
        )
        sig = Path(str(target) + SIG_SUFFIX)
        if sig.exists():
            os.chmod(sig, 0o644)


def install(opts: Options, runner: Runner = default_runner) -> dict[str, Any]:
    """Make the sealed install; returns a summary."""
    prefix = opts.prefix
    check_target(prefix)
    if opts.main_lock is not None:
        problems = lock_problems(
            opts.lock.read_text(encoding="utf-8"),
            opts.main_lock.read_text(encoding="utf-8"),
        )
        if problems:
            raise InstallError(
                "the sealed lock does not match the main lock:\n  "
                + "\n  ".join(problems)
            )
    info = python_info(opts.python)
    epoch = source_date_epoch(opts)
    with tempfile.TemporaryDirectory(prefix="gtopt-sealed-") as tmp:
        work = Path(tmp)
        if opts.wheel is not None:
            wheel = opts.wheel
        elif opts.source is not None:
            wheel = build_wheel(opts.source, work / "dist", opts, runner)
        else:
            raise InstallError("give --wheel FILE or --source DIR")
        prefix.mkdir(parents=True, exist_ok=True)
        lib = prefix / "lib"
        wheel_sha = install_packages(opts, lib, wheel, work, runner)
    strip_installer_scripts(lib)
    compile_bytecode(opts, lib, runner)
    tools = write_launchers(prefix, info["realpath"], console_scripts(lib), opts.tools)
    lock_sha = hash_file(opts.lock)
    write_config(
        prefix,
        info,
        opts,
        {"wheel_sha256": wheel_sha, "lock_sha256": lock_sha, "tools": tools},
    )
    set_permissions(prefix)
    params = {
        "external": {"tools": tools, "gtopt_bin": str(opts.gtopt_bin or "")},
        "internal": {"python": info, "prefix": str(prefix)},
        "dependencies": [
            {"name": "gtopt-scripts", "digest": {"sha256": wheel_sha}},
            {"name": "sealed-lock", "digest": {"sha256": lock_sha}},
        ],
    }
    try:
        write_manifest(prefix, params, iso_time(epoch))
    except ManifestError as exc:
        raise InstallError(f"cannot seal {prefix}: {exc}") from exc
    set_permissions(prefix)
    sign(prefix, opts, runner, f"gtopt sealed python {iso_time(epoch)}")
    rep = verify_tree(prefix)
    if not rep.ok:
        raise InstallError(
            "the fresh install does not verify:\n  " + "\n  ".join(rep.problems)
        )
    return {
        "prefix": str(prefix),
        "files": rep.checked,
        "tools": tools,
        "signed": opts.sign_key is not None,
        "wheel_sha256": wheel_sha,
    }


def main(argv: list[str] | None = None) -> int:
    """CLI of ``gtopt-sealed-install``."""
    here = Path(__file__).resolve().parent.parent
    p = argparse.ArgumentParser(
        prog="gtopt-sealed-install",
        description="Install the gtopt Python tools as a sealed, read-only, "
        "signed tree (docs/security/sealed-install.md).",
    )
    p.add_argument("--prefix", type=Path, required=True, help="fresh install prefix")
    p.add_argument(
        "--python",
        type=Path,
        default=Path(sys.executable),
        help="target interpreter (>= 3.11; default: this one)",
    )
    p.add_argument(
        "--lock",
        type=Path,
        default=here / "requirements-sealed-lock.txt",
        help="runtime hash lock (default: scripts/requirements-sealed-lock.txt)",
    )
    p.add_argument(
        "--main-lock",
        type=Path,
        default=here / "requirements-lock.txt",
        help="check the lock against this one (default: scripts/requirements-lock.txt;"
        " 'none' skips)",
    )
    src = p.add_mutually_exclusive_group()
    src.add_argument("--wheel", type=Path, help="prebuilt gtopt-scripts wheel")
    src.add_argument("--source", type=Path, help="scripts/ directory to build from")
    p.add_argument("--wheelhouse", type=Path, help="offline wheels (no index)")
    p.add_argument("--gtopt-bin", type=Path, help="pin GTOPT_BIN to this binary")
    p.add_argument("--sign-key", type=Path, help="minisign secret key")
    p.add_argument(
        "--require-signature",
        action="store_true",
        help="refuse to run when no trusted key verifies the manifest",
    )
    p.add_argument("--tool", action="append", default=[], help="install only this tool")
    p.add_argument("--uv", default="uv", help="uv executable")
    p.add_argument("--minisign", default="minisign", help="minisign executable")
    args = p.parse_args(argv)
    main_lock = None if str(args.main_lock) == "none" else args.main_lock
    source = args.source
    if args.wheel is None and source is None:
        source = here
    opts = Options(
        prefix=args.prefix,
        python=args.python,
        lock=args.lock,
        main_lock=main_lock,
        wheel=args.wheel,
        source=source,
        wheelhouse=args.wheelhouse,
        gtopt_bin=args.gtopt_bin,
        sign_key=args.sign_key,
        require_signature=args.require_signature,
        tools=args.tool,
        uv=args.uv,
        minisign=args.minisign,
    )
    try:
        summary = install(opts)
    except InstallError as exc:
        print(f"gtopt-sealed-install: error: {exc}", file=sys.stderr)
        return 1
    print(
        f"sealed install {summary['prefix']}: {summary['files']} files, "
        f"{len(summary['tools'])} tools, "
        f"{'signed' if summary['signed'] else 'UNSIGNED'}"
    )
    print(
        "next: make the prefix read-only (root-owned, read-only mount or "
        "chattr +i), install the release key in /etc/gtopt/release_keys.d, "
        "and run gtopt-verify-install"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
