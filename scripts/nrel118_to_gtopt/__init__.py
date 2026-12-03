# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Deprecated alias of :mod:`nrel2gtopt` (renamed).

``import nrel118_to_gtopt`` and ``from nrel118_to_gtopt.<sub> import ...`` return the
``nrel2gtopt`` modules themselves, with a :class:`DeprecationWarning`.
"""

from gtopt_shared.deprecated_alias import alias_package

alias_package(__name__, "nrel2gtopt")
