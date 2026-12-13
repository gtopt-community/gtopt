# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Provenance of ``--export-json`` copies of a certified case.

The exported planning JSON is a rewritten copy (:func:`sanitize_json`),
so the case credential does not cover its bytes.  With
``--export-provenance derived`` (the default) run_gtopt writes
``<export>.derived.json`` next to it (:mod:`gtopt_shared.derived_input`):
the copy keeps the certification as a derived artifact when only
run-environment members changed, and is marked ``"certified": false``
otherwise.  ``--export-provenance none`` keeps the plain copy of
earlier releases.
"""

from __future__ import annotations

import logging
import shutil
from pathlib import Path

from gtopt_config import get_version
from gtopt_shared.derived_input import (
    build_derived,
    credential_of,
    derived_path_for,
    write_derived,
)
from gtopt_shared.json_input import load_json

log = logging.getLogger(__name__)

#: ``--export-provenance`` choices.
EXPORT_PROVENANCE = ("derived", "none")


def export_provenance(
    json_file: Path,
    export_path: Path,
    *,
    compression: str | None,
    threads: int | None,
) -> Path | None:
    """Write ``<export>.derived.json`` for a certified *json_file*.

    Does nothing (returns ``None``) when the source has no credential.
    When the sanitizer had nothing to change it did not write the export:
    a byte copy of the source is written then, so the export always
    exists.  Returns the statement path.
    """
    try:
        source = load_json(json_file)
    except (OSError, ValueError) as exc:
        log.warning("export provenance: cannot read %s: %s", json_file, exc)
        return None
    credential = credential_of(json_file, source)
    if credential is None:
        return None
    if not export_path.is_file():
        shutil.copyfile(json_file, export_path)
    stale = derived_path_for(export_path)
    try:
        statement = build_derived(
            json_file,
            export_path,
            credential,
            tool="run_gtopt",
            version=get_version(),
            parameters={"output_compression": compression, "threads": threads},
        )
    except (OSError, ValueError) as exc:
        log.warning("export provenance: not written (%s)", exc)
        if stale.exists():
            stale.unlink()
        return None
    path = write_derived(statement, export_path)
    pred = statement["predicate"]
    if pred["certified"]:
        log.info(
            "exported copy %s keeps the case certification as a derived "
            "artifact (%s; check it with 'gtopt-case verify %s')",
            export_path,
            path.name,
            export_path,
        )
    else:
        log.warning(
            "exported copy %s is NOT certified: %s; certify it with "
            "'gtopt-case certify %s' if it is meant to be used as a case "
            "(marker: %s)",
            export_path,
            pred["reason"],
            export_path,
            path.name,
        )
    return path
