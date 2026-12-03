# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""MATPOWER radial distribution cases to gtopt LinDistFlow plannings.

Builds the published distribution reconfiguration benchmarks (Baran & Wu
33-bus ``case33bw``, the 69-bus feeder ``case69`` with its five ties,
Mantovani's 136-bus ``case136ma``) as gtopt plannings with
``network_model = "lindistflow"``, switchable branches and
``ldf_radiality``, solves them with gtopt and checks the chosen
configuration with an exact AC power flow (backward/forward sweep).

The MATPOWER files are fetched at run time from the pinned MATPOWER
release (BSD-3-Clause) and cached; nothing is stored in the repository
except the derived ``cases/ldf_recon33bw`` planning.  See
:mod:`mpdist2gtopt.cases` for the published reference numbers.
"""

from __future__ import annotations

__version__ = "0.1.0"
