# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
<#
.SYNOPSIS
  Set up gtopt and its AI working environment on Windows through WSL2.

.DESCRIPTION
  1. Checks WSL2; if it is missing, explains what enabling it does and,
     after you confirm, runs `wsl --install --no-distribution` (needs an
     administrator prompt and usually a reboot).
  2. Installs Ubuntu LTS (default Ubuntu-24.04) if it is missing.
  3. Runs `install.sh --ai` inside Ubuntu (interactive unless -Yes).
  4. Prints the next steps.

  It changes nothing else: no registry edits, no firewall rules, no port
  proxy, no scheduled tasks.  It never asks for or stores passwords or
  API keys.

.EXAMPLE
  irm https://raw.githubusercontent.com/gtopt-community/gtopt/master/install-wsl.ps1 -OutFile install-wsl.ps1
  powershell -ExecutionPolicy Bypass -File install-wsl.ps1

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File install-wsl.ps1 -Profile minimal -Yes
#>
[CmdletBinding()]
param(
  # WSL distribution to use or install.
  [string]$Distro = 'Ubuntu-24.04',
  # install.sh --ai profile: minimal, analyst, team or dev.
  [ValidateSet('minimal', 'analyst', 'team', 'dev')]
  [Alias('Profile')]
  [string]$SetupProfile = 'analyst',
  # Unattended: pass --yes to install.sh (questions take their default).
  [switch]$Yes,
  # Extra arguments for install.sh --ai (e.g. '--team-repo URL').
  [string[]]$InstallArgs = @(),
  # Where install.sh comes from.
  [string]$InstallerUrl = 'https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh'
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Write-Step([string]$Text) { Write-Host "==> $Text" -ForegroundColor Cyan }

function Confirm-Step([string]$Question) {
  if ($Yes) { Write-Host "  $Question [Y/n] yes (-Yes)"; return $true }
  $answer = Read-Host "  $Question [Y/n]"
  return ($answer -eq '' -or $answer -match '^[Yy]')
}

function Test-Admin {
  $id = [Security.Principal.WindowsIdentity]::GetCurrent()
  return ([Security.Principal.WindowsPrincipal]$id).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-WslDistros {
  # `wsl -l -q` prints UTF-16; strip the NULs and blank lines.
  $raw = & wsl.exe -l -q 2>$null
  if ($LASTEXITCODE -ne 0 -or -not $raw) { return @() }
  return @($raw | ForEach-Object { ($_ -replace "`0", '').Trim() } |
      Where-Object { $_ -ne '' })
}

# ---- 1. WSL2 ---------------------------------------------------------------
Write-Step 'Checking WSL2'
$wslOk = $false
if (Get-Command wsl.exe -ErrorAction SilentlyContinue) {
  & wsl.exe --status *> $null
  $wslOk = ($LASTEXITCODE -eq 0)
}
if (-not $wslOk) {
  Write-Host @'
  WSL2 (Windows Subsystem for Linux) is not installed or not enabled.
  Enabling it turns on the Windows features "Virtual Machine Platform"
  and "Windows Subsystem for Linux" with `wsl --install`.  It needs an
  administrator prompt and usually a reboot.
'@
  if (-not (Test-Admin)) {
    Write-Host '  Run this script again from an administrator PowerShell to enable WSL2,'
    Write-Host '  or run `wsl --install` yourself, reboot, and run this script again.'
    exit 1
  }
  if (-not (Confirm-Step 'Enable WSL2 now?')) { Write-Host '  Nothing changed.'; exit 1 }
  & wsl.exe --install --no-distribution
  if ($LASTEXITCODE -ne 0) { throw 'wsl --install failed' }
  Write-Host '  WSL2 is enabled.  Reboot Windows, then run this script again.'
  exit 0
}
& wsl.exe --set-default-version 2 *> $null

# ---- 2. Ubuntu LTS -----------------------------------------------------------
Write-Step "Checking the $Distro distribution"
if ((Get-WslDistros) -notcontains $Distro) {
  Write-Host "  $Distro is not installed (it downloads about 1 GB)."
  if (-not (Confirm-Step "Install $Distro?")) { Write-Host '  Nothing changed.'; exit 1 }
  & wsl.exe --install -d $Distro --no-launch
  if ($LASTEXITCODE -ne 0) { throw "wsl --install -d $Distro failed" }
  Write-Host @"
  $Distro is installed.  Start it once to create your Linux user name and
  password (you type them; this script never sees them):

      wsl -d $Distro

  then close it (exit) and run this script again.
"@
  exit 0
}

# ---- 3. install.sh --ai inside Ubuntu ------------------------------------------
Write-Step "Running install.sh --ai inside $Distro"
$argList = @('--ai', '--profile', $SetupProfile) + $InstallArgs
if ($Yes) { $argList += '--yes' }
$quoted = ($argList | ForEach-Object { "'" + ($_ -replace "'", "'\''") + "'" }) -join ' '
$cmd = "curl -fsSL '$InstallerUrl' | bash -s -- $quoted"
Write-Host "  wsl -d $Distro -- bash -lc `"$cmd`""
& wsl.exe -d $Distro -- bash -lc $cmd
if ($LASTEXITCODE -ne 0) { throw "install.sh --ai failed inside $Distro (exit $LASTEXITCODE)" }

# ---- 4. Next steps --------------------------------------------------------------
Write-Step 'Next steps'
Write-Host @"
  - Open Ubuntu:            wsl -d $Distro
  - Your workspace:         cd ~/gtopt-workspace   (keep cases there, not in /mnt/c)
  - Log in to Claude Code:  claude        (you log in; nothing is stored by the installer)
  - GUI:                    gtopt_guisrv --port 5001, then open http://localhost:5001 here
  - Memory for large cases: %UserProfile%\.wslconfig ([wsl2] memory=..., processors=...)
  - Files from Explorer:    \\wsl$\$Distro\home\<your user>
"@
