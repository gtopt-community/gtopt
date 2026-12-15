/* gtopt GUI Service – Map view (Leaflet 1.9.4, vendored)
 *
 * The case geometry comes from POST /api/map/geojson (guiservice/_geo.py):
 * buses with WGS84 lat/lon, lines along their route (bus_a -> waypoints
 * -> bus_b), towers of the route as small markers, point elements
 * at their own position or at their bus.  Base layers come from
 * GET /api/map/config (GTOPT_GUI_TILE_LAYERS); tiles are fetched by the
 * browser on demand, never prefetched or cached in bulk (OSM tile policy),
 * with attribution always visible and the Referer sent
 * (referrerPolicy "strict-origin-when-cross-origin" per tile layer, the
 * page itself stays "no-referrer").
 *
 * Results overlays read resultsData.outputs (the wide "uid:N" tables of
 * the results zip): bus prices / voltages, line loading and flow
 * direction, unserved demand, generation, storage state, one time slice
 * (scenario, stage, block) at a time.
 */

/* global L, caseData, resultsData, buildFullCaseData, notify, escapeHtml */

const mapState = {
  map: null,
  config: null,
  geo: null,          // last /api/map/geojson answer
  stale: true,        // case changed since the last fetch
  layers: {},         // overlay groups by kind
  control: null,
  contour: null,
  playTimer: null,
  slices: [],         // result rows of the chosen scenario + stage
};

const MAP_KIND_TITLES = {
  line: "Lines",
  transformer: "Transformers",
  bus: "Buses",
  generator: "Generators",
  demand: "Demands",
  battery: "Storage",
  capacitor: "Capacitors",
  junction: "Hydro",
  reservoir: "Hydro",
  turbine: "Hydro",
  tower: "Towers",
  issues: "Issues",
  results: "Results",
};

// Result choices: [output key, element kind, label, mode].
const MAP_RESULTS = [
  ["Bus/balance_dual", "bus", "Bus price (LMP) [$/MWh]", "price"],
  ["Bus/vsq_sol", "bus", "Bus voltage² [p.u.²]", "voltage2"],
  ["Bus/vac_sol", "bus", "Bus voltage (AC check) [p.u.]", "voltage"],
  ["Bus/theta_sol", "bus", "Bus angle [rad]", "value"],
  ["Line/flow_sol", "line", "Line loading [%] + flow", "loading"],
  ["Line/flowp_sol", "line", "Line loading [%] + flow", "loading"],
  ["Line/loss_sol", "line", "Line losses [MW]", "value"],
  ["Line/switch_sol", "line", "Switch state (closed / open)", "switch"],
  ["Demand/fail_sol", "demand", "Unserved demand [MW]", "size"],
  ["Generator/generation_sol", "generator", "Generation [MW]", "size"],
  ["GeneratorProfile/spillover_sol", "generator_profile", "Curtailment [MW]", "size"],
  ["Battery/energy_sol", "battery", "Storage state [% of emax]", "soc"],
];

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

async function mapLoadConfig() {
  if (mapState.config) return mapState.config;
  try {
    const resp = await fetch("/api/map/config");
    mapState.config = resp.ok ? await resp.json() : { layers: [] };
  } catch (e) {
    mapState.config = { layers: [] };
  }
  return mapState.config;
}

async function mapInit() {
  if (mapState.map) return;
  const cfg = await mapLoadConfig();
  const map = L.map("geoMap", { preferCanvas: true, worldCopyJump: true, zoomControl: true });
  mapState.map = map;
  map.attributionControl.setPrefix(
    '<a href="https://leafletjs.com" title="A JavaScript library for interactive maps">Leaflet</a>');
  const bases = {};
  let first = null;
  for (const layer of cfg.layers || []) {
    let tl;
    if (!layer.url) {
      tl = L.layerGroup();
    } else {
      tl = L.tileLayer(layer.url, {
        attribution: layer.attribution,
        maxZoom: layer.max_zoom || 19,
        // OSM tile policy: send a valid Referer (the page default is
        // no-referrer); tiles are only requested for the visible view.
        referrerPolicy: "strict-origin-when-cross-origin",
        crossOrigin: false,
      });
    }
    bases[layer.name] = tl;
    if (!first) first = tl;
  }
  if (first) first.addTo(map);
  for (const kind of new Set(Object.values(MAP_KIND_TITLES))) {
    mapState.layers[kind] = L.featureGroup().addTo(map);
  }
  const overlays = {};
  for (const [title, group] of Object.entries(mapState.layers)) overlays[title] = group;
  // Collapsed (hover / tap to open) so it never hides the network.
  mapState.control = L.control.layers(bases, overlays, { collapsed: true }).addTo(map);
  L.control.scale({ imperial: false }).addTo(map);
  map.setView([0, 0], 2);
  map.on("moveend", () => {
    if (document.getElementById("mapContour").checked) mapDrawContour();
  });
}

