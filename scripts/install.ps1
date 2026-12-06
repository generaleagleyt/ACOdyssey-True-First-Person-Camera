# Installs the freshly built TrueFirstPersonCamera.asi (and its Mod Menu page) into the game's plugins folder.
# Keeps your existing TrueFirstPersonCamera.ini (settings and the saved head bone).
param(
    [string]$Game = "F:\SteamLibrary\steamapps\common\Assassins Creed Odyssey"
)
$ErrorActionPreference = "Stop"
$built = Join-Path $PSScriptRoot "..\build\Release\TrueFirstPersonCamera.asi"
if (-not (Test-Path $built)) { throw "No build found at $built. Build first." }
if (-not (Test-Path (Join-Path $Game "ACOdyssey.exe"))) { throw "ACOdyssey.exe not found in $Game" }
if (-not (Test-Path (Join-Path $Game "dinput8.dll"))) { Write-Warning "No dinput8.dll (ASI Loader) in the game folder: the plugin will not load." }
if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { throw "The game is running. Close it first." }

$plugins = Join-Path $Game "plugins"
New-Item -ItemType Directory -Force $plugins | Out-Null
Copy-Item $built (Join-Path $plugins "TrueFirstPersonCamera.asi") -Force
Write-Host "Installed: $plugins\TrueFirstPersonCamera.asi"
# The ACO Mod Menu's page file for this mod (harmless without the Mod Menu).
New-Item -ItemType Directory -Force (Join-Path $plugins "ModMenu") | Out-Null
Copy-Item (Join-Path $PSScriptRoot "..\data\ModMenu\True First Person Camera.ini") (Join-Path $plugins "ModMenu\True First Person Camera.ini") -Force
Write-Host "Installed: $plugins\ModMenu\True First Person Camera.ini"
if (Test-Path (Join-Path $plugins "TrueFirstPersonCamera.ini")) { Write-Host "Kept your TrueFirstPersonCamera.ini" }
else { Write-Host "TrueFirstPersonCamera.ini will be created with defaults on first launch" }
Write-Host "After playing, the log is at: $plugins\TrueFirstPersonCamera.log"
