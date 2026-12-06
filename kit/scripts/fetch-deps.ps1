# Downloads the two libraries the kit (and every mod built from it) uses, at the exact versions used.
$ErrorActionPreference = "Stop"
$ext = Join-Path $PSScriptRoot "..\external"
New-Item -ItemType Directory -Force $ext | Out-Null
Set-Location $ext
if (-not (Test-Path imgui)) { git clone --depth 1 --branch v1.92.5 https://github.com/ocornut/imgui.git imgui }
if (-not (Test-Path minhook)) {
    git clone https://github.com/TsudaKageyu/minhook.git minhook
    git -C minhook checkout b4289327718fb9dacf3294a3739db86527e51913
}
