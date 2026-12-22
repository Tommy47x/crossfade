# Provision the official Microsoft.ML.OnnxRuntime.DirectML + Microsoft.AI.DirectML
# C++ packages used by crossfade-align (Windows x64).
#
#   powershell -ExecutionPolicy Bypass -File scripts\fetch-onnxruntime.ps1 [-Dest DIR]
#
# Downloads the pinned NuGet packages, verifies SHA-256 and lays out
# <dest>/include + <dest>/lib so CMake auto-detects DirectML support.
# Idempotent once the headers, import library and DirectML.dll are present.
param(
    [string]$Dest = "",
    [string]$Version = $env:P100_ONNXRUNTIME_VERSION,
    [string]$DirectMLVersion = $env:P100_DIRECTML_VERSION
)
$ErrorActionPreference = "Stop"
if (-not $Version) { $Version = "1.24.4" }
if (-not $DirectMLVersion) { $DirectMLVersion = "1.15.4" }
if (-not $Dest) { $Dest = Join-Path (Split-Path $PSScriptRoot -Parent) "build\onnxruntime" }

$header = Join-Path $Dest "include\onnxruntime_cxx_api.h"
$dmlHeader = Join-Path $Dest "include\dml_provider_factory.h"
$lib = Join-Path $Dest "lib\onnxruntime.lib"
$dmlDll = Join-Path $Dest "lib\DirectML.dll"
if ((Test-Path $header) -and (Test-Path $dmlHeader) -and (Test-Path $lib) -and
    (Test-Path $dmlDll)) { exit 0 }

$pinned = @{
    "1.24.4|1.15.4|Microsoft.ML.OnnxRuntime.DirectML" = "57E9F11B73437BEF7A309496135D4C1F96B1A8E9DDBA60013FA27BFC1D788681"
    "1.24.4|1.15.4|Microsoft.AI.DirectML" = "4E7CB7DDCE8CF837A7A75DC029209B520CA0101470FCDF275C1F49736A3615B9"
}

New-Item -ItemType Directory -Force -Path $Dest | Out-Null
$tmp = Join-Path $env:TEMP ("crossfade-ort-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
function Get-Package([string]$id, [string]$ver, [string]$outFile) {
    $low = $id.ToLowerInvariant()
    $url = "https://api.nuget.org/v3-flatcontainer/$low/$ver/$low.$ver.nupkg"
    Write-Host "fetch-onnxruntime: downloading $id $ver ..."
    $ProgressPreference = "SilentlyContinue"
    Invoke-WebRequest -Uri $url -OutFile $outFile -TimeoutSec 300
    $key = "$Version|$DirectMLVersion|$id"
    if ($pinned.ContainsKey($key)) {
        $actual = (Get-FileHash $outFile -Algorithm SHA256).Hash.ToUpperInvariant()
        if ($actual -ne $pinned[$key]) {
            throw "SHA-256 mismatch for $id $ver (got $actual)"
        }
    }
}
try {
    $ortPkg = Join-Path $tmp "ort.zip"
    $dmlPkg = Join-Path $tmp "dml.zip"
    Get-Package "Microsoft.ML.OnnxRuntime.DirectML" $Version $ortPkg
    Get-Package "Microsoft.AI.DirectML" $DirectMLVersion $dmlPkg
    $ortDir = Join-Path $tmp "ort"
    $dmlDir = Join-Path $tmp "dml"
    Expand-Archive -Path $ortPkg -DestinationPath $ortDir -Force
    Expand-Archive -Path $dmlPkg -DestinationPath $dmlDir -Force
    $ortInclude = Join-Path $ortDir "build\native\include"
    $ortNative = Join-Path $ortDir ("runtimes\win-x64\native")
    $dmlBin = Join-Path $dmlDir "bin\x64-win"
    if (-not (Test-Path (Join-Path $ortInclude "onnxruntime_cxx_api.h")) -or
        -not (Test-Path (Join-Path $dmlBin "DirectML.dll"))) {
        throw "unrecognized ONNX Runtime DirectML package layout"
    }
    Remove-Item (Join-Path $Dest "include") -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item (Join-Path $Dest "lib") -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force -Path (Join-Path $Dest "include"),
        (Join-Path $Dest "lib") | Out-Null
    Copy-Item (Join-Path $ortInclude "*") (Join-Path $Dest "include") -Force
    Copy-Item (Join-Path $dmlDir "include\DirectML.h") (Join-Path $Dest "include") -Force
    Copy-Item (Join-Path $ortNative "*") (Join-Path $Dest "lib") -Force
    Copy-Item (Join-Path $dmlBin "DirectML.dll") (Join-Path $Dest "lib") -Force
    Copy-Item (Join-Path $dmlBin "DirectML.lib") (Join-Path $Dest "lib") -Force
    Write-Host "fetch-onnxruntime: installed DirectML ONNX Runtime $Version + DirectML $DirectMLVersion at $Dest"
} finally {
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
