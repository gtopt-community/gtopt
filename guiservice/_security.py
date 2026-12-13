"""Alias of :mod:`gtopt_shared.gui_security` (moved there, one implementation).

``import guiservice._security`` / ``import _security`` return the shared
module itself, so attribute patches in tests reach the real code.
"""

from __future__ import annotations

import os
import sys

# scripts/ in the source tree, share/gtopt/scripts/ when installed (as in
# _zip_helpers.py).
_SCRIPTS_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts")
sys.path[:0] = [d for d in (_SCRIPTS_DIR,) if d not in sys.path]

# pylint: disable=wrong-import-position
from gtopt_shared import gui_security  # noqa: E402

sys.modules[__name__] = gui_security
