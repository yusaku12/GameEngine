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

# Match the host's six uint elements with one counter per shader buffer element.
$spdSource = Join-Path $source 'include\FidelityFX\gpu\spd\ffx_spd_callbacks_hlsl.h'
$spdText = [System.IO.File]::ReadAllText($spdSource)
$spdChanged = $false
$atomicLayoutFixes = @(
    @{ Before = 'struct SpdGlobalAtomicBuffer { FfxUInt32 counter[6]; };'
       After = 'struct SpdGlobalAtomicBuffer { FfxUInt32 counter; };'; Count = 1 },
    @{ Before = 'rw_internal_global_atomic[0].counter[slice]'
       After = 'rw_internal_global_atomic[slice].counter'; Count = 2 }
)
foreach ($fix in $atomicLayoutFixes) {
    $beforeCount = [regex]::Matches($spdText, [regex]::Escape($fix.Before)).Count
    $afterCount = [regex]::Matches($spdText, [regex]::Escape($fix.After)).Count
    if ($beforeCount -eq $fix.Count -and $afterCount -eq 0) {
        $spdText = $spdText.Replace($fix.Before, $fix.After)
        $spdChanged = $true
    }
    elseif ($beforeCount -ne 0 -or $afterCount -ne $fix.Count) {
        throw 'Unrecognized SPD atomic-buffer layout. Expected FidelityFX SDK 1.1.4.'
    }
}
if ($spdChanged) {
    [System.IO.File]::WriteAllText($spdSource, $spdText, [System.Text.UTF8Encoding]::new($false))
    Write-Host '[FidelityFX] Corrected SPD 1.1.4 shader atomic-buffer layout (24 -> 4-byte stride).'
}

# SSSR 1.1.4 declares a uint atomic counter as a one-byte structured buffer.
$sssrSource = Join-Path $source 'src\components\sssr\ffx_sssr.cpp'
$sssrText = [System.IO.File]::ReadAllText($sssrSource)
$atomicPrefix = '(?s)(L"SSSR_SpdAtomicCounter",\s*FFX_RESOURCE_TYPE_BUFFER,\s*FFX_RESOURCE_USAGE_UAV,\s*FFX_SURFACE_FORMAT_R32_UINT,\s*)'
$atomicSuffix = '(\s*FFX_RESOURCE_FLAGS_ALIASABLE,\s*\{FFX_RESOURCE_INIT_DATA_TYPE_VALUE,\s*)'
$oldAtomic = $atomicPrefix + '1,(\s*)1,(\s*)1,' + $atomicSuffix + '1,'
$newAtomic = $atomicPrefix + '4,(\s*)4,(\s*)1,' + $atomicSuffix + '4,'
$oldCount = [regex]::Matches($sssrText, $oldAtomic).Count
$newCount = [regex]::Matches($sssrText, $newAtomic).Count
if ($oldCount -eq 1 -and $newCount -eq 0) {
    $sssrText = [regex]::Replace($sssrText, $oldAtomic, '${1}4,${2}4,${3}1,${4}4,')
    [System.IO.File]::WriteAllText($sssrSource, $sssrText, [System.Text.UTF8Encoding]::new($false))
    Write-Host '[FidelityFX] Corrected SSSR 1.1.4 SPD counter size and stride.'
}
elseif ($oldCount -ne 0 -or $newCount -ne 1) {
    throw 'Unrecognized SSSR atomic-buffer layout. Expected FidelityFX SDK 1.1.4.'
}

# Propagate the reflection denoiser's dispatch error instead of reporting success.
$oldDispatchReturn = '(?s)(FfxErrorCode errorCode = ffxDenoiserContextDispatchReflections\(.*?fpUnregisterResources\(.*?context->effectContextId\);\s*)return FFX_OK;'
$newDispatchReturn = '(?s)(FfxErrorCode errorCode = ffxDenoiserContextDispatchReflections\(.*?fpUnregisterResources\(.*?context->effectContextId\);\s*)return errorCode;'
$oldCount = [regex]::Matches($sssrText, $oldDispatchReturn).Count
$newCount = [regex]::Matches($sssrText, $newDispatchReturn).Count
if ($oldCount -eq 1 -and $newCount -eq 0) {
    $sssrText = [regex]::Replace($sssrText, $oldDispatchReturn, '${1}return errorCode;')
    [System.IO.File]::WriteAllText($sssrSource, $sssrText, [System.Text.UTF8Encoding]::new($false))
}
elseif ($oldCount -ne 0 -or $newCount -ne 1) {
    throw 'Unrecognized SSSR dispatch implementation. Expected FidelityFX SDK 1.1.4.'
}

