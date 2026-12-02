param()

$ErrorActionPreference = 'Stop'

$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$sdkRoot = Join-Path $projectRoot 'Build\FidelityFX-SDK'
$archivePath = Join-Path $projectRoot 'Build\FidelityFX-SDK-v2.4.0.zip'
$extractPath = Join-Path $projectRoot 'Build\FidelityFX-SDK-v2.4.0-extract'
$requiredFiles = @(
    'Kits\FidelityFX\api\include\ffx_api.h',
    'Kits\FidelityFX\signedbin\amd_fidelityfx_loader_dx12.dll',
    'Kits\FidelityFX\signedbin\amd_fidelityfx_upscaler_dx12.dll',
    'Kits\FidelityFX\docs\license.md'
)

if ((Test-Path $sdkRoot) -and (@($requiredFiles | Where-Object { -not (Test-Path (Join-Path $sdkRoot $_)) }).Count -eq 0)) {
    Write-Host "FidelityFX SDK 2.4.0 is already installed at '$sdkRoot'."
    exit 0
}

if (Test-Path $sdkRoot) {
    throw "Incomplete FidelityFX SDK directory exists at '$sdkRoot'. Remove that exact directory before reinstalling."
}

if (Test-Path $extractPath) {
    throw "Temporary FidelityFX extraction directory already exists at '$extractPath'. Remove that exact directory before reinstalling."
}

New-Item -ItemType Directory -Path (Join-Path $projectRoot 'Build') -Force | Out-Null
try {
    $curl = Get-Command 'curl.exe' -ErrorAction SilentlyContinue
    if ($null -eq $curl) {
        throw 'curl.exe is required to download the FidelityFX SDK archive.'
    }

    & $curl.Source --fail --location --retry 3 --connect-timeout 30 --max-time 1200 `
        --output $archivePath `
        'https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/archive/refs/tags/v2.4.0.zip'
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to download the FidelityFX SDK archive (curl exit code $LASTEXITCODE)."
    }

    Expand-Archive -LiteralPath $archivePath -DestinationPath $extractPath

    $packageRoot = Join-Path $extractPath 'FidelityFX-SDK-2.4.0'
    $missingFiles = @($requiredFiles | Where-Object { -not (Test-Path (Join-Path $packageRoot $_)) })
    if ($missingFiles.Count -gt 0) {
        throw "The downloaded archive is missing required FidelityFX SDK files: $($missingFiles -join ', ')"
    }

    Move-Item -LiteralPath $packageRoot -Destination $sdkRoot
    Write-Host "Installed FidelityFX SDK 2.4.0 at '$sdkRoot'."
}
finally {
    if (Test-Path $archivePath) {
        Remove-Item -LiteralPath $archivePath
    }
    if (Test-Path $extractPath) {
        Remove-Item -LiteralPath $extractPath -Recurse
    }
}
