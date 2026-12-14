#requires -Version 5.0
[CmdletBinding(PositionalBinding = $false)]
param(
    [ValidateSet('Release', 'Debug', 'RelWithDebInfo', 'MinSizeRel')]
    [string]$Config = 'Release',
    [ValidateSet('none', 'address')]
    [string]$Sanitize = 'none',
    [string]$BuildDir,
    [ValidateSet('clippi', 'clippi_core', 'clippi_tests', 'clippi_core_example')]
    [string]$Target,
    [switch]$Clean,
    [switch]$Test,
    [switch]$CoreOnly,
    [switch]$Examples,
    [string]$InstallPrefix,
    [switch]$Package,
    [string]$CurlArchive,
    [switch]$Help,
    [string[]]$TestArgs
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if ($Help) {
    Write-Output @'
usage: tools\build.ps1 [-Config Release|Debug|RelWithDebInfo|MinSizeRel]
       [-CoreOnly] [-Examples] [-Test] [-TestArgs session,tools]
       [-BuildDir path] [-Target name] [-Clean] [-InstallPrefix path]
       [-Package] [-CurlArchive path]
Requires Visual Studio C++ tools, CMake 3.28+ and Ninja (included with
Visual Studio's C++ CMake tools). -Clean rebuilds without deleting the cache.
'@
    return
}
function Invoke-Checked([string]$Exe, [string[]]$Arguments) {
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Exe failed (exit $LASTEXITCODE)." }
}
if ($TestArgs) {
    $TestArgs = @($TestArgs | ForEach-Object { $_ -split ',' } | Where-Object { $_ -ne '--' })
    $Test = $true
}
if ($Package -and ($CoreOnly -or $Config -eq 'Debug' -or $Sanitize -ne 'none')) {
    throw '-Package requires a non-Debug, non-sanitized CLI build.'
}
if ($CoreOnly -and $Target -eq 'clippi') { throw '-CoreOnly cannot build the CLI.' }
if (-not $Target) { $Target = if ($CoreOnly) { 'clippi_core' } else { 'clippi' } }
if ($Package -or ($InstallPrefix -and -not $CoreOnly)) { $Target = 'clippi' }
if (-not $BuildDir) { $BuildDir = if ($CoreOnly) { 'out\core' } else { 'build' } }
$root = Split-Path -Parent $PSScriptRoot
$build = [IO.Path]::GetFullPath($(if ([IO.Path]::IsPathRooted($BuildDir)) {
    $BuildDir
} else { Join-Path $root $BuildDir }))
. (Join-Path $PSScriptRoot 'package.ps1')

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Install the Visual Studio Desktop development with C++ workload.' }
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) {
    $vs = & $vswhere -latest -prerelease -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (-not $vs) { throw 'Visual Studio C++ build tools were not found.' }
$cmakeTools = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake'
$env:PATH = "$(Join-Path $cmakeTools 'CMake\bin');$(Join-Path $cmakeTools 'Ninja');$(Split-Path -Parent $vswhere);$env:PATH"
$cmake = (Get-Command cmake.exe -ErrorAction Stop).Source
Get-Command ninja.exe -ErrorAction Stop | Out-Null
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$environment = & $env:ComSpec /d /c "call `"$vcvars`" >nul && set"
if ($LASTEXITCODE -ne 0) { throw 'Visual Studio toolchain initialization failed.' }
foreach ($line in $environment) {
    if ($line -match '^([^=]+)=(.*)$') { [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process') }
}
$toolBin = Join-Path $env:VCToolsInstallDir 'bin\Hostx64\x64'

New-Item -ItemType Directory -Force $build | Out-Null
$lock = [IO.File]::Open((Join-Path $build '.clippi-build.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    $buildTests = $Test -or $Target -eq 'clippi_tests'
    $buildExample = $Examples -or $Target -eq 'clippi_core_example'
    $configure = @('-S', $root, '-B', $build, '-G', 'Ninja',
        "-DCMAKE_BUILD_TYPE=$Config",
        "-DCLIPPI_BUILD_CLI=$(-not $CoreOnly)",
        "-DCLIPPI_BUILD_TESTS=$buildTests",
        "-DCLIPPI_BUILD_EXAMPLES=$buildExample",
        "-DCLIPPI_SANITIZE=$Sanitize")
    if (-not $CoreOnly -and $PSBoundParameters.ContainsKey('CurlArchive')) {
        if ($CurlArchive) { $CurlArchive = [IO.Path]::GetFullPath($CurlArchive) }
        $configure += "-DCLIPPI_CURL_ARCHIVE:FILEPATH=$CurlArchive"
    }
    Invoke-Checked $cmake $configure
    $targets = @($Target)
    if ($buildTests) { $targets += 'clippi_tests' }
    if ($buildExample) { $targets += 'clippi_core_example' }
    if ($InstallPrefix) { $targets += 'clippi_core' }
    $arguments = @('--build', $build, '--config', $Config, '--parallel',
        '--target') + @($targets | Select-Object -Unique)
    if ($Clean) { $arguments += '--clean-first' }
    Invoke-Checked $cmake $arguments

    if ($Test) {
        Invoke-Checked (Join-Path $build 'clippi_tests.exe') $TestArgs
        if (-not $TestArgs) {
            Invoke-Checked $cmake @('-P', (Join-Path $build 'generated\test_platform.cmake'))
        }
    }
    if ($Examples) { Invoke-Checked (Join-Path $build 'examples\core\clippi_core_example.exe') @() }
    if ($InstallPrefix -or $Package) {
        if ($InstallPrefix) {
            $prefix = [IO.Path]::GetFullPath($(if ([IO.Path]::IsPathRooted($InstallPrefix)) {
                $InstallPrefix
            } else { Join-Path $root $InstallPrefix }))
            Invoke-Checked $cmake @('--install', $build, '--config', $Config, '--prefix', $prefix, '--component', 'sdk')
            if (-not $CoreOnly) { Install-Runtime $prefix }
        }
        if ($Package) { Package-Clippi }
    }
    Write-Host "Ready: $build"
} finally { $lock.Dispose() }
