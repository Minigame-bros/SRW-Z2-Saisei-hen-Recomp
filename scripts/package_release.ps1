param(
    [string]$Version = "0.1.0-beta",
    [string]$BuildDir = "build",
    [string]$OpenH264Dll = "..\openh264.dll"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
Push-Location $RepoRoot

try {
    $ExePath = Join-Path $BuildDir "Release\srwz2_pc.exe"
    if (-not (Test-Path $ExePath)) {
        throw "Release executable not found at $ExePath. Run CMake Release build first."
    }

    $PkgName = "SRW_Z2_Recomp_v${Version}_win64"
    $DistRoot = Join-Path $RepoRoot "dist"
    $StageDir = Join-Path $DistRoot $PkgName
    $ZipPath = Join-Path $DistRoot "${PkgName}.zip"

    if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
    if (Test-Path $ZipPath)  { Remove-Item -Force $ZipPath }
    New-Item -ItemType Directory -Force -Path $StageDir, "$StageDir\lang", "$StageDir\mods\lang", "$StageDir\mods\pc_ui" | Out-Null

    # Core binary & clean default config
    Copy-Item $ExePath "$StageDir\srwz2_pc.exe" -Force
    Copy-Item "config\srwz2_pc.ini" "$StageDir\srwz2_pc.ini" -Force

    # OpenH264 runtime DLL (optional but required for PMF cutscenes)
    if (Test-Path $OpenH264Dll) {
        Copy-Item $OpenH264Dll "$StageDir\openh264.dll" -Force
    } else {
        Write-Warning "openh264.dll not found at '$OpenH264Dll'. PMF cutscene decoding will be disabled unless provided."
    }

    # Language & clean mod templates
    Copy-Item "lang\*.ini" "$StageDir\lang\" -Force
    Copy-Item "mods\lang\vi_template" "$StageDir\mods\lang\vi_template" -Recurse -Force
    Copy-Item "mods\pc_ui\*" "$StageDir\mods\pc_ui\" -Recurse -Force -ErrorAction SilentlyContinue

    # Documentation & licenses
    Copy-Item "README.md", "LICENSE", "THIRD_PARTY_LICENSES.md" "$StageDir\" -Force

    # Safety audit: abort if any copyrighted or dev-only files slipped in
    $Forbidden = Get-ChildItem -Path $StageDir -Recurse -File | Where-Object {
        $_.Extension -in ".iso", ".cso", ".map", ".pdb", ".log" -or
        $_.Name -eq "dump_text.tsv" -or
        $_.Name -like "*EBOOT*" -or
        $_.Name -like "*psp_keys*"
    }
    if ($Forbidden) {
        $Names = ($Forbidden | ForEach-Object { $_.FullName }) -join "`n  "
        throw "ABORTED: Forbidden files detected in staging directory:`n  $Names"
    }

    Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -CompressionLevel Optimal
    Write-Host ""
    Write-Host "Release package created successfully:" -ForegroundColor Green
    Write-Host "  Folder: $StageDir"
    Write-Host "  Zip:    $ZipPath"
    Write-Host ("  Size:   {0:N2} MB" -f ((Get-Item $ZipPath).Length / 1MB))
} finally {
    Pop-Location
}