function mapInvalidate() {
  mapState.stale = true;
}

async function mapShow() {
  await mapInit();
  setTimeout(() => mapState.map.invalidateSize(), 50);
  mapFillResultChoices();
  if (mapState.stale) await mapRefresh();
  else mapRedraw();
}

async function mapRefresh() {
  const data = buildFullCaseData();
  try {
    const resp = await fetch("/api/map/geojson", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(data),
    });
    const body = await resp.json();
    if (!resp.ok) {
      notify("Map: " + (body.error || "request failed"), "error");
      return;
    }
    mapState.geo = body;
    mapState.stale = false;
  } catch (e) {
    notify("Map: " + e.message, "error");
    return;
  }
  mapRedraw(true);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

function mapFeatureColour(props, by) {
  if (by === "feeder" && props.feeder !== undefined && props.feeder !== null) {
    return categoricalColour(props.feeder);
  }
  if (by === "island" && props.island !== undefined && props.island !== null) {
    return categoricalColour(props.island);
  }
  return props.colour || "#444";
}

// Eight distinguishable hues (feeders / islands), then repeats.
const CATEGORICAL = ["#1f77b4", "#d62728", "#2ca02c", "#9467bd", "#ff7f0e", "#17becf", "#8c564b", "#e377c2"];
function categoricalColour(i) {
  return CATEGORICAL[Math.abs(Number(i)) % CATEGORICAL.length];
}

function mapPopup(props) {
  const rows = Object.entries(props)
    .filter(([k, v]) => v !== null && v !== undefined && k !== "colour")
    .map(([k, v]) => `<tr><th>${escapeHtml(k)}</th><td>${escapeHtml(typeof v === "number" ? +v.toFixed(4) : v)}</td></tr>`)
    .join("");
  return `<table class="map-popup">${trustedHtml(rows)}</table>`;
}

