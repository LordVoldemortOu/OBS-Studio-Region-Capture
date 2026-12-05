<#
    install.ps1 — deploy obs-region-capture into an OBS Studio installation.

    Windows OBS loads plugins from:
        <OBS>\obs-plugins\64bit\<plugin>.dll
        <OBS>\data\obs-plugins\<module>\...      (locale etc.)
    as registered by libobs/obs-windows.c add_default_module_paths()
    ("../../obs-plugins/64bit" and "../../data/obs-plugins/%module%").
    NOTE: bin\64bit is the OBS *executable* directory, NOT the plugin directory.

    Usage:
        powershell -ExecutionPolicy Bypass -File scripts\install.ps1
        powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -ObsDir "D:\OBS"
        powershell -ExecutionPolicy Bypass -File scripts\install.ps1 -Uninstall

    Requests elevation automatically (Program Files needs admin).
    Messages are ASCII-only on purpose: this machine's console codepage is GBK.
#>
[CmdletBinding()]
param(
    [string]$ObsDir = "",
    [string]$BuildDir = "",
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $RepoRoot "build" }

$PluginName = "obs-region-capture"
$DllName = "$PluginName.dll"

# Log to a file as well: when this script self-elevates, its console output is
# not visible to the caller, so the log file is the only way to verify it.
$script:LogPath = Join-Path $env:TEMP "region-install.log"
function Write-Log([string]$msg) {
    $line = "$(Get-Date -Format 'HH:mm:ss') $msg"
    try { Add-Content -Path $script:LogPath -Value $line -Encoding UTF8 } catch { }
    Write-Host $msg
}

Write-Log "=== start ==="
Write-Log "pscommandpath : $PSCommandPath"
Write-Log "psscriptroot  : $PSScriptRoot"
Write-Log "log           : $script:LogPath"
Write-Log "repodir       : $RepoRoot"

function Test-IsAdmin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $p = New-Object Security.Principal.WindowsPrincipal($id)
    return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Resolve-ObsDir {
    param([string]$Explicit)

    if ($Explicit) {
        if (Test-Path (Join-Path $Explicit "bin\64bit\obs64.exe")) { return (Resolve-Path $Explicit).Path }
        throw "obs64.exe not found under: $Explicit"
    }

    $candidates = @()

    foreach ($key in @("HKLM:\SOFTWARE\OBS Studio", "HKLM:\SOFTWARE\WOW6432Node\OBS Studio")) {
        try {
            $item = Get-ItemProperty -Path $key -ErrorAction Stop
            foreach ($prop in @("InstallLocation", "InstallDir", "(default)")) {
                $val = $item.$prop
                if ($val -and (Test-Path (Join-Path $val "bin\64bit\obs64.exe"))) { return $val }
            }
        } catch { }
    }

    $candidates += (Join-Path $env:ProgramFiles "obs-studio")
    if (${env:ProgramFiles(x86)}) { $candidates += (Join-Path ${env:ProgramFiles(x86)} "obs-studio") }
    $candidates += (Join-Path $env:LOCALAPPDATA "Programs\obs-studio")

    foreach ($c in $candidates) {
        if ($c -and (Test-Path (Join-Path $c "bin\64bit\obs64.exe"))) { return $c }
    }

    throw "OBS Studio installation not found. Pass -ObsDir <path>."
}

