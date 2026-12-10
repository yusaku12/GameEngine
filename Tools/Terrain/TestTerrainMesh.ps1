[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Debug"
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$logs = Join-Path $root "Build\GameEngine\x64\$Configuration\GameEngine.tlog"
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (!(Test-Path -LiteralPath $vswhere)) { throw "Visual Studio Installer/vswhere.exe was not found." }
$visualStudio = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$visualStudio) { throw "Visual Studio C++ build tools were not found." }
$setup = Join-Path $visualStudio "VC\Auxiliary\Build\vcvars64.bat"
$compileLog = Join-Path $logs "CL.command.1.tlog"
$linkLog = Join-Path $logs "link.command.1.tlog"
if (!(Test-Path -LiteralPath $compileLog) -or !(Test-Path -LiteralPath $linkLog)) {
    throw "Build GameEngine.vcxproj for $Configuration|x64 first. The tests reuse its compiler/linker settings and object files."
}
$compileLines = @(Get-Content -LiteralPath $compileLog -Encoding Unicode)
$source = Join-Path $root "Source\Terrain\Generation\TerrainGpuMesh.cpp"
$index = -1
for ($i = 0; $i -lt $compileLines.Count; ++$i) {
    if ($compileLines[$i] -ieq "^$source") { $index = $i; break }
}
if ($index -lt 0 -or $index + 1 -ge $compileLines.Count) { throw "Terrain mesh compiler settings were not found in the build log." }
$linkLines = @(Get-Content -LiteralPath $linkLog -Encoding Unicode)
if ($linkLines.Count -lt 3) { throw "Invalid linker build log." }
$temporary = Join-Path ([System.IO.Path]::GetTempPath()) ("GameEngine-TerrainMesh-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $temporary | Out-Null
$previousPath = $env:PATH
Push-Location $root
try {
    $object = Join-Path $temporary "TestTerrainMesh.obj"
    $executable = Join-Path $temporary "TestTerrainMesh.exe"
    $testSource = Join-Path $PSScriptRoot "TestTerrainMesh.cpp"
    $compile = $compileLines[$index + 1] -replace '/Yu"[^"]*"', '/Y-'
    $compile = $compile -replace '/Fo"[^"]*"', ('/Fo"' + $object + '"')
    $compile = $compile -replace '/Fd"[^"]*"', ('/Fd"' + (Join-Path $temporary "compile.pdb") + '"')
    $compile = $compile -replace ('"?' + [regex]::Escape($source) + '"?'), ('"' + $testSource + '"')
    $link = $linkLines[1] -replace '/OUT:"[^"]*"', ('/OUT:"' + $executable + '"')
    $link = $link -replace '/PDB:"[^"]*"', ('/PDB:"' + (Join-Path $temporary "link.pdb") + '"')
    $link = $link -replace '/ILK:"[^"]*"', ('/ILK:"' + (Join-Path $temporary "link.ilk") + '"')
    $link = $link -replace '/IMPLIB:"[^"]*"', ('/IMPLIB:"' + (Join-Path $temporary "test.lib") + '"')
    $link = $link -replace '/SUBSYSTEM:WINDOWS', '/SUBSYSTEM:CONSOLE'
    $objects = @($linkLines | Select-Object -Skip 2 | Where-Object { $_ -notmatch '\\MAIN\.OBJ"?$' })
    $compileResponse = Join-Path $temporary "compile.rsp"
    $linkResponse = Join-Path $temporary "link.rsp"
    Set-Content -LiteralPath $compileResponse -Value $compile -Encoding Unicode
    Set-Content -LiteralPath $linkResponse -Value @($link, $objects, ('"' + $object + '"')) -Encoding Unicode
    & $env:ComSpec /d /c ('call "' + $setup + '" >nul && cl @"' + $compileResponse + '" && link @"' + $linkResponse + '"')
    if ($LASTEXITCODE -ne 0) { throw "Terrain mesh test compilation/linking failed ($LASTEXITCODE)." }
    $env:PATH = (Join-Path $root "x64\$Configuration") + ";" + $env:PATH
    & $executable
    if ($LASTEXITCODE -ne 0) { throw "Terrain mesh tests failed ($LASTEXITCODE)." }
}
finally {
    $env:PATH = $previousPath
    Pop-Location
    Get-ChildItem -LiteralPath $temporary -File | ForEach-Object { Remove-Item -LiteralPath $_.FullName }
    Remove-Item -LiteralPath $temporary
}