function mapRedraw(fit) {
  if (!mapState.map || !mapState.geo) return;
  for (const group of Object.values(mapState.layers)) group.clearLayers();
  const by = document.getElementById("mapColourBy").value;
  const showIssues = document.getElementById("mapIssues").checked;
  const res = mapCurrentResult();
  const issues = mapState.layers[MAP_KIND_TITLES.issues];
  const bounds = [];
  mapState.featureIndex = { bus: {}, line: {} };

  // Canvas draws in insertion order: lines, then elements, buses on top.
  const rank = (f) => (f.geometry.type === "LineString" ? 0 : f.properties.kind === "bus" ? 2 : 1);
  const ordered = mapState.geo.features.slice().sort((a, b) => rank(a) - rank(b));
  for (const f of ordered) {
    const p = f.properties;
    const group = mapState.layers[MAP_KIND_TITLES[p.kind] || "Buses"];
    const colour = mapFeatureColour(p, by);
    if (f.geometry.type === "LineString") {
      const latlngs = f.geometry.coordinates.map(([lon, lat]) => [lat, lon]);
      latlngs.forEach((ll) => bounds.push(ll));
      const weight = lineWeight(p);
      const line = L.polyline(latlngs, {
        color: colour,
        weight,
        opacity: p.in_service === false ? 0.35 : 0.9,
        dashArray: p.switchable ? "6 6" : p.in_service === false ? "2 6" : null,
      }).bindPopup(mapPopup(p));
      line.addTo(group);
      mapState.featureIndex.line[p.uid] = { layer: line, props: p, latlngs };
      if (showIssues && (p.length_outlier || p.radial_loop)) {
        L.polyline(latlngs, { color: p.radial_loop ? "#ff00ff" : "#ff3b30", weight: weight + 6, opacity: 0.35 })
          .bindTooltip(p.radial_loop ? "loop in a radial network" : "length vs impedance outlier")
          .addTo(issues);
      }
    } else if (p.kind === "tower") {
      // Route towers: small markers, no fit (the line already spans them).
      const [lon, lat] = f.geometry.coordinates;
      L.circleMarker([lat, lon], {
        radius: 2.5,
        color: "#263238",
        weight: 1,
        fillColor: colour,
        fillOpacity: 1,
      })
        .bindPopup(mapPopup(p))
        .bindTooltip(escapeHtml(towerLabel(p)), { direction: "top" })
        .addTo(group);
    } else {
      const [lon, lat] = f.geometry.coordinates;
      bounds.push([lat, lon]);
      const radius = p.kind === "bus" ? (p.reference ? 6 : 4) : p.at_connection ? 7 : 5;
      const marker = L.circleMarker([lat, lon], {
        radius,
        color: p.kind === "bus" ? "#222" : colour,
        weight: p.kind === "bus" ? 1 : 1.5,
        fillColor: colour,
        fillOpacity: p.at_connection ? 0.35 : 0.9,
        opacity: p.at_connection ? 0.6 : 1,
      }).bindPopup(mapPopup(p)).bindTooltip(escapeHtml(p.name || ""), { direction: "top" });
      marker.addTo(group);
      if (p.kind === "bus") mapState.featureIndex.bus[p.uid] = { layer: marker, props: p, latlng: [lat, lon] };
      else (mapState.featureIndex[p.kind] = mapState.featureIndex[p.kind] || {})[p.uid] = { layer: marker, props: p, latlng: [lat, lon] };
    }
  }
  if (res) mapApplyResult(res);
  else mapClearContour();
  mapRenderLegend(by, res);
  mapRenderChecks();
  if (fit && bounds.length) mapState.map.fitBounds(bounds, { padding: [20, 20], maxZoom: 15 });
  else if (fit) mapState.map.setView([0, 0], 2);
}

// "tower T-12 (line l1)": tower id (else its sequence number) and its line.
function towerLabel(p) {
  const id = p.name !== undefined && p.name !== null ? String(p.name) : "#" + String(p.seq);
  return "tower " + id + " (line " + String(p.line ?? p.line_uid ?? "?") + ")";
}

function lineWeight(p) {
  const kv = p.voltage || 0;
  if (p.kind === "transformer") return 4;
  if (kv >= 330) return 4;
  if (kv >= 132) return 3;
  if (kv >= 36) return 2.5;
  return 2;
}

// ---------------------------------------------------------------------------
// Results overlays
// ---------------------------------------------------------------------------

function mapFillResultChoices() {
  const sel = document.getElementById("mapResult");
  const keep = sel.value;
  const outputs = (typeof resultsData !== "undefined" && resultsData && resultsData.outputs) || {};
  const seen = new Set();
  let html = '<option value="">— none —</option>';
  for (const [key, , label] of MAP_RESULTS) {
    if (!outputs[key] || seen.has(label)) continue;
    seen.add(label);
    html += `<option value="${escapeHtml(key)}">${escapeHtml(label)}</option>`;
  }
  sel.innerHTML = html;
  if ([...sel.options].some((o) => o.value === keep)) sel.value = keep;
  else if (outputs["Bus/balance_dual"]) sel.value = "Bus/balance_dual";
  mapFillTimeChoices();
}

// The ONLY place the map reads solver outputs: resultsData.outputs as
// built by the service's results reader (_zip_helpers._parse_results_zip,
// keys "<Class>/<field>", wide "uid:N" tables).  A change of the output
// file layout is absorbed there, not here.
function mapTable() {
  const key = document.getElementById("mapResult").value;
  const outputs = (typeof resultsData !== "undefined" && resultsData && resultsData.outputs) || {};
  return key && outputs[key] ? { key, table: outputs[key] } : null;
}

