# Installs the locally built BluetoothTrayIcon for the current user and starts it.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File install.ps1 [-NoAutostart]
param([switch]$NoAutostart)

$ErrorActionPreference = 'Stop'
$src = Join-Path $PSScriptRoot 'build\BluetoothTrayIcon.exe'
$dst = Join-Path $env:LOCALAPPDATA 'BluetoothTrayIcon'
$lnk = Join-Path $env:APPDATA 'Microsoft\Windows\Start Menu\Programs\Startup\BluetoothTrayIcon.lnk'

if (-not (Test-Path $src)) { throw "Build first: $src not found" }

New-Item -ItemType Directory -Force -Path $dst | Out-Null
Get-Process BluetoothTrayIcon -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 500
Copy-Item $src $dst -Force

if (-not $NoAutostart) {
    $s = (New-Object -ComObject WScript.Shell).CreateShortcut($lnk)
    $s.TargetPath       = Join-Path $dst 'BluetoothTrayIcon.exe'
    $s.WorkingDirectory = $dst
    $s.Save()
    Write-Output "Startup shortcut: $lnk"
}

Start-Process (Join-Path $dst 'BluetoothTrayIcon.exe')
Write-Output "Installed to $dst"
