<#
.SYNOPSIS
    Bootstraps prebuilt Windows x64 C SDK dependencies and vendored C11 single-file libraries
    into third_party/ for SAM3 BG Studio.
#>
[CmdletBinding()]
param(
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$RootDir = Split-Path -Parent $PSScriptRoot
$ThirdPartyDir = Join-Path $RootDir "third_party"
$DownloadsDir = Join-Path $ThirdPartyDir "_downloads"

New-Item -ItemType Directory -Force -Path $ThirdPartyDir, $DownloadsDir | Out-Null

function Get-FileCached {
    param(
        [string]$Url,
        [string]$OutFile
    )
    if (-not $Force -and (Test-Path $OutFile) -and ((Get-Item $OutFile).Length -gt 0)) {
        Write-Host "[skip] Cached: $OutFile"
        return
    }
    if (Test-Path $OutFile) { Remove-Item -Force $OutFile }
    $PartFile = "$OutFile.part"
    if (Test-Path $PartFile) { Remove-Item -Force $PartFile }
    Write-Host "[download] $Url -> $OutFile"
    & curl.exe -fL --retry 3 --silent --show-error -o $PartFile $Url
    if ($LASTEXITCODE -ne 0) {
        if (Test-Path $PartFile) { Remove-Item -Force $PartFile }
        throw "curl download failed ($LASTEXITCODE) for $Url"
    }
    Move-Item -Force $PartFile $OutFile
}

function Expand-ArchiveClean {
    param(
        [string]$ArchivePath,
        [string]$DestDir
    )
    if ($Force -and (Test-Path $DestDir)) {
        Remove-Item -Recurse -Force $DestDir
    }
    New-Item -ItemType Directory -Force -Path $DestDir | Out-Null
    Write-Host "[extract] $ArchivePath -> $DestDir"
    & tar -xf $ArchivePath -C $DestDir
    if ($LASTEXITCODE -ne 0) {
        throw "tar extraction failed for $ArchivePath (exit $LASTEXITCODE)"
    }
}

# 1. FFmpeg Full Shared Dev (headers + .lib + .dll)
$FfmpegUrl = "https://github.com/GyanD/codexffmpeg/releases/download/9.1/ffmpeg-9.1-full_build-shared.zip"
$FfmpegZip = Join-Path $DownloadsDir "ffmpeg-9.1-full_build-shared.zip"
$FfmpegDir = Join-Path $ThirdPartyDir "ffmpeg"
if ($Force -or -not (Test-Path (Join-Path $FfmpegDir "include\libavformat\avformat.h"))) {
    Get-FileCached -Url $FfmpegUrl -OutFile $FfmpegZip
    $TempFf = Join-Path $DownloadsDir "_ffmpeg_tmp"
    Expand-ArchiveClean -ArchivePath $FfmpegZip -DestDir $TempFf
    $InnerFf = Get-ChildItem -Path $TempFf -Directory | Select-Object -First 1
    if (Test-Path $FfmpegDir) { Remove-Item -Recurse -Force $FfmpegDir }
    Move-Item -Path $InnerFf.FullName -Destination $FfmpegDir
    Remove-Item -Recurse -Force $TempFf
}

# 2. SDL3 VC Devel
$SdlUrl = "https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-devel-3.4.22-VC.zip"
$SdlZip = Join-Path $DownloadsDir "SDL3-devel-3.4.22-VC.zip"
$SdlDir = Join-Path $ThirdPartyDir "sdl3"
if ($Force -or -not (Test-Path (Join-Path $SdlDir "include\SDL3\SDL.h"))) {
    Get-FileCached -Url $SdlUrl -OutFile $SdlZip
    $TempSdl = Join-Path $DownloadsDir "_sdl3_tmp"
    Expand-ArchiveClean -ArchivePath $SdlZip -DestDir $TempSdl
    $InnerSdl = Get-ChildItem -Path $TempSdl -Directory | Select-Object -First 1
    if (Test-Path $SdlDir) { Remove-Item -Recurse -Force $SdlDir }
    Move-Item -Path $InnerSdl.FullName -Destination $SdlDir
    Remove-Item -Recurse -Force $TempSdl
}

# 3. ONNX Runtime DirectML C/C++ NuGet
$OrtUrl = "https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/1.24.4/microsoft.ml.onnxruntime.directml.1.24.4.nupkg"
$OrtPkg = Join-Path $DownloadsDir "microsoft.ml.onnxruntime.directml.1.24.4.nupkg"
$OrtDir = Join-Path $ThirdPartyDir "onnxruntime-dml"
if ($Force -or -not (Test-Path (Join-Path $OrtDir "build\native\include\onnxruntime_c_api.h"))) {
    Get-FileCached -Url $OrtUrl -OutFile $OrtPkg
    Expand-ArchiveClean -ArchivePath $OrtPkg -DestDir $OrtDir
}

# 4. Microsoft.AI.DirectML NuGet (provides DirectML.dll)
$DmlUrl = "https://api.nuget.org/v3-flatcontainer/microsoft.ai.directml/1.15.4/microsoft.ai.directml.1.15.4.nupkg"
$DmlPkg = Join-Path $DownloadsDir "microsoft.ai.directml.1.15.4.nupkg"
$DmlDir = Join-Path $ThirdPartyDir "directml"
if ($Force -or -not (Test-Path (Join-Path $DmlDir "bin\x64-win\DirectML.dll"))) {
    Get-FileCached -Url $DmlUrl -OutFile $DmlPkg
    Expand-ArchiveClean -ArchivePath $DmlPkg -DestDir $DmlDir
}

# 5. Vendored Pure C11 Libraries: Nuklear, cJSON, LZ4
$NuklearDir = Join-Path $ThirdPartyDir "nuklear"
$CjsonDir = Join-Path $ThirdPartyDir "cjson"
$Lz4Dir = Join-Path $ThirdPartyDir "lz4"
New-Item -ItemType Directory -Force -Path $NuklearDir, $CjsonDir, $Lz4Dir | Out-Null

Get-FileCached -Url "https://raw.githubusercontent.com/Immediate-Mode-UI/Nuklear/4.12.8/nuklear.h" -OutFile (Join-Path $NuklearDir "nuklear.h")
Get-FileCached -Url "https://raw.githubusercontent.com/DaveGamble/cJSON/v1.7.19/cJSON.h" -OutFile (Join-Path $CjsonDir "cJSON.h")
Get-FileCached -Url "https://raw.githubusercontent.com/DaveGamble/cJSON/v1.7.19/cJSON.c" -OutFile (Join-Path $CjsonDir "cJSON.c")
Get-FileCached -Url "https://raw.githubusercontent.com/lz4/lz4/v1.10.0/lib/lz4.h" -OutFile (Join-Path $Lz4Dir "lz4.h")
Get-FileCached -Url "https://raw.githubusercontent.com/lz4/lz4/v1.10.0/lib/lz4.c" -OutFile (Join-Path $Lz4Dir "lz4.c")

Write-Host "`n[OK] All third_party dependencies bootstrapped successfully."