function mapFillTimeChoices() {
  const t = mapTable();
  const box = document.getElementById("mapTime");
  if (!t) {
    box.style.display = "none";
    return;
  }
  box.style.display = "";
  const cols = t.table.columns;
  const si = cols.indexOf("scenario");
  const ti = cols.indexOf("stage");
  const uniq = (i) => (i < 0 ? [""] : [...new Set(t.table.data.map((r) => r[i]))]);
  for (const [id, i] of [["mapScenario", si], ["mapStage", ti]]) {
    const sel = document.getElementById(id);
    const keep = sel.value;
    sel.innerHTML = uniq(i).map((v) => `<option value="${escapeHtml(v)}">${escapeHtml(v)}</option>`).join("");
    if ([...sel.options].some((o) => o.value === keep)) sel.value = keep;
  }
}

function mapCurrentResult() {
  const t = mapTable();
  if (!t) return null;
  const spec = MAP_RESULTS.find((r) => r[0] === t.key);
  const cols = t.table.columns;
  const si = cols.indexOf("scenario");
  const ti = cols.indexOf("stage");
  const bi = cols.indexOf("block");
  const scen = document.getElementById("mapScenario").value;
  const stage = document.getElementById("mapStage").value;
  const rows = t.table.data.filter((r) => (si < 0 || String(r[si]) === scen) && (ti < 0 || String(r[ti]) === stage));
  const slider = document.getElementById("mapBlock");
  slider.max = Math.max(0, rows.length - 1);
  if (Number(slider.value) > rows.length - 1) slider.value = 0;
  const row = rows[Number(slider.value)] || null;
  document.getElementById("mapBlockLabel").textContent = row && bi >= 0
    ? `block ${row[bi]} (${Number(slider.value) + 1}/${rows.length})` : "";
  if (!row) return null;
  const values = {};
  cols.forEach((c, i) => {
    const m = /^uid:(.+)$/.exec(String(c));
    if (m && row[i] !== null && row[i] !== "") values[m[1]] = Number(row[i]);
  });
  // The whole slice range (colour scale fixed across blocks).
  let lo = Infinity;
  let hi = -Infinity;
  for (const r of rows) {
    cols.forEach((c, i) => {
      if (/^uid:/.test(String(c))) {
        const v = Number(r[i]);
        if (Number.isFinite(v)) { lo = Math.min(lo, v); hi = Math.max(hi, v); }
      }
    });
  }
  return { key: t.key, kind: spec[1], label: spec[2], mode: spec[3], values, lo, hi };
}

// Sequential (viridis-like) and diverging colour ramps, t in [0, 1].
const RAMP = ["#440154", "#3b528b", "#21918c", "#5ec962", "#fde725"];
const RAMP_LOAD = ["#2c7bb6", "#abd9e9", "#ffffbf", "#fdae61", "#d7191c"];
function rampColour(t, ramp) {
  const r = ramp || RAMP;
  const x = Math.max(0, Math.min(1, Number.isFinite(t) ? t : 0)) * (r.length - 1);
  const i = Math.min(r.length - 2, Math.floor(x));
  const a = hexRgb(r[i]);
  const b = hexRgb(r[i + 1]);
  const f = x - i;
  return `rgb(${Math.round(a[0] + (b[0] - a[0]) * f)},${Math.round(a[1] + (b[1] - a[1]) * f)},${Math.round(a[2] + (b[2] - a[2]) * f)})`;
}
function hexRgb(h) {
  const n = parseInt(h.slice(1), 16);
  return [(n >> 16) & 255, (n >> 8) & 255, n & 255];
}

