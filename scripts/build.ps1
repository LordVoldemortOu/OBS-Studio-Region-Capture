# 本地便捷构建脚本（CMake Presets + buildspec 自动依赖）
#
#   powershell -ExecutionPolicy Bypass -File scripts\build.ps1
#
# 首次运行会自动：
#   1. git 浅克隆 OBS 32.2.2 源码到 .deps/ 并构建安装 libobs
#   2. 下载 obs-deps / Qt6（SHA256 校验）
#   3. 编译 obs-region-capture.dll
# 需要 VS2022 + CMake 3.28+。

[CmdletBinding()]
param(
    [string]$Configuration = 'RelWithDebInfo'
)

$ErrorActionPreference = 'Stop'
$PluginRoot = Split-Path -Parent $PSScriptRoot

Push-Location $PluginRoot
try {
    Write-Host "== Configure =="
    & cmake --preset windows-x64
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed." }

    Write-Host "== Build ($Configuration) =="
    & cmake --build --preset windows-x64 --config $Configuration --parallel
    if ($LASTEXITCODE -ne 0) { throw "Build failed." }

    $dll = Join-Path $PluginRoot "build_x64\$Configuration\obs-region-capture.dll"
    if (-not (Test-Path $dll)) { $dll = Join-Path $PluginRoot "build_x64\obs-region-capture.dll" }
    if (-not (Test-Path $dll)) { throw "Build finished but DLL missing." }

    Write-Host ""
    Write-Host "OK: $dll"
    Write-Host "Install layout:"
    Write-Host "  <OBS>\obs-plugins\64bit\obs-region-capture.dll"
    Write-Host "  <OBS>\data\obs-plugins\obs-region-capture\locale\*.ini"
}
finally {
    Pop-Location
}
