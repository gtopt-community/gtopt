# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write a certified cut file: CSV + manifest (+ signature).

The single entry point used by ``gtopt-cuts`` and by the converters
(plp2gtopt, ...), so the manifest building, hashing and signing live in one
place.
"""

from __future__ import annotations

import hashlib
import logging
from pathlib import Path
from typing import Any

from .canonical import CutTable
from .manifest import dump_manifest, fill_payload, manifest_path_for, signature_path_for
from .parquet_io import write_cut_parquet
from .signing import SecretKey, sign

logger = logging.getLogger(__name__)


def write_cut_file(
    table: CutTable,
    manifest: dict[str, Any],
    csv_path: str | Path,
    *,
    sign_key: SecretKey | None = None,
    level: str = "imported",
    quiet_unsigned: bool = False,
    keep_csv: bool = False,
    fmt: str | None = None,
) -> Path:
    """Write ``csv_path`` + manifest; sign it when @sign_key is given.

    With a key the status becomes @level (``imported`` / ``validated``) and
    the certification records the key id; without one the file stays
    ``uncertified`` and a warning says so.  With @keep_csv an existing CSV
    (e.g. written by a converter) is kept byte for byte; the canonical
    hash does not depend on its formatting.  @fmt (``text`` / ``parquet``,
    default from the suffix: ``.parquet`` = Parquet) selects the certified
    Parquet layout, with the manifest and signature embedded.
    """
    csv_path = Path(csv_path)
    csv_path.parent.mkdir(parents=True, exist_ok=True)
    text = fill_payload(manifest, table, csv_path.name)
    parquet = output_format(csv_path, fmt) == "parquet"
    if parquet:
        # a file cannot pin its own hash: the canonical hash binds it
        manifest["payload"]["file_sha256"] = ""
    if keep_csv and not parquet and csv_path.is_file():
        text = csv_path.read_text(encoding="utf-8")
        manifest["payload"]["file_sha256"] = hashlib.sha256(text.encode()).hexdigest()
    if sign_key is not None:
        manifest["status"] = level
        manifest["certification"] = {"level": level, "key_id": sign_key.key_id_hex}
    else:
        manifest["status"] = manifest.get("status") or "uncertified"
        if manifest["status"] != "uncertified":
            manifest["status"] = "uncertified"
        if not quiet_unsigned:
            logger.warning(
                "cut file %s written UNSIGNED (status uncertified): pass a "
                "signing key (--cut-sign-key) or run 'gtopt-cuts certify'",
                csv_path,
            )
    mtext = dump_manifest(manifest)
    if parquet:
        mraw = mtext.encode("utf-8")
        sraw = (
            sign(mraw, sign_key, csv_path.name).encode("utf-8")
            if sign_key is not None
            else None
        )
        write_cut_parquet(csv_path, table, mraw, sraw)
        for stale in (manifest_path_for(csv_path), signature_path_for(csv_path)):
            if stale.exists():
                stale.unlink()  # sidecars of an older manifest
        return csv_path
    csv_path.write_text(text, encoding="utf-8")
    mpath = manifest_path_for(csv_path)
    mpath.write_text(mtext, encoding="utf-8")
    spath = signature_path_for(csv_path)
    if sign_key is not None:
        spath.write_text(
            sign(mtext.encode("utf-8"), sign_key, mpath.name), encoding="utf-8"
        )
    elif spath.exists():
        spath.unlink()  # a stale signature of an older manifest
    return csv_path


def output_format(path: str | Path, fmt: str | None = None) -> str:
    """``parquet`` / ``text``: @fmt when given, else from the file suffix."""
    if fmt:
        if fmt not in ("text", "parquet"):
            raise ValueError(f"unknown cut file format '{fmt}' (text or parquet)")
        return fmt
    return "parquet" if Path(path).suffix.lower() == ".parquet" else "text"