function mapApplyResult(res) {
  const span = res.hi - res.lo || 1;
  const norm = (v) => (v - res.lo) / span;
  const idx = mapState.featureIndex;
  if (res.kind === "bus") {
    for (const [uid, f] of Object.entries(idx.bus)) {
      let v = res.values[uid];
      if (v === undefined) continue;
      if (res.mode === "voltage2") v = Math.sqrt(Math.max(0, v));
      f.layer.setStyle({ fillColor: rampColour(norm(res.mode === "voltage2" ? v * v : v)), fillOpacity: 1, radius: 7 });
      f.layer.setTooltipContent(`${escapeHtml(f.props.name)}: ${v.toFixed(3)}`);
    }
    if (document.getElementById("mapContour").checked) mapDrawContour(res);
    else mapClearContour();
    return;
  }
  mapClearContour();
  if (res.kind === "line") {
    const arrows = mapState.layers.Results;
    for (const [uid, f] of Object.entries(idx.line)) {
      const v = res.values[uid];
      if (v === undefined) continue;
      if (res.mode === "switch") {
        const closed = v > 0.5;
        f.layer.setStyle({ color: closed ? "#1a7f37" : "#9e9e9e", weight: closed ? 4 : 2, opacity: 1,
          dashArray: closed ? null : "4 6" });
        f.layer.bindTooltip(`${escapeHtml(f.props.name)}: ${closed ? "closed" : "open"}`);
      } else if (res.mode === "loading") {
        const rating = f.props.rating;
        const pct = rating ? (100 * Math.abs(v)) / rating : null;
        const colour = pct === null ? "#888" : rampColour(pct / 100, RAMP_LOAD);
        f.layer.setStyle({ color: colour, weight: pct !== null && pct >= 99.9 ? 6 : 4, opacity: 1 });
        f.layer.bindTooltip(`${escapeHtml(f.props.name)}: ${v.toFixed(1)} MW${pct === null ? "" : ` (${pct.toFixed(0)} %)`}`);
        if (Math.abs(v) > 1e-6) mapFlowArrow(f.latlngs, v > 0, colour).addTo(arrows);
      } else {
        f.layer.setStyle({ color: rampColour(norm(v)), weight: 4, opacity: 1 });
        f.layer.bindTooltip(`${escapeHtml(f.props.name)}: ${v.toFixed(3)}`);
      }
    }
    return;
  }
  // point results: demand / generator / storage, circles sized by value
  let values = res.values;
  if (res.kind === "generator_profile") values = profileValuesByGenerator(res.values);
  const kindIdx = idx[res.kind === "generator_profile" ? "generator" : res.kind] || {};
  const layer = mapState.layers.Results;
  for (const [uid, f] of Object.entries(kindIdx)) {
    const v = values[uid];
    if (v === undefined) continue;
    if (res.mode === "soc") {
      const emax = Number(f.props.emax) || res.hi || 1;
      const pct = (100 * v) / emax;
      f.layer.setStyle({ fillColor: rampColour(pct / 100), fillOpacity: 1, radius: 8 });
      f.layer.setTooltipContent(`${escapeHtml(f.props.name)}: ${v.toFixed(1)} MWh (${pct.toFixed(0)} %)`);
    } else if (Math.abs(v) > 1e-6) {
      const r = 4 + 18 * Math.sqrt(Math.abs(v) / (Math.max(Math.abs(res.hi), Math.abs(res.lo)) || 1));
      const colour = res.key === "Demand/fail_sol" || res.key.startsWith("GeneratorProfile") ? "#d62728" : "#ff7f0e";
      L.circleMarker(f.latlng, { radius: r, color: colour, weight: 1, fillColor: colour, fillOpacity: 0.45 })
        .bindTooltip(`${escapeHtml(f.props.name)}: ${v.toFixed(2)} MW`).addTo(layer);
    }
  }
}

// Generator-profile values keyed by the uid of their generator.
function profileValuesByGenerator(values) {
  const gens = (caseData.system && caseData.system.generator) || [];
  const byName = {};
  for (const g of gens) if (g.name != null) byName[String(g.name)] = g.uid;
  const out = {};
  for (const prof of (caseData.system && caseData.system.generator_profile) || []) {
    const v = values[String(prof.uid)];
    if (v === undefined || prof.generator == null) continue;
    const ref = String(prof.generator);
    const guid = ref in byName ? byName[ref] : ref;
    out[guid] = (out[guid] || 0) + v;
  }
  return out;
}

