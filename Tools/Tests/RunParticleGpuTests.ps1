$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) {
    throw 'Visual Studio Installer was not found.'
}
$visualStudio = & $vswhere -latest -products '*' -requires Microsoft.Component.MSBuild -property installationPath
if ($LASTEXITCODE -ne 0 -or -not $visualStudio) {
    throw 'Visual Studio with MSBuild was not found.'
}
$msbuild = Join-Path $visualStudio 'MSBuild\Current\Bin\MSBuild.exe'
$vcvars = Join-Path $visualStudio 'VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path -LiteralPath $msbuild) -or -not (Test-Path -LiteralPath $vcvars)) {
    throw 'MSBuild or the C++ compiler environment was not found.'
}

$work = Join-Path ([System.IO.Path]::GetTempPath()) ('GameEngineParticleTests-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work -ErrorAction Stop | Out-Null
Push-Location $root
try {
    & $msbuild 'GameEngine.sln' /t:Build /p:Configuration=Debug /p:Platform=x64 /m /nologo /v:minimal
    if ($LASTEXITCODE -ne 0) { throw 'Debug build failed.' }

    $tlog = Get-Content -LiteralPath 'Build\GameEngine\x64\Debug\GameEngine.tlog\link.command.1.tlog'
    if ($tlog.Count -lt 3 -or -not $tlog[1].Contains('/SUBSYSTEM:WINDOWS')) {
        throw 'The Debug linker command could not be located.'
    }
    $link = $tlog[1] -replace '/OUT:"[^"]*"', ('/OUT:"' + $work + '\ParticleGpuRenderTests.exe"') `
        -replace '/PDB:"[^"]*"', ('/PDB:"' + $work + '\ParticleGpuRenderTests.pdb"') `
        -replace '/ILK:"[^"]*"', ('/ILK:"' + $work + '\ParticleGpuRenderTests.ilk"') `
        -replace '/IMPLIB:"[^"]*"', ('/IMPLIB:"' + $work + '\ParticleGpuRenderTests.lib"') `
        -replace '/SUBSYSTEM:WINDOWS', '/SUBSYSTEM:CONSOLE /ENTRY:mainCRTStartup'
    $response = Join-Path $work 'ParticleGpuRenderTests.rsp'
    $lines = @($link) + $tlog[2..($tlog.Count - 1)] + ('"' + $work + '\ParticleGpuRenderTests.obj"')
    [System.IO.File]::WriteAllLines($response, $lines, [System.Text.Encoding]::Unicode)

    $includes = '/I"." /I"Source" /I"Library" /I"Library\flatbuffers\include" /I"Library\spdlog\include" ' +
        '/I"Library\DirectXTex-main\Common" /I"Library\DirectXTex-main\DirectXTex"'
    $flags = '/nologo /EHsc /std:c++20 /utf-8 /MTd /D_DEBUG /W4 /WX'
    $objects = 'Build\GameEngine\x64\Debug'
    $queueCommand = "call `"$vcvars`" >nul && cl $flags $includes " +
        "/Fo`"$work\ParticleGpuQueueTests.obj`" Tools\Tests\ParticleGpuQueueTests.cpp " +
        "`"$objects\ParticleRenderSubmission.obj`" `"$objects\Logger.obj`" " +
        "`"$objects\SimpleMath.obj`" `"$objects\Pch.obj`" " +
        "/Fe`"$work\ParticleGpuQueueTests.exe`" /link /DEBUG && `"$work\ParticleGpuQueueTests.exe`""
    & $env:ComSpec /c $queueCommand
    if ($LASTEXITCODE -ne 0) { throw 'GPU submission queue tests failed.' }

    $renderCommand = "call `"$vcvars`" >nul && cl /c $flags $includes " +
        "/Fo`"$work\ParticleGpuRenderTests.obj`" Tools\Tests\ParticleGpuRenderTests.cpp " +
        "&& link @`"$response`" && set `"PATH=$root\x64\Debug;%PATH%`" " +
        "&& `"$work\ParticleGpuRenderTests.exe`""
    & $env:ComSpec /c $renderCommand
    if ($LASTEXITCODE -ne 0) { throw 'GPU particle rendering tests failed.' }
}
finally {
    Pop-Location
    Remove-Item -LiteralPath $work -Recurse -Force
}
