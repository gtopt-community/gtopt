# gtopt_gui - Standalone GUI Launcher

A command-line launcher for the GTOpt GUI service that provides a kiosk-like
web interface for editing GTOpt configuration files.

## Installation

### Option 1: Install guiservice only (Recommended)

Install just the GUI service without the GTOpt binary:

```bash
# Build and install guiservice
cd gtopt
cmake -S guiservice -B build-gui
sudo cmake --install build-gui

# Install Python dependencies for the GUI
pip3 install -r /usr/local/share/gtopt/guiservice/requirements.txt
```

### Option 2: Install with standalone GTOpt binary

If you've already built the standalone GTOpt binary, you can install it first,
then install guiservice separately:

```bash
# Build and install gtopt standalone binary
CC=gcc-14 CXX=g++-14 cmake -S standalone -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
sudo cmake --install build

# Then install guiservice
cmake -S guiservice -B build-gui
sudo cmake --install build-gui

# Install Python dependencies for the GUI
pip3 install -r /usr/local/share/gtopt/guiservice/requirements.txt
```

After installation:
- The `gtopt_gui` launcher is installed to `/usr/local/bin/gtopt_gui`
- The GUI service files are installed to `/usr/local/share/gtopt/guiservice`
- No modification to your shell or Python environment is required
- The guiservice installation is completely independent of the GTOpt binary

## Requirements

- Python 3.10 or later
- Python packages: Flask, pandas, pyarrow, requests (see `guiservice/requirements.txt`)
- A web browser (Chrome/Chromium recommended for app mode)
- (Optional) Webservice for running optimizations - auto-started if installed
- (Optional) GTOpt binary for solving cases - automatically detected if installed

## Usage

### Basic usage - Fully Integrated Experience

Launch the GUI with auto-start webservice:

```bash
gtopt_gui
```

This opens your web browser to the GUI interface where you can:
- Create a new case from scratch
- Upload an existing case ZIP file
- Edit system elements, simulation parameters, and options
- **Submit cases for optimization** (uses auto-started webservice)
- **View optimization results** (retrieved from webservice)
- Download the case as a ZIP file

**Zero Configuration Required**: If you have installed both guiservice and webservice:
- The webservice is automatically started in the background
- The GTOpt binary is automatically detected
- All components work together seamlessly
- Clean shutdown when you press Ctrl+C

### With a configuration file

```bash
gtopt_gui system_c0.json
```

This starts the GUI (and webservice) and displays instructions for uploading your
configuration file. The GUI will show the path to your config file so you can
easily locate it in the file picker.

### Advanced Options

#### Specify custom ports

```bash
gtopt_gui --port 5001                    # GUI on port 5001
gtopt_gui --webservice-port 8080         # Webservice on port 8080
```

#### Disable webservice auto-start

If you want to use an external webservice or don't need solve functionality:

```bash
gtopt_gui --no-webservice
```

#### Use an external webservice

```bash
gtopt_gui --webservice-url http://remote-server:3000
```

This connects the GUI to a webservice running on a different machine.

### Run without opening a browser

```bash
gtopt_gui --no-browser
```

This starts the service but doesn't open a browser. Useful if you want to
manually open the browser, or reach it from another machine through an SSH
tunnel (`ssh -L PORT:127.0.0.1:PORT host`) — the service only listens on
`127.0.0.1`.

### Debug mode (local development only — not for normal use)

```bash
gtopt_gui --debug
```

Runs Flask in debug mode with auto-reload.  **Local development only** — the
Werkzeug debugger allows arbitrary code execution.  `gtopt_gui` always binds the
GUI service to `127.0.0.1`; never use debug mode on a shared or exposed host.

## Options