# --- Elevate if needed ------------------------------------------------------
if (-not (Test-IsAdmin)) {
    Write-Host "Administrator rights are required to write into the OBS installation."
    Write-Host "Re-launching elevated (accept the UAC prompt)..."

    # Pass the command via -EncodedCommand (UTF-16LE base64). Quoting a script
    # path that contains non-ASCII characters (e.g. a Chinese folder name)
    # through -ArgumentList corrupts it, so never pass it as a plain string.
    function Quote-Arg([string]$s) { return "'" + ($s -replace "'", "''") + "'" }

    $parts = @("&", (Quote-Arg $PSCommandPath))
    if ($ObsDir)    { $parts += @("-ObsDir", (Quote-Arg $ObsDir)) }
    if ($BuildDir)  { $parts += @("-BuildDir", (Quote-Arg $BuildDir)) }
    if ($Uninstall) { $parts += "-Uninstall" }
    $inner = $parts -join " "

    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($inner))
    Start-Process -FilePath "powershell.exe" -Verb RunAs `
        -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-EncodedCommand", $encoded)
    exit 0
}

$obs = Resolve-ObsDir -Explicit $ObsDir
$pluginBinDir = Join-Path $obs "obs-plugins\64bit"
$moduleDataDir = Join-Path $obs "data\obs-plugins\$PluginName"

Write-Log "=== obs-region-capture install ==="
Write-Log "admin   : $(Test-IsAdmin)"
Write-Log "OBS     : $obs"
Write-Log "bin     : $pluginBinDir"
Write-Log "data    : $moduleDataDir"
Write-Log "source  : $BuildDir"

if ($Uninstall) {
    $targets = @(
        (Join-Path $pluginBinDir $DllName),
        $moduleDataDir
    )
    foreach ($t in $targets) {
        if (Test-Path $t) {
            Remove-Item $t -Recurse -Force
            Write-Log "removed: $t"
        } else {
            Write-Log "absent : $t"
        }
    }
    Write-Log "Uninstall complete."
    exit 0
}

# --- Install ----------------------------------------------------------------
$srcDll = Join-Path $BuildDir $DllName
if (-not (Test-Path $srcDll)) {
    Write-Log "ERROR: built DLL not found: $srcDll"
    throw "Built DLL not found: $srcDll`nBuild first: powershell -ExecutionPolicy Bypass -File scripts\build.ps1"
}

# Remove the pre-rename plugin (obs-ocam-region-capture) so OBS does not end up
# with two copies of the same source registered.
$legacyDll = Join-Path $pluginBinDir "obs-ocam-region-capture.dll"
$legacyData = Join-Path (Join-Path $obs "data\obs-plugins") "obs-ocam-region-capture"
foreach ($t in @($legacyDll, $legacyData)) {
    if (Test-Path $t) {
        Remove-Item $t -Recurse -Force
        Write-Log "removed legacy: $t"
    }
}

New-Item -ItemType Directory -Path $pluginBinDir -Force | Out-Null

# A running OBS keeps the plugin DLL open, which makes the copy fail. Detect it
# up front and say so, instead of dying with a confusing IO error.
$running = @(Get-Process -Name "obs64" -ErrorAction SilentlyContinue)
if ($running.Count -gt 0) {
    $titles = ($running | ForEach-Object {
        if ($_.MainWindowTitle) { "pid $($_.Id): $($_.MainWindowTitle)" } else { "pid $($_.Id)" }
    }) -join "; "
    Write-Log "OBS is running: $titles"
    Write-Log "Close OBS Studio and run this script again (the plugin DLL is locked while it runs)."
    throw "OBS Studio is running. Close it, then re-run the installer."
}

try {
    Copy-Item $srcDll (Join-Path $pluginBinDir $DllName) -Force -ErrorAction Stop
} catch {
    Write-Log "ERROR: could not copy $DllName : $($_.Exception.Message)"
    throw
}
Write-Log "copied  : $DllName ($((Get-Item $srcDll).Length) bytes) -> $pluginBinDir"

$srcLocale = Join-Path $RepoRoot "data\locale"
if (Test-Path $srcLocale) {
    $dstLocale = Join-Path $moduleDataDir "locale"
    New-Item -ItemType Directory -Path $dstLocale -Force | Out-Null
    Copy-Item (Join-Path $srcLocale "*.ini") $dstLocale -Force
    Get-ChildItem $dstLocale -File | ForEach-Object { Write-Log "copied  : $($_.Name) -> $dstLocale" }
} else {
    Write-Log "WARNING: locale source not found: $srcLocale"
}

$checks = @(
    (Join-Path $pluginBinDir $DllName),
    (Join-Path $moduleDataDir "locale\en-US.ini"),
    (Join-Path $moduleDataDir "locale\zh-CN.ini")
)
$ok = $true
foreach ($c in $checks) {
    if (Test-Path $c) { Write-Log "OK      $c" } else { Write-Log "MISSING $c"; $ok = $false }
}

if ($ok) {
    Write-Log "Install complete. Start OBS and add source: 'Region Capture'."
} else {
    Write-Log "Install INCOMPLETE."
    throw "Install incomplete - see MISSING entries above."
}
