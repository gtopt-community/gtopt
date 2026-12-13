# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Inspection of a ``.leap`` area archive (what it is, why it is not read).

A ``.leap`` file is a ZIP of the area folder.  Since LEAP 2020 every
member is encrypted (WinZip AES-256, the key is built into LEAP) and the
tables are NexusDB files (``*.nx1``, a proprietary embedded Delphi
database; ``$SQL$*.nx1`` system tables and ``nxtrans.cfg`` identify it).
Only the ZIP directory is readable: member names, sizes and dates.
leap2gtopt never tries to decrypt the archive; it reports what it holds
and points to the export route (``docs/scripts/leap2gtopt.md``).
"""

from __future__ import annotations

import zipfile
from dataclasses import dataclass, field
from pathlib import Path

__all__ = ["AreaInfo", "LeapAreaError", "inspect_area", "require_readable"]

#: Bit 0 of the general-purpose flag: the member is encrypted.
_ENCRYPTED = 0x1
#: Compression method 99 = WinZip AES.
_AES = 99


class LeapAreaError(RuntimeError):
    """A ``.leap`` area that cannot be read on this platform."""


@dataclass
class AreaInfo:
    """Directory-level facts of a ``.leap`` archive."""

    path: Path
    members: int = 0
    encrypted: int = 0
    aes: int = 0
    nexusdb_tables: list[str] = field(default_factory=list)
    results_files: int = 0
    backups: int = 0
    other: list[str] = field(default_factory=list)

    @property
    def readable(self) -> bool:
        """True only for an unencrypted archive (pre-2020 areas)."""
        return self.members > 0 and self.encrypted == 0

    def summary(self) -> str:
        """One paragraph for the CLI / logs."""
        engine = "NexusDB (*.nx1)" if self.nexusdb_tables else "unknown"
        return (
            f"{self.path.name}: {self.members} members, {self.encrypted} encrypted "
            f"({self.aes} WinZip-AES); tables: {len(self.nexusdb_tables)} {engine}; "
            f"{self.results_files} stored result files; {self.backups} backups"
        )


def inspect_area(path: Path) -> AreaInfo:
    """Read the ZIP directory of a ``.leap`` file (no member is opened)."""
    info = AreaInfo(path)
    try:
        with zipfile.ZipFile(path) as zf:
            for zinfo in zf.infolist():
                if zinfo.is_dir():
                    continue
                info.members += 1
                if zinfo.flag_bits & _ENCRYPTED:
                    info.encrypted += 1
                if zinfo.compress_type == _AES:
                    info.aes += 1
                name = zinfo.filename
                low = name.lower()
                if low.startswith("_backup/"):
                    info.backups += 1
                elif low.endswith(".nx1"):
                    info.nexusdb_tables.append(name[:-4])
                elif low.startswith("results-") and low.endswith(".bin"):
                    info.results_files += 1
                else:
                    info.other.append(name)
    except zipfile.BadZipFile as err:
        raise LeapAreaError(f"{path}: not a ZIP archive ({err})") from err
    return info


def require_readable(path: Path) -> AreaInfo:
    """Inspect and raise :class:`LeapAreaError` for an encrypted area."""
    info = inspect_area(path)
    if not info.readable:
        raise LeapAreaError(
            f"{info.summary()}.\nThe area is encrypted by LEAP and its tables are "
            "NexusDB files: they cannot be read outside LEAP. Export the data from "
            "LEAP instead (Analysis > Export to Excel, with yearly values, plus "
            "Results > Export to Excel for the validation tables) and pass the "
            "workbooks to leap2gtopt; see docs/scripts/leap2gtopt.md."
        )
    return info
