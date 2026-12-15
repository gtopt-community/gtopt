"""Economic verification cases of the gtopt LNG terminal model.

A small case description (:mod:`gtopt_lng_econ.model`) is turned into

* a gtopt planning JSON (monolithic or SDDP, :func:`model.to_planning`),
* an independent LP reference solved with scipy's HiGHS
  (:func:`lp_ref.solve`), with the bus prices, tank values, room and
  send-out duals and gas-node prices in gtopt's output units,

and checked against economic plausibility rules
(:mod:`gtopt_lng_econ.checks`).  The cases of the economic matrix live in
:mod:`gtopt_lng_econ.cells`; ``python -m gtopt_lng_econ write`` writes
them under ``cases/lng_econ_*``.
"""

from __future__ import annotations

#: m³ of LNG to MMBtu (21.4 MMBtu/m³, the conversion used by the model's
#: defaults: 3.21 USD/m³ = 0.15 USD/MMBtu).
MMBTU_PER_M3_LNG = 21.4

__all__ = ["MMBTU_PER_M3_LNG"]
