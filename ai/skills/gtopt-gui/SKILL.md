---
name: gtopt-gui
description: Start, stop, check and autostart the gtopt GUI (guiservice web app) natively on Linux or inside WSL, and open it from a browser. Use when the user wants the graphical interface, the GUI does not load, or asks about ports, autostart or remote access.
---

# gtopt GUI (guiservice)

The GUI is a Flask web app for creating, editing and viewing gtopt cases
and results. `install.sh --ai` installs it into the Python tools venv
and writes the launcher `~/opt/gtopt/bin/gtopt_guisrv` (`$GTOPT_HOME/bin`).

## Start and open

```bash
gtopt_guisrv --port 5001            # binds 127.0.0.1 only
```

Open `http://localhost:5001` (on WSL, in the Windows browser). Check it
from a terminal:

```bash
curl -fsS http://127.0.0.1:5001/api/schemas >/dev/null && echo GUI up
```

## Autostart (systemd user unit)

If the installer created the unit:

```bash
systemctl --user status gtopt-guiservice
systemctl --user restart gtopt-guiservice
systemctl --user disable --now gtopt-guiservice   # turn autostart off
journalctl --user -u gtopt-guiservice -n 50       # logs
```

To add it later: `install.sh --ai --skip gtopt,python,tools,package,workspace,examples --gui-autostart`.

## Security

- The GUI binds `127.0.0.1` by default. Keep it that way.
- Binding another address (`--host`) requires an access token
  (`GTOPT_GUI_AUTH_TOKEN`, or the login link printed at start-up); a TLS
  reverse proxy is the better option for remote use. Ask before
  opening a port or changing a firewall.
- Never run it with `--debug` / `FLASK_DEBUG=1` outside local
  development: the debugger allows code execution.

All settings are environment variables (`GTOPT_GUI_PORT`,
`GTOPT_GUI_HOST`, `GTOPT_GUI_AUTH`, ...), documented in
`guiservice/INSTALL.md` of the gtopt repository.

## Troubleshooting

- `gtopt_guisrv: command not found`: open a new terminal or run
  `. ~/opt/gtopt/env`, or rerun `install.sh --ai`.
- Port in use: `ss -ltnp | grep 5001`; start on another port.
- Missing Python packages: rerun `install.sh --ai` (step python).
- Logs: `~/.local/state/gtopt/guiservice.log`.
