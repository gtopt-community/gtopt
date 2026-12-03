# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Deprecated alias of :mod:`rtsgmlc2gtopt` (renamed).

``import rts_gmlc_to_gtopt`` and ``from rts_gmlc_to_gtopt.<sub> import ...`` return the
``rtsgmlc2gtopt`` modules themselves, with a :class:`DeprecationWarning`.
"""

from gtopt_shared.deprecated_alias import alias_package

alias_package(__name__, "rtsgmlc2gtopt")
