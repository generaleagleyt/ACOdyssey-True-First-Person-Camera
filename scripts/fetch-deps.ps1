# Downloads the libraries this mod is built with (Dear ImGui, MinHook): runs the ACO Mod Kit's own script.
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$master = Join-Path (Split-Path $root -Parent) "ACO Mod Kit"
$kit = if (Test-Path (Join-Path $master "kit.cmake")) { $master } else { Join-Path $root "kit" }
& (Join-Path $kit "scripts\fetch-deps.ps1")
