param(
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Debug',
    [string]$SdkRoot = '',
    [string]$VisualStudioPath = '',
    [string]$CMakePath = ''
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $SdkRoot) {
    $SdkRoot = Join-Path $root 'Build\FidelityFX-CACAO-SDK'
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not $VisualStudioPath) {
    $VisualStudioPath = (& $vswhere -latest -products '*' -property installationPath).Trim()
    if ($LASTEXITCODE -ne 0 -or -not $VisualStudioPath) {
        throw 'A Visual Studio installation is required.'
    }
}
if (-not $CMakePath) {
    $CMakePath = Join-Path $VisualStudioPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
}
if (-not (Test-Path -LiteralPath $CMakePath)) {
    throw "CMake was not found at '$CMakePath'."
}

$source = Join-Path $SdkRoot 'sdk'
$build = Join-Path $SdkRoot 'build-dx12'
if (-not (Test-Path -LiteralPath (Join-Path $source 'include\FidelityFX\host\ffx_cacao.h'))) {
    if (Test-Path -LiteralPath $SdkRoot) {
        throw "Incomplete CACAO SDK at '$SdkRoot'. Restore that dependency before retrying."
    }
    $archive = Join-Path $root 'Build\FidelityFX-CACAO-v1.1.4.zip'
    $extract = Join-Path $root 'Build\FidelityFX-CACAO-v1.1.4-extract'
    if (Test-Path -LiteralPath $extract) {
        throw "Extraction directory already exists: '$extract'."
    }
    New-Item -ItemType Directory -Path (Join-Path $root 'Build') -Force | Out-Null
    try {
        & curl.exe --fail --location --retry 3 --connect-timeout 30 --max-time 1200 --output $archive `
            'https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/archive/refs/tags/v1.1.4.zip'
        if ($LASTEXITCODE -ne 0) {
            throw "CACAO SDK download failed (curl exit code $LASTEXITCODE)."
        }
        Expand-Archive -LiteralPath $archive -DestinationPath $extract
        $package = Join-Path $extract 'FidelityFX-SDK-1.1.4'
        if (-not (Test-Path -LiteralPath (Join-Path $package 'sdk\include\FidelityFX\host\ffx_cacao.h'))) {
            throw 'The downloaded SDK does not contain CACAO.'
        }
        Move-Item -LiteralPath $package -Destination $SdkRoot
    }
    finally {
        if (Test-Path -LiteralPath $archive) { Remove-Item -LiteralPath $archive }
        if (Test-Path -LiteralPath $extract) { Remove-Item -LiteralPath $extract -Recurse }
    }
}

& $CMakePath -S $source -B $build -G 'Visual Studio 18 2026' -A x64 `
    "-DCMAKE_GENERATOR_INSTANCE=$VisualStudioPath" -DFFX_API_BACKEND=DX12_X64 `
    -DFFX_CACAO=ON -DFFX_ALL=OFF -DFFX_BUILD_AS_DLL=OFF `
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>'
if ($LASTEXITCODE -ne 0) {
    throw 'CACAO SDK CMake configure failed.'
}
& $CMakePath --build $build --config $Configuration --target ffx_cacao_x64 ffx_backend_dx12_x64 --parallel
if ($LASTEXITCODE -ne 0) {
    throw 'CACAO SDK build failed.'
}
