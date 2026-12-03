# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Deprecated alias of :mod:`gtopt_shared.week_sampler` (moved).

The module object itself is aliased, so ``plexos2gtopt.week_sampler`` and
``gtopt_shared.week_sampler`` are the same module (monkeypatching either
affects both).  New code imports :mod:`gtopt_shared.week_sampler`.
"""

from __future__ import annotations

import sys

from gtopt_shared import week_sampler as _impl

sys.modules[__name__] = _impl
