# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-verify-install``: full report on a sealed install.

Exit status: 0 = every file matches the manifest and the signature is
acceptable (``verified``, or ``unverified`` when no trusted key exists and
none is required); 1 = differences or a refused signature (listed);
2 = no sealed install / unreadable manifest.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from gtopt_sealed import _runtime
from gtopt_sealed._manifest import SIG_SUFFIX, manifest_path, verify_tree
from gtopt_sealed._signature import check_manifest_signature


def verify_main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    p = argparse.ArgumentParser(
        prog="gtopt-verify-install",
        description="Verify a sealed gtopt Python install against its signed "
        "manifest (every file re-hashed; added, missing, modified or writable "
        "files and the signature are reported).",
    )
    p.add_argument(
        "--prefix",
        type=Path,
        default=_runtime.CURRENT_PREFIX,
        help="install prefix (default: the install this command belongs to)",
    )
    p.add_argument(
        "--trust-dir",
        type=Path,
        help="release trust dir with minisign *.pub keys "
        "(default: /etc/gtopt/release_keys.d)",
    )
    p.add_argument(
        "--require-signature",
        action="store_true",
        help="fail unless a trusted key verifies the manifest",
    )
    p.add_argument(
        "--no-modes",
        action="store_true",
        help="do not check ownership and write permissions",
    )
    p.add_argument("--json", action="store_true", help="machine-readable report")
    args = p.parse_args(argv)
    if args.prefix is None:
        p.error("--prefix is required outside a sealed install")
    prefix: Path = args.prefix
    if not manifest_path(prefix).is_file():
        print(
            f"gtopt-verify-install: no sealed manifest under {prefix}", file=sys.stderr
        )
        return 2
    rep = verify_tree(prefix, check_modes=not args.no_modes)
    if not rep.raw:
        print(f"gtopt-verify-install: {rep.problems[0]}", file=sys.stderr)
        return 2
    sig = check_manifest_signature(
        rep.raw,
        Path(str(manifest_path(prefix)) + SIG_SUFFIX),
        args.trust_dir,
        require=args.require_signature,
    )
    ok = rep.ok and sig.acceptable
    if args.json:
        print(
            json.dumps(
                {
                    "prefix": str(prefix),
                    "ok": ok,
                    "checked": rep.checked,
                    "problems": rep.problems,
                    "signature": sig.state,
                    "signature_detail": sig.detail,
                },
                indent=2,
            )
        )
    else:
        for line in rep.problems:
            print(f"DIFF {line}")
        print(f"signature: {sig.state} ({sig.detail})")
        print(
            f"{'OK' if ok else 'FAILED'}: {rep.checked} files checked under {prefix}, "
            f"{len(rep.problems)} difference(s)"
        )
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(verify_main())
