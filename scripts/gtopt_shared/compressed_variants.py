# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Plain / gzip / zstd variants of one logical text file.

A logical file ``<stem><base>`` (``x.csv``, ``x.json``) may be stored as
``<stem><base>``, ``<stem><base>.gz`` or ``<stem><base>.zst``.  Readers
pick the first existing one in that order (the C++ precedence of
``include/gtopt/compressed_text_file.hpp``) and warn when several exist.
:mod:`gtopt_shared.committed_csv` and :mod:`gtopt_shared.json_input` are
the two users.
"""

from __future__ import annotations

import logging
from collections.abc import Sequence
from pathlib import Path

logger = logging.getLogger(__name__)


def variant_suffixes(base: str) -> tuple[str, str, str]:
    """``(base, base.gz, base.zst)`` in reader precedence."""
    return (base, base + ".gz", base + ".zst")


def variant_stem(path: Path, suffixes: Sequence[str]) -> Path | None:
    """``x`` for ``x<suffix>`` (longest suffix first), ``None`` otherwise."""
    name = path.name
    for suffix in sorted(suffixes, key=len, reverse=True):
        if name.endswith(suffix) and len(name) > len(suffix):
            return path.with_name(name[: -len(suffix)])
    return None


def existing_variants(stem: Path, suffixes: Sequence[str]) -> list[Path]:
    """The existing ``<stem><suffix>`` files, in *suffixes* order."""
    out = []
    for suffix in suffixes:
        cand = stem.with_name(stem.name + suffix)
        if cand.exists():
            out.append(cand)
    return out


def resolve_variant(
    path: str | Path,
    suffixes: Sequence[str],
    kind: str,
    log: logging.Logger | None = None,
) -> Path:
    """The file to read for *path*.

    *path* itself when it exists (an explicit ``x.json.zst`` is read as
    given), else the first existing variant of the same stem.  When several
    variants exist a warning (prefixed by *kind*, on *log* or this module's
    logger) names the ignored ones.
    Other names, or names with no existing variant, come back unchanged.
    """
    p = Path(path)
    stem = variant_stem(p, suffixes)
    if stem is None:
        return p
    variants = existing_variants(stem, suffixes)
    if not variants:
        return p
    chosen = p if p in variants else variants[0]
    if len(variants) > 1:
        (log or logger).warning(
            "%s %s: reading it and ignoring %s; remove the stale variant(s)",
            kind,
            chosen,
            ", ".join(v.name for v in variants if v != chosen),
        )
    return chosen
