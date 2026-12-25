#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Refuse a release tarball that would bundle a known-vulnerable host library.

tools/release/package_linux.sh copies every non-system shared library the
binary and the plugins need into lib/ (Arrow, Parquet, zstd, lz4, ...).
Those copies never get the distribution's security updates, so the
version that ships is the one on the build host.  This script reads the
"<soname> <host path>" pairs package_linux.sh bundled (stdin, one per
line, tab- or space-separated), finds each library's version, writes a
"soname package version" report and exits 1 when a library is below its
floor in tools/release/bundled_lib_floors.txt.

Version source: on a dpkg host, the Debian version of the package owning
the host path (dpkg -S + dpkg-query), compared with the floor row of the
build host's codename, else with the `*` row; without dpkg, the version
the library reports itself (libzstd: ZSTD_versionNumber), compared with
the `*` row.  A floored library whose version cannot be established, or
that has no applicable row, is refused.
"""

from __future__ import annotations

import argparse
import ctypes
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class Floor:
    soname_prefix: str
    codename: str
    minimum: str
    why: str


def parse_floors(text: str) -> list[Floor]:
    floors: list[Floor] = []
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split(None, 3)
        if len(parts) < 3:
            raise ValueError(f"bad floor line: {raw!r}")
        why = parts[3] if len(parts) > 3 else ""
        floors.append(Floor(parts[0], parts[1], parts[2], why))
    return floors


def _version_key(v: str) -> tuple[int, ...]:
    out: list[int] = []
    for piece in v.split("."):
        digits = ""
        for ch in piece:
            if not ch.isdigit():
                break
            digits += ch
        out.append(int(digits or 0))
    return tuple(out)


def dpkg_ge(version: str, minimum: str) -> bool:
    """`dpkg --compare-versions VERSION ge MINIMUM`."""
    res = subprocess.run(
        ["dpkg", "--compare-versions", version, "ge", minimum],
        check=False,
        capture_output=True,
    )
    return res.returncode == 0


def plain_ge(version: str, minimum: str) -> bool:
    return _version_key(version) >= _version_key(minimum)


def host_codename(os_release: Path = Path("/etc/os-release")) -> str:
    try:
        text = os_release.read_text(encoding="utf-8")
    except OSError:
        return ""
    for line in text.splitlines():
        key, _, value = line.partition("=")
        if key == "VERSION_CODENAME":
            return value.strip().strip('"')
    return ""


def dpkg_version(path: str) -> tuple[str, str] | None:
    """(package, Debian version) of the package owning PATH, else None."""
    for candidate in (str(Path(path).resolve()), path):
        res = subprocess.run(
            ["dpkg", "-S", candidate], check=False, capture_output=True, text=True
        )
        if res.returncode != 0 or not res.stdout.strip():
            continue
        # "libzstd1:amd64: /usr/lib/x86_64-linux-gnu/libzstd.so.1.5.7"
        pkg = res.stdout.splitlines()[0].split(": ", 1)[0].split(",")[0].strip()
        ver = subprocess.run(
            ["dpkg-query", "-W", "-f=${Version}", pkg],
            check=False,
            capture_output=True,
            text=True,
        )
        if ver.returncode == 0 and ver.stdout.strip():
            return pkg, ver.stdout.strip()
    return None


def self_reported_version(soname: str, path: str) -> str | None:
    """The version a library reports through its own API, if known."""
    if soname.startswith("libzstd.so"):
        try:
            lib = ctypes.CDLL(path)
            num = int(lib.ZSTD_versionNumber())
        except (OSError, AttributeError):
            return None
        return f"{num // 10000}.{num // 100 % 100}.{num % 100}"
    return None


def check(
    pairs: list[tuple[str, str]],
    floors: list[Floor],
    codename: str,
    have_dpkg: bool,
    *,
    dpkg_lookup=dpkg_version,
    self_version=self_reported_version,
    dpkg_compare=dpkg_ge,
) -> tuple[list[str], list[str]]:
    """Return (report lines, refusal messages)."""
    report: list[str] = []
    errors: list[str] = []
    for soname, path in pairs:
        rows = [f for f in floors if soname.startswith(f.soname_prefix)]
        pkg, version, source = "-", "", "unknown"
        if have_dpkg:
            found = dpkg_lookup(path)
            if found:
                pkg, version = found
                source = "dpkg"
        if not version:
            version = self_version(soname, path) or ""
            if version:
                source = "self-reported"
        report.append(f"{soname}\t{pkg}\t{version or 'unknown'}\t{source}")
        if not rows:
            continue
        if not version:
            errors.append(
                f"{soname} ({path}): cannot establish its version, and "
                "bundled_lib_floors.txt sets a floor for it"
            )
            continue
        if source == "dpkg":
            row = next((f for f in rows if f.codename == codename), None)
            row = row or next((f for f in rows if f.codename == "*"), None)
            ge = dpkg_compare
        else:
            row = next((f for f in rows if f.codename == "*"), None)
            ge = plain_ge
        if row is None:
            errors.append(
                f"{soname} {version} ({pkg}): no floor row for codename "
                f"{codename or '(unknown)'} in bundled_lib_floors.txt"
            )
            continue
        if not ge(version, row.minimum):
            errors.append(
                f"{soname} {version} ({pkg}, {source}) is below {row.minimum}"
                f" for {row.codename}: {row.why}.  Update the build host's "
                "package (or build on a supported release) before packaging"
            )
    return report, errors


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--floors", type=Path, required=True)
    ap.add_argument("--report", type=Path, help="write 'soname pkg version source'")
    args = ap.parse_args(argv)
    floors = parse_floors(args.floors.read_text(encoding="utf-8"))
    pairs: list[tuple[str, str]] = []
    for line in sys.stdin.read().splitlines():
        parts = line.split()
        if len(parts) == 2:
            pairs.append((parts[0], parts[1]))
        elif line.strip():
            print(f"check_bundled_libs: bad input line {line!r}", file=sys.stderr)
            return 2
    have_dpkg = bool(shutil.which("dpkg") and shutil.which("dpkg-query"))
    report, errors = check(pairs, floors, host_codename(), have_dpkg)
    if args.report:
        args.report.write_text(
            "# soname\tpackage\tversion\tsource (build host)\n"
            + "\n".join(report)
            + "\n",
            encoding="utf-8",
        )
    for msg in errors:
        print(f"check_bundled_libs: refused: {msg}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
