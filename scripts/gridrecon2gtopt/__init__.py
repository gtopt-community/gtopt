# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gridrecon2gtopt -- distribution networks reconstructed from public data.

First application: the Sistema Mediano de Aysén (``cases/aysen_sea``).
The package bundles no data; every reader takes a path (the study config
gives them relative to ``data_root``):

* SEC distribution-asset pilot (Esri Chile, ArcGIS Online): distribution
  transformers with kVA, pole coordinates and feeder id
  (``TRANSFORMADOR_DISTRIBUIDORA``), customer counts per transformer
  (aggregates of the ``Empalme`` layer; never customer rows);
* SEC VNR installations inventory (Dec 2020): km of MT / BT conductor and
  transformer counts per comuna (validation of the reconstruction);
* CNE ``EyP2020.csv`` or the Energía Abierta regulated billing: sales
  per comuna;
* CNE Sistemas Medianos: daily gross generation per technology,
  representative blocks of the year (:mod:`gridrecon2gtopt.blocks`);
* OpenStreetMap (ODbL): roads and streets, the routes of the feeders.

Pipeline::

    python -m gridrecon2gtopt build --config study.json -o case_dir
    python -m gridrecon2gtopt validate --config study.json -r case_dir

Steps: transformers -> feeders (``Alimentador_id``) -> one radial tree per
feeder (Steiner tree over the street graph plus terminal links, rooted at
the feeder head) -> conductor sizing by downstream kVA -> loads
calibrated to the published sales -> gtopt JSON in one of three network
variants: ``mixed`` (DC transmission, LinDistFlow feeders), ``ldf`` (all
LinDistFlow) or ``dc_equiv`` (DC transmission, each feeder an equivalent
load); see :mod:`gridrecon2gtopt.case`.
"""

from gridrecon2gtopt.geo import LocalProjection, haversine_m
from gridrecon2gtopt.topology import FeederTree, build_feeder_tree

__all__ = ["FeederTree", "LocalProjection", "build_feeder_tree", "haversine_m"]