# Reprojection reads the previous history; subsequent passes must read the values it just wrote.
# History textures are otherwise uninitialized when reprojection first reads them.
$denoiserSource = Join-Path $source 'src\components\denoiser\ffx_denoiser.cpp'
$denoiserText = [System.IO.File]::ReadAllText($denoiserSource)
$denoiserChanged = $false
$historyDeclaration = '    const bool initializeHistory = context->isFirstReflectionsFrame;'
$historyAnchor = 'static FfxErrorCode denoiserDispatchReflections(FfxDenoiserContext_Private* context, const FfxDenoiserReflectionsDispatchDescription* params)'
$historyCopies = @'
    if (initializeHistory) {
        FfxGpuJobDescription job = { FFX_GPU_JOB_COPY };
        const uint32_t src[] = { FFX_DENOISER_RESOURCE_IDENTIFIER_INPUT_NORMAL, FFX_DENOISER_RESOURCE_IDENTIFIER_EXTRACTED_ROUGHNESS, FFX_DENOISER_RESOURCE_IDENTIFIER_INPUT_DEPTH_HIERARCHY, FFX_DENOISER_RESOURCE_IDENTIFIER_RADIANCE_0 };
        const uint32_t dst[] = { FFX_DENOISER_RESOURCE_IDENTIFIER_NORMAL_HISTORY, FFX_DENOISER_RESOURCE_IDENTIFIER_ROUGHNESS_HISTORY, FFX_DENOISER_RESOURCE_IDENTIFIER_DEPTH_HISTORY, FFX_DENOISER_RESOURCE_IDENTIFIER_RADIANCE_1 };
        for (size_t i = 0; i < FFX_ARRAY_ELEMENTS(src); ++i) {
            job.copyJobDescriptor.src = context->srvResources[src[i]];
            job.copyJobDescriptor.dst = context->srvResources[dst[i]];
            context->contextDescription.backendInterface.fpScheduleGpuJob(&context->contextDescription.backendInterface, &job);
        }
    }
'@
$historyCopyAnchor = '    context->contextDescription.backendInterface.fpRegisterResource(&context->contextDescription.backendInterface, &params->output,                     context->effectContextId, &context->srvResources[FFX_DENOISER_RESOURCE_IDENTIFIER_OUTPUT]);'
$reprojectAnchor = '    scheduleIndirectReflectionsDispatch(context, &context->pipelineReprojectReflections, &context->uavResources[FFX_DENOISER_RESOURCE_IDENTIFIER_INDIRECT_ARGS], 12);'
$pingPong = @'
    context->srvResources[FFX_DENOISER_RESOURCE_IDENTIFIER_SAMPLE_COUNT] = context->srvResources[sampleCountUavResourceIndex];
    context->srvResources[FFX_DENOISER_RESOURCE_IDENTIFIER_AVERAGE_RADIANCE] = context->srvResources[averageRadianceUavResourceIndex];
'@
foreach ($fix in @(
    @{ Anchor = $historyAnchor + "`n{"; Addition = $historyDeclaration },
    @{ Anchor = $historyCopyAnchor; Addition = $historyCopies },
    @{ Anchor = $reprojectAnchor; Addition = $pingPong }
)) {
    $anchor = $fix.Anchor.Replace("`r`n", "`n")
    $addition = $fix.Addition.Replace("`r`n", "`n")
    $denoiserText = $denoiserText.Replace("`r`n", "`n")
    $anchorCount = [regex]::Matches($denoiserText, [regex]::Escape($anchor)).Count
    $additionCount = [regex]::Matches($denoiserText, [regex]::Escape($addition)).Count
    if ($anchorCount -ne 1 -or $additionCount -gt 1) {
        throw 'Unrecognized reflection denoiser implementation. Expected FidelityFX SDK 1.1.4.'
    }
    if ($additionCount -eq 0) {
        $denoiserText = $denoiserText.Replace($anchor, $anchor + "`n" + $addition)
        $denoiserChanged = $true
    }
}
if ($denoiserChanged) {
    [System.IO.File]::WriteAllText($denoiserSource, $denoiserText, [System.Text.UTF8Encoding]::new($false))
    Write-Host '[FidelityFX] Corrected SSSR reflection denoiser history initialization and ping-pong.'
}

# Buffer descriptions store stride in height, not the number of upload rows.
$backendSource = Join-Path $source 'src\backends\dx12\ffx_dx12.cpp'
$backendText = [System.IO.File]::ReadAllText($backendSource)
$oldUploadLoop = 'currentRowIndex < createResourceDescription->resourceDescription.height'
$newUploadLoop = 'currentRowIndex < rowCount'
$oldCount = [regex]::Matches($backendText, [regex]::Escape($oldUploadLoop)).Count
$newCount = [regex]::Matches($backendText, [regex]::Escape($newUploadLoop)).Count
if ($oldCount -eq 1 -and $newCount -eq 0) {
    $backendText = $backendText.Replace($oldUploadLoop, $newUploadLoop)
    [System.IO.File]::WriteAllText($backendSource, $backendText, [System.Text.UTF8Encoding]::new($false))
    Write-Host '[FidelityFX] Corrected DX12 upload row count.'
}
elseif ($oldCount -ne 0 -or $newCount -ne 1) {
    throw 'Unrecognized DX12 upload layout. Expected FidelityFX SDK 1.1.4.'
}

& $CMakePath -S $source -B $build -G 'Visual Studio 18 2026' -A x64 `
    "-DCMAKE_GENERATOR_INSTANCE=$VisualStudioPath" -DFFX_API_BACKEND=DX12_X64 `
    -DFFX_CACAO=ON -DFFX_SPD=ON -DFFX_DOF=ON -DFFX_SSSR=ON -DFFX_DENOISER=ON -DFFX_ALL=OFF -DFFX_BUILD_AS_DLL=OFF `
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>'
if ($LASTEXITCODE -ne 0) {
    throw 'CACAO/SPD/DoF/SSSR SDK CMake configure failed.'
}
& $CMakePath --build $build --config $Configuration --target ffx_cacao_x64 ffx_spd_x64 ffx_dof_x64 ffx_sssr_x64 ffx_denoiser_x64 ffx_backend_dx12_x64 --parallel
if ($LASTEXITCODE -ne 0) {
    throw 'CACAO/SPD/DoF/SSSR SDK build failed.'
}
