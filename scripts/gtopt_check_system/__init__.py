# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_check_system -- system-definition input check of a gtopt case.

Compares the buses, lines, generators and batteries of a converted
gtopt case (planning JSON + input tables, whatever converter wrote it)
with the CEN Infotécnica reference (through the ``infotec2gtopt`` build
and cache) and other independent sources (another case of the same
system, the CNE construction tables, physical plausibility), and
writes per-audit CSVs, correction tables and a summary.

Sub-modules: :mod:`.location`, :mod:`.lines`, :mod:`.units`,
:mod:`.topology` (wrapper of ``gtopt_check_topology`` and the hydro
hygiene checks) and :mod:`.main` (CLI).
"""

from gtopt_check_system.main import main

__all__ = ["main"]