// Arrow at the middle of a line, pointing bus_a -> bus_b when forward.
function mapFlowArrow(latlngs, forward, colour) {
  const map = mapState.map;
  const pts = latlngs.map((ll) => map.latLngToLayerPoint(ll));
  let total = 0;
  for (let i = 1; i < pts.length; i++) total += pts[i].distanceTo(pts[i - 1]);
  let acc = 0;
  let i = 1;
  for (; i < pts.length; i++) {
    const d = pts[i].distanceTo(pts[i - 1]);
    if (acc + d >= total / 2) break;
    acc += d;
  }
  i = Math.min(i, pts.length - 1);
  const a = pts[i - 1];
  const b = pts[i];
  const seg = a.distanceTo(b) || 1;
  const f = (total / 2 - acc) / seg;
  const mid = map.layerPointToLatLng(L.point(a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f));
  let angle = (Math.atan2(b.y - a.y, b.x - a.x) * 180) / Math.PI;
  if (!forward) angle += 180;
  const icon = L.divIcon({
    className: "flow-arrow",
    html: `<div style="transform: rotate(${escapeHtml(angle.toFixed(1))}deg); color: ${escapeHtml(colour)}">&#10148;</div>`,
    iconSize: [16, 16],
    iconAnchor: [8, 8],
  });
  return L.marker(mid, { icon, interactive: false, keyboard: false });
}

// Inverse-distance-weighted price surface over the visible map, drawn
// from the bus values (a picture, not a model: it shows the spatial
// price pattern, e.g. where congestion splits the network).
function mapDrawContour(resArg) {
  const res = resArg || mapCurrentResult();
  mapClearContour();
  if (!res || res.kind !== "bus") return;
  const map = mapState.map;
  const size = map.getSize();
  const step = 6;
  const w = Math.ceil(size.x / step);
  const h = Math.ceil(size.y / step);
  const pts = [];
  for (const [uid, f] of Object.entries(mapState.featureIndex.bus)) {
    const v = res.values[uid];
    if (v === undefined) continue;
    const p = map.latLngToContainerPoint(f.latlng);
    pts.push([p.x / step, p.y / step, v]);
  }
  if (pts.length < 2) return;
  const canvas = document.createElement("canvas");
  canvas.width = w;
  canvas.height = h;
  const ctx = canvas.getContext("2d");
  const img = ctx.createImageData(w, h);
  const span = res.hi - res.lo || 1;
  for (let y = 0; y < h; y++) {
    for (let x = 0; x < w; x++) {
      let num = 0;
      let den = 0;
      let near = Infinity;
      for (const [px, py, v] of pts) {
        const d2 = (px - x) ** 2 + (py - y) ** 2 + 0.25;
        near = Math.min(near, d2);
        const wgt = 1 / (d2 * d2);
        num += wgt * v;
        den += wgt;
      }
      const t = (num / den - res.lo) / span;
      const rgb = rampColour(t).match(/\d+/g).map(Number);
      const o = (y * w + x) * 4;
      img.data[o] = rgb[0];
      img.data[o + 1] = rgb[1];
      img.data[o + 2] = rgb[2];
      // fade out far from any bus
      img.data[o + 3] = Math.round(150 * Math.exp(-near / 400));
    }
  }
  ctx.putImageData(img, 0, 0);
  mapState.contour = L.imageOverlay(canvas.toDataURL(), map.getBounds(), { opacity: 0.8, interactive: false });
  mapState.contour.addTo(map);
  mapState.contour.bringToBack();
}

function mapClearContour() {
  if (mapState.contour) {
    mapState.map.removeLayer(mapState.contour);
    mapState.contour = null;
  }
}

function mapTogglePlay() {
  const btn = document.getElementById("mapPlay");
  if (mapState.playTimer) {
    clearInterval(mapState.playTimer);
    mapState.playTimer = null;
    btn.textContent = "▶";
    return;
  }
  btn.textContent = "⏸";
  mapState.playTimer = setInterval(() => {
    const s = document.getElementById("mapBlock");
    s.value = Number(s.value) >= Number(s.max) ? 0 : Number(s.value) + 1;
    mapRedraw();
  }, 700);
}

// ---------------------------------------------------------------------------
// Legend, checks, export
// ---------------------------------------------------------------------------

