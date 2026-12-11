<#
.SYNOPSIS
    Packages a clean, portable Windows x64 release archive, PDB symbols archive,
    and SHA256SUMS.txt checksum manifest for VBG-remover (SAM3 BG Studio).
#>
[CmdletBinding()]
param(
    [string]$Version = "1.0.0",
    [string]$BuildDir = "build\Release",
    [string]$OutDir = "dist"
)

$ErrorActionPreference = "Stop"
$RootDir = Split-Path -Parent $PSScriptRoot
$BuildPath = if ([System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $RootDir $BuildDir }
$OutPath = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $RootDir $OutDir }

$ExePath = Join-Path $BuildPath "sam3bg_studio.exe"
if (-not (Test-Path $ExePath)) {
    throw "Release executable not found at $ExePath. Build Release configuration first."
}

$PkgName = "VBG-remover-v$Version-win64-portable"
$SymName = "VBG-remover-v$Version-win64-symbols"
$StageRoot = Join-Path $OutPath "_stage"
$StageDir = Join-Path $StageRoot $PkgName
$SymDir = Join-Path $StageRoot $SymName

if (Test-Path $StageRoot) { Remove-Item -Recurse -Force $StageRoot }
New-Item -ItemType Directory -Force -Path $StageDir, $SymDir, $OutPath | Out-Null

# 1. Core binary & required runtime DLLs (exclude test binaries, .lib, .exp, crash_reports, sample exports)
Copy-Item -Path $ExePath -Destination $StageDir

$RuntimeDllPatterns = @(
    "SDL3.dll",
    "onnxruntime.dll",
    "onnxruntime_providers_shared.dll",
    "DirectML.dll",
    "avcodec-*.dll",
    "avdevice-*.dll",
    "avfilter-*.dll",
    "avformat-*.dll",
    "avutil-*.dll",
    "swresample-*.dll",
    "swscale-*.dll"
)

foreach ($pat in $RuntimeDllPatterns) {
    $matched = Get-ChildItem -Path $BuildPath -Filter $pat -File -ErrorAction SilentlyContinue
    if (-not $matched) {
        throw "Required runtime DLL matching '$pat' not found in $BuildPath"
    }
    foreach ($f in $matched) {
        Copy-Item -Path $f.FullName -Destination $StageDir
    }
}

# 2. HLSL Shaders
$ShadersSrc = Join-Path $BuildPath "shaders"
if (-not (Test-Path $ShadersSrc)) {
    $ShadersSrc = Join-Path $RootDir "shaders"
}
Copy-Item -Path $ShadersSrc -Destination (Join-Path $StageDir "shaders") -Recurse

# 3. Model setup helper + SHA-256 manifest
$ToolsDest = Join-Path $StageDir "tools"
$ModelsDest = Join-Path $StageDir "models\sam3_fp16"
New-Item -ItemType Directory -Force -Path $ToolsDest, $ModelsDest | Out-Null
Copy-Item -Path (Join-Path $RootDir "tools\setup_models.py") -Destination $ToolsDest
if (Test-Path (Join-Path $RootDir "models\sam3_fp16\manifest.json")) {
    Copy-Item -Path (Join-Path $RootDir "models\sam3_fp16\manifest.json") -Destination $ModelsDest
}

# 4. Documentation & Third-Party License Compliance
foreach ($doc in @("README.md", "CHANGELOG.md", "LICENSE", "THIRD_PARTY_NOTICES.md")) {
    $p = Join-Path $RootDir $doc
    if (Test-Path $p) { Copy-Item -Path $p -Destination $StageDir }
}

$LicDest = Join-Path $StageDir "licenses"
New-Item -ItemType Directory -Force -Path $LicDest | Out-Null
$LicenseCopies = @{
    "third_party\ffmpeg\LICENSE"                     = "COPYING.FFmpeg-GPLv3.txt"
    "third_party\sdl3\LICENSE.txt"                   = "SDL3_LICENSE.txt"
    "third_party\directml\LICENSE.txt"               = "DirectML_LICENSE.txt"
    "third_party\directml\ThirdPartyNotices.txt"     = "DirectML_ThirdPartyNotices.txt"
    "third_party\onnxruntime-dml\LICENSE"            = "ORT_LICENSE.txt"
    "third_party\onnxruntime-dml\ThirdPartyNotices.txt" = "ORT_ThirdPartyNotices.txt"
}
foreach ($kv in $LicenseCopies.GetEnumerator()) {
    $src = Join-Path $RootDir $kv.Key
    if (Test-Path $src) {
        Copy-Item -Path $src -Destination (Join-Path $LicDest $kv.Value)
    }
}

$Quickstart = @"
VBG-remover (SAM3 BG Studio) v$Version - Windows x64 Portable Edition
====================================================================

1. Download the SAM 3 FP16 ONNX model weights (~2 GB) before first launch:
   Open PowerShell in this folder and run:

     python .\tools\setup_models.py --with-matting

   (Requires Python 3.10+, zero extra pip packages needed.)

2. Launch sam3bg_studio.exe
   Drag & drop any video file (MP4, MOV, MKV, WebM, etc.) or .s3bg project.

3. Documentation & Source:
   https://github.com/vinodkrishna221/VBG-remover

4. Licensing:
   Source code is MIT-licensed (LICENSE). Bundled FFmpeg DLLs are governed by
   GNU GPLv3 (licenses\COPYING.FFmpeg-GPLv3.txt). See THIRD_PARTY_NOTICES.md.
"@
[System.IO.File]::WriteAllText((Join-Path $StageDir "QUICKSTART.txt"), $Quickstart, [System.Text.UTF8Encoding]::new($false))

# 5. Separate Debug Symbols (PDB) archive
foreach ($pdb in @("sam3bg_studio.pdb", "sam3bg_core.pdb")) {
    $p = Join-Path $BuildPath $pdb
    if (Test-Path $p) { Copy-Item -Path $p -Destination $SymDir }
}

# 6. Compress Archives
$PkgZip = Join-Path $OutPath "$PkgName.zip"
$SymZip = Join-Path $OutPath "$SymName.zip"
if (Test-Path $PkgZip) { Remove-Item -Force $PkgZip }
if (Test-Path $SymZip) { Remove-Item -Force $SymZip }

Write-Host "[pack] Creating $PkgZip ..."
Compress-Archive -Path $StageDir -DestinationPath $PkgZip -CompressionLevel Optimal

Write-Host "[pack] Creating $SymZip ..."
Compress-Archive -Path $SymDir -DestinationPath $SymZip -CompressionLevel Optimal

# 7. Generate SHA256SUMS.txt
$SumLines = @()
foreach ($artifact in @($PkgZip, $SymZip)) {
    $hash = (Get-FileHash -Path $artifact -Algorithm SHA256).Hash.ToLowerInvariant()
    $name = [System.IO.Path]::GetFileName($artifact)
    $SumLines += "$hash  $name"
}
$SumFile = Join-Path $OutPath "SHA256SUMS.txt"
[System.IO.File]::WriteAllLines($SumFile, $SumLines, [System.Text.UTF8Encoding]::new($false))

# Cleanup staging folder
Remove-Item -Recurse -Force $StageRoot

Write-Host "`n[OK] Packaged release artifacts in ${OutPath}:"
Get-ChildItem -Path $OutPath -File | Select-Object Name, Length | Format-Table -AutoSize
Write-Host "SHA256SUMS.txt:"
Get-Content $SumFile
