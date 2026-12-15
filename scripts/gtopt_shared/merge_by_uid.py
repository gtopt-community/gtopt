# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Merge case files by uid through gtopt's one canonical rule.

The rule lives in C++ only (``include/gtopt/merge_by_uid.hpp``); this
module runs ``gtopt --dump-case FILE...`` and returns its JSON report, so
the GUI (and gtopt-stability) never re-implement it.  The binary is found
closed-by-default (:mod:`gtopt_shared.gtopt_binary`: ``GTOPT_BIN``, this
install, the checkout's build tree; never a bare ``PATH`` search).

Report (``MergeReport``): ``ok``, ``merged`` (the merged case: JCS key
order, numbers as written in the inputs), ``issues`` (``kind`` = uid_conflict | name_conflict |
type_conflict | invalid_json, ``path``, ``uid``, ``name``, ``first_file``,
``second_file``, ``message``) and ``elements`` (``path``, ``uid``,
``file``: where each element was first defined); ``uid`` is the uid's
JSON text (``"1"``, ``"\"b1\""``).
"""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.gtopt_binary import require_gtopt_binary


class MergeError(RuntimeError):
    """gtopt could not produce a merge report (not a merge conflict)."""


@dataclass(frozen=True)
class MergeReport:
    """The ``gtopt --dump-case`` report."""

    ok: bool
    merged: dict[str, Any]
    issues: list[dict[str, Any]] = field(default_factory=list)
    elements: list[dict[str, Any]] = field(default_factory=list)

    @property
    def kinds(self) -> list[str]:
        """The issue kinds, in order."""
        return [str(i.get("kind", "")) for i in self.issues]


def _report(stdout: str, stderr: str, returncode: int) -> MergeReport:
    try:
        data = json.loads(stdout)
    except json.JSONDecodeError as exc:
        raise MergeError(
            f"gtopt --dump-case failed (exit {returncode}): {stderr.strip() or exc}"
        ) from exc
    if not isinstance(data, dict) or "ok" not in data:
        raise MergeError(f"gtopt --dump-case: unexpected output (exit {returncode})")
    return MergeReport(
        ok=bool(data["ok"]),
        merged=data.get("merged") or {},
        issues=list(data.get("issues") or []),
        elements=list(data.get("elements") or []),
    )


def merge_files(
    files: Sequence[str | os.PathLike[str]],
    *,
    gtopt: str | os.PathLike[str] | None = None,
) -> MergeReport:
    """Merge *files* (later files merge into earlier ones) with gtopt."""
    if not files:
        raise ValueError("merge_files needs at least one file")
    binary = require_gtopt_binary(gtopt)
    proc = subprocess.run(  # noqa: S603 - resolved gtopt, argument list
        [binary, "--dump-case", *(os.fspath(f) for f in files)],
        capture_output=True,
        text=True,
        check=False,
    )
    return _report(proc.stdout, proc.stderr, proc.returncode)


def merge_documents(
    documents: Sequence[tuple[str, Mapping[str, Any] | str]],
    *,
    gtopt: str | os.PathLike[str] | None = None,
) -> MergeReport:
    """Merge in-memory ``(name, document)`` layers (dict or JSON text).

    Each layer is written to a private temp dir as ``<i>_<name>.json``;
    report paths name the layer by that file name.
    """
    with tempfile.TemporaryDirectory(prefix="gtopt_merge_") as tmp:
        paths: list[Path] = []
        for i, (name, doc) in enumerate(documents):
            stem = Path(name).name or "layer"
            path = Path(tmp) / f"{i:03d}_{stem}"
            if path.suffix != ".json":
                path = path.with_name(path.name + ".json")
            text = doc if isinstance(doc, str) else json.dumps(doc)
            path.write_text(text, encoding="utf-8")
            paths.append(path)
        return merge_files(paths, gtopt=gtopt)