function mapRenderLegend(by, res) {
  const box = document.getElementById("mapLegend");
  let html = "<h4>Legend</h4>";
  if (res) {
    const lo = res.mode === "voltage2" ? Math.sqrt(Math.max(0, res.lo)) : res.lo;
    const hi = res.mode === "voltage2" ? Math.sqrt(Math.max(0, res.hi)) : res.hi;
    const ramp = res.mode === "loading" ? RAMP_LOAD : RAMP;
    html += `<div><b>${escapeHtml(res.label)}</b></div>`;
    if (res.mode !== "switch") html += `<div class="legend-ramp" style="background: linear-gradient(to right, ${escapeHtml(ramp.join(","))})"></div>`;
    html += res.mode === "switch"
      ? '<div><span class="swatch" style="background:#1a7f37"></span>closed</div><div><span class="swatch" style="background:#9e9e9e"></span>open</div>'
      : res.mode === "loading"
      ? '<div class="legend-scale"><span>0 %</span><span>50 %</span><span>100 %</span></div>'
      : `<div class="legend-scale"><span>${escapeHtml(lo.toFixed(2))}</span><span>${escapeHtml(hi.toFixed(2))}</span></div>`;
  }
  if (by === "voltage") {
    const classes = [["≥ 550 kV", "#00c1cf"], ["330–550", "#b54eb2"], ["220–330", "#c73030"],
      ["132–220", "#b55d00"], ["52–132", "#b59f10"], ["25–52", "#55b555"], ["10–25", "#6e97b8"], ["< 10 kV", "#7a7a85"]];
    html += classes.map(([t, c]) => `<div><span class="swatch" style="background:${escapeHtml(c)}"></span>${escapeHtml(t)}</div>`).join("");
    html += '<div><span class="swatch" style="background:#9c27b0"></span>transformer</div>';
  } else {
    html += `<div class="help-text">Colour = ${escapeHtml(by)} id</div>`;
  }
  html += '<div class="help-text">Faded markers sit at their bus (no own position). Dashed lines: switchable.</div>';
  box.innerHTML = html;
}

function mapRenderChecks() {
  const box = document.getElementById("mapChecks");
  const c = mapState.geo.checks || {};
  const s = c.summary || {};
  const item = (n, text, list) => {
    const all = list || [];
    const names = all.slice(0, 12).map((e) => String(e.name ?? e.head ?? e.uid ?? "")).join(", ")
      + (all.length > 12 ? ", …" : "");
    const small = names ? trustedHtml(`<br><small>${escapeHtml(names)}</small>`) : "";
    return `<li class="${n ? "check-warn" : "check-ok"}"><b>${escapeHtml(n)}</b> ${escapeHtml(text)}${trustedHtml(small)}</li>`;
  };
  let html = `<h4>Layout checks</h4><ul class="map-checks">
    <li class="${s.placed_buses ? "check-ok" : "check-warn"}"><b>${escapeHtml(s.placed_buses || 0)}/${escapeHtml(s.buses || 0)}</b> buses placed</li>`;
  html += item(s.unplaced || 0, "elements without a position", c.unplaced);
  html += item((c.invalid || []).length, "invalid coordinates", c.invalid);
  html += item(Math.max(0, (s.islands || 0) - 1), "extra islands (" + (s.islands || 0) + " in total)", (c.islands || []).slice(1));
  html += item(s.radial_loops || 0, "loops in radial (distribution) parts", (c.radial_loops || []).map((l) => ({ name: l.lines.join("-") })));
  html += item(s.length_outliers || 0, "lines whose impedance does not match their length", c.length_outliers);
  html += `<li class="check-ok"><b>${escapeHtml(s.feeders || 0)}</b> distribution feeders</li></ul>`;
  if (!s.placed_buses) {
    html += `<p class="help-text">No bus has a position yet.  Add <code>lat</code> / <code>lon</code>
      (WGS84 decimal degrees) to the buses (Location fields in the Bus cards), or import them with
      a converter (opendss2gtopt --buscoords, gridrecon2gtopt).</p>`;
  }
  box.innerHTML = html;
}

async function mapExport(fmt) {
  const data = buildFullCaseData();
  try {
    const resp = await fetch("/api/map/export/" + fmt, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(data),
    });
    if (!resp.ok) {
      const err = await resp.json();
      notify("Export failed: " + (err.error || resp.status), "error");
      return;
    }
    const blob = await resp.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = (data.case_name || "case") + "." + fmt;
    a.click();
    URL.revokeObjectURL(url);
  } catch (e) {
    notify("Export failed: " + e.message, "error");
  }
}
