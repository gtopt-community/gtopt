# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Node-price post-processing of solved gtopt cases.

* :mod:`gtopt_node_price.expected_cmg` -- expected nodal marginal cost
  per bus, stage and block (probability-weighted mean and standard
  deviation of ``Bus/balance_dual``) with the bus energy;
* :mod:`gtopt_node_price.prices` -- PNCP-type formulas: basic energy
  price, peak power price, mean basic price, market band.
"""

__version__ = "0.1.0"
