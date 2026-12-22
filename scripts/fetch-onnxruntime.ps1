# Provision the ONNX Runtime C++ package used by crossfade-align (Windows x64).
#
#   powershell -ExecutionPolicy Bypass -File scripts\fetch-onnxruntime.ps1 [-Dest DIR]
#
# Downloads the pinned official release into <dest>; idempotent once present.
param(
    [string]$Dest = "",
    [string]$Version = $env:P100_ONNXRUNTIME_VERSION,
    [string]$Archive = $env:P100_ONNXRUNTIME_ARCHIVE
)
$ErrorActionPreference = "Stop"
if (-not $Version) { $Version = "1.20.1" }
if (-not $Dest) { $Dest = Join-Path (Split-Path $PSScriptRoot -Parent) "build\onnxruntime" }

$header = Join-Path $Dest "include\onnxruntime_cxx_api.h"
$lib = Join-Path $Dest "lib\onnxruntime.lib"
if ((Test-Path $header) -and (Test-Path $lib)) { exit 0 }

New-Item -ItemType Directory -Force -Path $Dest | Out-Null
$tmp = Join-Path $env:TEMP ("crossfade-ort-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
try {
    if (-not $Archive) { $Archive = Join-Path $Dest "onnxruntime-archive.zip" }
    if (-not (Test-Path $Archive)) {
        $url = "https://github.com/microsoft/onnxruntime/releases/download/v$Version/onnxruntime-win-x64-$Version.zip"
        Write-Host "fetch-onnxruntime: downloading ONNX Runtime $Version (win-x64) ..."
        $ProgressPreference = "SilentlyContinue"
        Invoke-WebRequest -Uri $url -OutFile $Archive -TimeoutSec 300
    }
    Expand-Archive -Path $Archive -DestinationPath $tmp -Force
    $src = Get-ChildItem $tmp -Directory | Where-Object { $_.Name -like "onnxruntime-*" } | Select-Object -First 1
    if (-not $src) { throw "unrecognized ONNX Runtime archive layout" }
    Remove-Item (Join-Path $Dest "include") -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item (Join-Path $Dest "lib") -Recurse -Force -ErrorAction SilentlyContinue
    Copy-Item (Join-Path $src.FullName "include") $Dest -Recurse -Force
    Copy-Item (Join-Path $src.FullName "lib") $Dest -Recurse -Force
    Write-Host "fetch-onnxruntime: installed ONNX Runtime $Version at $Dest"
} finally {
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
