# Copies the ACO Mod Kit (the master copy next to this project) into kit\, so a GitHub clone builds without it.
# Run before committing when the kit changed. Never edit kit\ itself: edit the master copy and run this again.
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$master = Join-Path (Split-Path $root -Parent) "ACO Mod Kit"
if (-not (Test-Path (Join-Path $master "kit.cmake"))) { throw "No ACO Mod Kit next to this project ($master)" }
$copy = Join-Path $root "kit"
New-Item -ItemType Directory -Force $copy | Out-Null
# kit\external (libraries a clone downloaded) stays; everything else is replaced.
foreach ($item in "src", "scripts", "kit.cmake", "LICENSE", "README.md") {
    $target = Join-Path $copy $item
    if (Test-Path $target) { Remove-Item -Recurse -Force $target }
    Copy-Item -Recurse (Join-Path $master $item) $target
}
Write-Host "kit\ refreshed from $master"