```
gtopt_gui [options] [config_file]

Positional arguments:
  config_file              Path to gtopt configuration JSON file (optional)

Options:
  --port PORT              Port for the GUI service (default: auto-select)
  --webservice-port PORT   Port for the webservice (default: 3000)
  --no-browser             Don't open a web browser automatically
  --no-app-mode            Deprecated alias for regular browser mode
  --app-mode               Try to open browser in app/kiosk mode
  --no-webservice          Don't auto-start the webservice
  --webservice-url URL     Use external webservice at this URL
  --debug                  Run Flask in debug mode (local development only)
  --python PYTHON          Python executable for the guiservice app
                           (default: current interpreter or GTOPT_GUI_PYTHON)
  --ui-plus                Launch the GUI Plus (Next.js) front-end next to the
                           Flask guiservice and open it instead of the legacy UI
  --ui-plus-port PORT      Port of the GUI Plus front-end (default: 5002)
  --ui-plus-dev            Run GUI Plus in `next dev` mode (default: `next start`)
  -h, --help               Show help message
```

## Features

- **Fully Integrated**: Auto-starts webservice for solving optimization cases
- **Zero Configuration**: Automatically detects GTOpt binary and webservice
- **Standalone operation**: Runs entirely in user space, no root required
- **Auto port selection**: Automatically finds available ports if not specified
- **Browser compatibility first**: Opens in regular browser mode by default;
  `--app-mode` is available for kiosk-style launch
- **Graceful shutdown**: Press Ctrl+C to stop all services cleanly
- **Cross-platform**: Works on Ubuntu, macOS, and WSL
- **Modular**: Webservice runs in separate process, clean separation of concerns

## Complete Workflow - Edit, Solve, View Results

With the integrated webservice, you can now complete the entire workflow without
leaving the GUI:

### 1. Create or Upload a Case

```bash
gtopt_gui
```

- Click "Upload Case" to import an existing case ZIP
- Or create a new case from scratch using the GUI forms

### 2. Edit the Case

- Add/edit buses, generators, storage, demands, etc.  The navigation
  lists every element type of the model (generated from the JSON
  contract, `guiservice/data/element_catalog.json`), grouped by domain,
  with a filter box; types the case does not use are hidden until
  "show all types" is ticked or the filter matches.
- Each card shows the main fields with units and a tooltip (description
  and default); the other fields sit under "More fields".  Reference
  fields (`bus`, `junction`, ...) suggest the names of the case's
  elements.  Schedules accept a number, a JSON array or a file name.
- Configure simulation parameters (horizon, intervals, etc.)
- Set solver options; "All options" lists every option section of the
  contract.

After a JSON contract change, regenerate the catalog with
`python -m guiservice.catalog_gen --update` (the GUI tests fail while it
is stale).

### 3. Submit for Optimization

- Click "Submit for Solving" button
- The case is automatically sent to the local webservice
- You receive a job token to track progress

### 4. Monitor Progress

- The GUI polls the webservice automatically
- View job status: pending → running → completed/failed

### 5. View Results

- Once completed, results are automatically retrieved
- View generation schedules, storage levels, demand fulfillment
- See charts and tables in the GUI

All of this happens seamlessly without any manual configuration!

## Map view

The **Map** tab draws the case on a geographic map (Leaflet 1.9.4,
bundled in `static/vendor/leaflet`, no CDN).  Positions are the optional
geographic metadata of the input model (`docs/input-data.md` §3.0):
WGS84 decimal degrees `lat` / `lon` on buses and point elements and
the `waypoints` (route) of lines: interior vertices from `bus_a` to
`bus_b`, each a plain point or a tower.  They never change the LP.  An element without a
position is drawn faded at its bus (generator, demand, battery,
capacitor), its generator (turbine) or its junction (reservoir).

- **Layers**: lines and transformers coloured by voltage class
  (OpenInfraMap palette), generators by technology, demands, storage,
  hydro; colour by feeder or island instead of voltage.  A line is drawn
  along its waypoints; every tower (`kind: "tower"`) gets a
  small marker whose tooltip shows the tower id and line and whose
  popup lists all its attributes (plain route points get no marker).
