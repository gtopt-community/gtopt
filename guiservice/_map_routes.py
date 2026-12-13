# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Map view and catalog endpoints of the GUI service (a Flask blueprint).

* ``GET  /api/catalog``            element groups + generated option sections
* ``GET  /api/map/config``         base-map tile layers (licences, attribution)
* ``POST /api/map/geojson``        the case as GeoJSON + layout checks
* ``POST /api/map/export/geojson`` the same, as a ``.geojson`` download
* ``POST /api/map/export/kmz``     a Google Earth ``.kmz`` download

The POST bodies are the GUI case data (as for ``/api/case/preview``);
``?dist_kv_max=<kV>`` sets the upper voltage of the radial
(distribution) part used by the loop / feeder checks.
"""

from __future__ import annotations

import io
import json
import math
import re
from typing import Any

from flask import Blueprint, jsonify, request, send_file

try:
    from guiservice import _geo as geo
    from guiservice._schemas import ELEMENT_GROUPS, OPTION_SECTIONS
    from guiservice._zip_helpers import _build_case_json
except ImportError:  # script mode (cwd inside guiservice/)
    import _geo as geo  # type: ignore[no-redef]
    from _schemas import ELEMENT_GROUPS, OPTION_SECTIONS  # type: ignore[no-redef]
    from _zip_helpers import _build_case_json  # type: ignore[no-redef]

bp = Blueprint("gtopt_map", __name__)

_SAFE_NAME_RE = re.compile(r"[^A-Za-z0-9_.-]+")


def _dist_kv_max() -> float:
    raw = request.args.get("dist_kv_max", "")
    try:
        value = float(raw) if raw else geo.DIST_KV_MAX
    except ValueError:
        value = geo.DIST_KV_MAX
    return value if math.isfinite(value) and value > 0 else geo.DIST_KV_MAX


def _case_from_request() -> tuple[dict[str, Any] | None, str]:
    data = request.get_json(silent=True)
    if not isinstance(data, dict):
        return None, ""
    name = _SAFE_NAME_RE.sub("_", str(data.get("case_name") or "case"))[:80] or "case"
    return _build_case_json(data).get("system", {}), name


@bp.route("/api/catalog", methods=["GET"])
def get_catalog():
    """Element groups (navigation) and the generated option sections."""
    return jsonify({"groups": ELEMENT_GROUPS, "options": OPTION_SECTIONS})


@bp.route("/api/map/config", methods=["GET"])
def map_config():
    """Base layers of the map view and the default radial voltage."""
    return jsonify({"layers": geo.tile_layers(), "dist_kv_max": geo.DIST_KV_MAX})


@bp.route("/api/map/geojson", methods=["POST"])
def map_geojson():
    """The case as a GeoJSON FeatureCollection with its layout checks."""
    system, _ = _case_from_request()
    if system is None:
        return jsonify({"error": "No case data provided"}), 400
    return jsonify(geo.case_geojson(system, dist_kv_max=_dist_kv_max()))


@bp.route("/api/map/export/geojson", methods=["POST"])
def export_geojson():
    """Download the case geometry as ``<case>.geojson``."""
    system, name = _case_from_request()
    if system is None:
        return jsonify({"error": "No case data provided"}), 400
    collection = geo.case_geojson(system, dist_kv_max=_dist_kv_max())
    body = json.dumps(collection, indent=1).encode("utf-8")
    return send_file(
        io.BytesIO(body),
        mimetype="application/geo+json",
        as_attachment=True,
        download_name=f"{name}.geojson",
    )


@bp.route("/api/map/export/kmz", methods=["POST"])
def export_kmz():
    """Download the case geometry as a Google Earth ``<case>.kmz``."""
    system, name = _case_from_request()
    if system is None:
        return jsonify({"error": "No case data provided"}), 400
    collection = geo.case_geojson(system, dist_kv_max=_dist_kv_max())
    if not collection["features"]:
        return jsonify({"error": "The case has no element with a position"}), 400
    try:
        body = geo.to_kmz(collection, name=name)
    except ImportError:
        return jsonify({"error": "KMZ export needs the 'simplekml' package"}), 503
    return send_file(
        io.BytesIO(body),
        mimetype="application/vnd.google-earth.kmz",
        as_attachment=True,
        download_name=f"{name}.kmz",
    )
