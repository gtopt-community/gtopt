---
name: gtopt-wsl-setup
description: Set up or troubleshoot gtopt on Windows through WSL2 - install WSL2 and Ubuntu LTS, memory and CPU limits in .wslconfig, the Windows/Linux file boundary, VS Code Remote-WSL, and opening the gtopt GUI from the Windows browser. Use when the user is on Windows or inside WSL.
---

# gtopt on Windows (WSL2)

gtopt runs on Linux. On Windows it runs in WSL2 with Ubuntu LTS; the
GUI opens in the Windows browser.

## Install (Windows side)

The repository has a PowerShell helper that checks or enables WSL2,
installs Ubuntu LTS if missing and runs `install.sh --ai` inside it:

```powershell
# PowerShell; enabling WSL needs an administrator prompt and a reboot
irm https://raw.githubusercontent.com/gtopt-community/gtopt/master/install-wsl.ps1 -OutFile install-wsl.ps1
powershell -ExecutionPolicy Bypass -File install-wsl.ps1
```

By hand, the same steps are:

```powershell
wsl --status                     # is WSL installed, default version 2?
wsl --install -d Ubuntu-24.04    # needs admin; reboot when asked
wsl -d Ubuntu-24.04              # first start: create the Linux user
```

then, inside Ubuntu:

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --ai
```

Ask before any step that needs administrator rights, and explain it.

## Files: keep cases in the Linux home

- Work in `~/gtopt-workspace` (Linux file system). Files under `/mnt/c`
  are slow for gtopt and for git.
- From Windows, the Linux files are at `\\wsl$\Ubuntu-24.04\home\<user>`
  (Explorer) and `explorer.exe .` opens the current Linux folder.

## Memory and cores

WSL2 takes at most half of the RAM by default. Large cases (SDDP,
unit commitment) may need more. `%UserProfile%\.wslconfig` on Windows:

```ini
[wsl2]
memory=24GB
processors=8
```

Then `wsl --shutdown` from PowerShell and start Ubuntu again. Propose
values from the machine's RAM and cores; let the user decide.

## Editors

- VS Code: install the "WSL" extension, then `code .` inside Ubuntu.
- Windows Terminal opens an Ubuntu tab directly.

## GUI from the Windows browser

Start the GUI in Ubuntu (`gtopt_guisrv --port 5001`, see the
`gtopt-gui` skill) and open `http://localhost:5001` in Windows. WSL2
forwards `localhost` by default. If it does not:

1. check `wsl --version` (update with `wsl --update`);
2. check `.wslconfig` for `localhostForwarding=false` or a networking
   mode that disables it;
3. only as a last resort, a Windows port proxy and firewall rule. That
   changes Windows networking: explain it and get an explicit OK first;
   it needs an administrator prompt:

   ```powershell
   netsh interface portproxy add v4tov4 listenaddress=127.0.0.1 listenport=5001 connectaddress=<WSL IP> connectport=5001
   ```

   `hostname -I` in Ubuntu gives the WSL IP. Never bind the GUI to a
   non-loopback address without its access token (see `gtopt-gui`).

## Autostart

The installer can add a systemd user unit for the GUI when systemd is
enabled in WSL (`/etc/wsl.conf`, `[boot]` `systemd=true`). Starting WSL
itself at Windows logon needs a Windows scheduled task: propose it, do
not create it without an explicit OK.