- **Layout checks** (side panel, highlighted on the map): elements
  without a position, invalid coordinates, islands, loops in the radial
  (distribution) part — buses at or below `dist_kv_max` kV (default 36)
  or with `network_model: lindistflow`; switchable lines are excluded
  from the loop check — and lines whose reactance per km is more than
  4x off the median of their voltage class (wrong coordinates or wrong
  impedance).
- **Results** (after a solve or "View Results"): bus prices
  (`Bus/balance_dual`) with an optional interpolated price surface,
  voltages, line loading [%] with flow arrows, unserved demand,
  generation, curtailment and storage state, one (scenario, stage,
  block) at a time with a block slider and play button.
- **Export**: GeoJSON (RFC 7946, with the layout checks as a foreign
  member; 2-D `[lon, lat]` coordinates; lines as LineStrings from the
  `bus_a` position through the waypoints to the `bus_b` position, towers
  as `tower` Point features with `line`, `seq`, `name`, `elevation`,
  `structure_type`, `attachment`, `structure_height`) and Google Earth KMZ (folders per
  element kind incl. Towers, technology sub-folders, styles by voltage) — `POST /api/map/export/geojson`,
  `POST /api/map/export/kmz`.

### Base maps and tile licences

Tiles are fetched by the browser directly from the tile server, only
for the visible view (no proxy, no prefetch, no bulk download), with
the attribution always shown and the page origin sent as Referer, as
the [OSM tile usage policy](https://operations.osmfoundation.org/policies/tiles/)
requires.  The page's Content-Security-Policy admits images from the
configured tile origins only.

| Preset | Source | Licence |
|--------|--------|---------|
| `osm` (default) | OpenStreetMap standard tiles | ODbL data, OSMF tile usage policy |
| `s2cloudless_2016` (default) | EOX Sentinel-2 cloudless 2016 | CC BY 4.0 |
| `s2cloudless_latest` | EOX Sentinel-2 cloudless 2025 | CC BY-NC-SA 4.0 — non-commercial only |
| `esri_imagery` | Esri World Imagery | Esri terms (attribution; check your use case) |
| `opentopomap` | OpenTopoMap | CC BY-SA 3.0 |
| `none` | no base map (always offered) | — |

Choose them with `GTOPT_GUI_TILE_LAYERS` (comma list of presets and/or
JSON files with custom layers `[{"id", "name", "url", "attribution",
"max_zoom", "licence"}]`, e.g. a self-hosted tile server for offline
networks).  `GTOPT_GUI_TILES=off` disables every remote layer.

```bash
GTOPT_GUI_TILE_LAYERS=osm,opentopomap gtopt_gui
GTOPT_GUI_TILE_LAYERS=$HOME/tiles.json gtopt_gui   # own tile server
GTOPT_GUI_TILES=off gtopt_gui                      # no remote tiles
```

## Working with Config Files

The GUI service doesn't load config files directly from the command line.
Instead, it provides a web interface where you can:

1. **Upload a case**: Click "Upload Case" and select a ZIP file containing
   your system JSON and input data files (Parquet or CSV).

2. **Edit the case**: Use the web interface to modify system elements,
   simulation settings, and options.

3. **Solve the case**: Click "Submit for Solving" to run optimization
   (requires webservice - auto-started by default).

4. **View results**: Once solving completes, view results directly in the GUI
   with interactive charts and tables.

5. **Download**: Click "Download ZIP" to save your case or results.

## Examples

### Complete workflow with integrated services

```bash
# Start GUI with webservice
gtopt_gui

# In the browser:
# 1. Upload or create a case
# 2. Edit system elements
# 3. Click "Submit for Solving"
# 4. Wait for completion
# 5. View results
```

### Basic workflow without solving

```bash
# 1. Start the GUI
gtopt_gui

# 2. In the browser:
#    - Click "Upload Case"
#    - Navigate to your case directory and select the ZIP file
#    - Edit as needed
#    - Click "Download ZIP" to save

# 3. Run gtopt on the downloaded case
unzip my_case.zip
cd my_case
gtopt system.json

# 4. View results in the GUI
cd ..
zip -r results.zip my_case/output
# Upload results.zip via "View Results" button
```

### With an existing case

```bash
cd /path/to/my/cases/c0
gtopt_gui system_c0.json

# The terminal will show:
# "To work with your configuration file (system_c0.json):
#   1. Click the 'Upload Case' button
#   2. Navigate to and select: /path/to/my/cases/c0/system_c0.json"
```

### Custom port for remote access

```bash
gtopt_gui --port 8080 --no-browser

# Connect from another machine:
# http://your-machine-ip:8080
```

## Troubleshooting

### "Webservice not available. Solve functionality disabled."

This message appears when the webservice is not installed or failed to start.

**Solutions:**
1. Install the webservice:
   ```bash
   cmake -S webservice -B build-web
   sudo cmake --install build-web
   cd /usr/local/share/gtopt/webservice
   npm install && npm run build
   ```

2. Or use an external webservice:
   ```bash
   gtopt_gui --webservice-url http://localhost:3000
   ```

### "Warning: GTOpt binary not found"

The webservice will start but solving will fail without the GTOpt binary.

**Solutions:**
1. Install GTOpt standalone:
   ```bash
   cmake -S standalone -B build
   cmake --build build
   sudo cmake --install build
   ```

2. Or set the binary location:
   ```bash
   export GTOPT_BIN=/path/to/gtopt
   gtopt_gui
   ```

### Webservice fails to start

If you see "Failed to start webservice", check:

1. Node.js and npm are installed:
   ```bash
   node --version
   npm --version
   ```

2. Webservice is built:
   ```bash
   ls -la /usr/local/share/gtopt/webservice/.next
   ```

3. Port 3000 is not already in use:
   ```bash
   gtopt_gui --webservice-port 8080
   ```

### Browser doesn't open in app mode

App mode requires Chrome or Chromium and is only used when `--app-mode` is set.
If not available:
- The browser opens in a regular tab instead
- Omit `--app-mode` (default behavior) for maximum compatibility

## Architecture

The integrated `gtopt_gui` consists of three components:

1. **GUI Service (Flask)**: Provides the web interface and API for case editing
   - Runs on auto-selected port (or specified with `--port`)
   - Located in guiservice/

2. **Webservice (Next.js)**: Handles job submission and execution
   - Runs on port 3000 (or specified with `--webservice-port`)
   - Auto-started by gtopt_gui (unless `--no-webservice`)
   - Located in webservice/

3. **GTOpt Binary**: The optimization solver
   - Auto-detected in PATH or common locations
   - Called by webservice to solve cases

All three components are automatically started and coordinated by `gtopt_gui`.
On exit (Ctrl+C), all processes are cleanly terminated.

## Platform Support

### "Required Python packages are not installed"

Install the dependencies:

```bash
pip3 install -r /usr/local/share/gtopt/guiservice/requirements.txt
```

Or use a virtual environment:

```bash
python3 -m venv ~/.gtopt-gui-venv
source ~/.gtopt-gui-venv/bin/activate
pip install -r /usr/local/share/gtopt/guiservice/requirements.txt
```

Then run `gtopt_gui` from within the activated environment.

### "Address already in use"

Another process is using the port. Either:
- Stop the other process, or
- Use a different port: `gtopt_gui --port 5002`

### Browser doesn't open

Use the `--no-browser` flag and manually open the URL shown in the terminal.

## How It Works

The `gtopt_gui` command:

1. Locates the guiservice directory (installed alongside the GTOpt binary)
2. Finds an available TCP port (or uses the one specified with `--port`)
3. Starts the Flask application on that port
4. Opens your default web browser to the GUI interface
5. Monitors the Flask process and displays its logs
6. Gracefully shuts down the Flask process when you press Ctrl+C

## Platform Support

- **Ubuntu / Debian**: Fully supported
- **macOS**: Fully supported
- **WSL (Windows Subsystem for Linux)**: Fully supported
- **Windows**: Supported via `gtopt_gui.bat` (requires Python installation)

### Windows Usage

On Windows (not WSL), use the batch script:

```cmd
gtopt_gui.bat
gtopt_gui.bat system_c0.json
```

The batch script (`gtopt_gui.bat`) provides the same functionality as the Unix
shell script and is installed alongside the GTOpt binary on Windows.

**Note**: On Windows, make sure Python is installed and available in your PATH.
Download Python from [python.org](https://www.python.org/) if needed.

## Security

The GUI service has no user accounts.  On loopback it is open (local,
single-user use); on any other bind address it requires a shared **access
token** (`GTOPT_GUI_AUTH=auto`, the default; `GTOPT_GUI_AUTH_TOKEN`, or a
generated one whose login link is printed at start-up).  See
[README.md](README.md) and [INSTALL.md](INSTALL.md) for the token settings.

- **Loopback by default.** `app.py`, `gtopt_guisrv` and `gtopt_gui` bind to
  `127.0.0.1` (override with `--host` / `GTOPT_GUI_HOST`).  To use the GUI from
  another machine prefer an SSH tunnel
  (`ssh -L 5001:127.0.0.1:5001 server`) or an authenticating TLS reverse
  proxy; binding `0.0.0.0` exposes every endpoint to the network.
- **Debug mode is for local development only.** The Werkzeug debugger allows
  arbitrary code execution, so `--debug` / `FLASK_DEBUG=1` is refused unless
  the service is bound to a loopback address.  Never enable it on a server.
- **Webservice URL (SSRF guard).** `POST /api/solve/config` only accepts
  `http`/`https` URLs without credentials, query or fragment whose host is
  loopback, the host of `GTOPT_WEBSERVICE_URL`, or listed in
  `GTOPT_GUI_ALLOWED_WEBSERVICE_HOSTS` (comma-separated `host` or
  `host:port` entries, e.g. `solver.lan,10.0.0.7:3000`).  Loopback URLs
  are limited to the port of `GTOPT_WEBSERVICE_URL` (default 3000) or a
  loopback `host:port` listed there, so another local user cannot redirect
  the GUI (and the forwarded API token) to a port of their own.
- **Host header (DNS rebinding guard).** Requests whose `Host` is not
  `localhost` / `127.0.0.1` / `[::1]` (on the GUI port), the concrete
  `GTOPT_GUI_HOST` bind address, or an entry of `GTOPT_GUI_ALLOWED_HOSTS`
  (comma-separated `host` or `host:port`) get `403`.  When serving under
  another name (reverse proxy, LAN hostname) list it there.
- **CSRF header.** Every non-GET/HEAD/OPTIONS request must carry
  `X-GTOpt-GUI` (the bundled UIs send it); scripted clients add
  `-H "X-GTOpt-GUI: 1"`.
- **Webservice API token.** When `GTOPT_WEBSERVICE_API_TOKEN` is set, the GUI
  forwards it to the webservice as `Authorization: Bearer <token>`.
- **`POST /api/shutdown`** is accepted either with the secret configured in
  `GTOPT_GUI_SHUTDOWN_TOKEN` (`X-GTOpt-Shutdown-Token: <token>` or
  `Authorization: Bearer <token>`, compared in constant time), or from a
  direct loopback client (no `X-Forwarded-For`/`Forwarded` header) that sends
  the `X-GTOpt-GUI` header used by the bundled UI (CSRF guard).

## See Also

- [README.md](README.md) - Full GUI service documentation
- [INSTALL.md](INSTALL.md) - Detailed installation guide
- [../USAGE.md](../docs/usage.md) - GTOpt command-line usage
