# Build a single-file, windowed .exe of the Helvar tray app.
# Run from anywhere:  powershell -ExecutionPolicy Bypass -File tray_app\build.ps1
# Output: tray_app\dist\HelvarTray.exe  (copy just this file to the office PC)

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $here

python -m pip install --quiet -r requirements.txt pyinstaller

# --noconsole: no console window. customtkinter ships data files that must be
# bundled, hence --collect-all.
python -m PyInstaller --noconfirm --clean `
    --name HelvarTray `
    --onefile `
    --noconsole `
    --collect-all customtkinter `
    helvar_tray.py

Write-Host ""
Write-Host "Built: $here\dist\HelvarTray.exe" -ForegroundColor Green
Write-Host "Copy that single .exe to the office PC - no install, no drivers needed."
