[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$SdkRoot,

    [Parameter(Mandatory)]
    [string]$BuildDir,

    [string]$CMake = 'cmake',
    [string]$Generator,
    [switch]$Discover
)

$ErrorActionPreference = 'Stop'
$sdkPath = (Resolve-Path -LiteralPath $SdkRoot).ProviderPath
$buildPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildDir)
$cmakeCommand = Get-Command $CMake -CommandType Application -ErrorAction Stop

if (-not (Test-Path -LiteralPath (Join-Path $sdkPath 'app/CRSDK/CameraRemote_SDK.h') -PathType Leaf)) {
    throw "Sony SDK headers are missing. Extract SimpleCli.zip from the Win64 SDK and pass its root to -SdkRoot."
}

$cache = Join-Path $buildPath 'CMakeCache.txt'
if (Test-Path -LiteralPath $cache -PathType Leaf) {
    $sdkEntry = Select-String -LiteralPath $cache -Pattern '^CRSDK_ROOT:PATH='
    $normalizedSdk = $sdkPath.Replace('\', '/')
    if ($sdkEntry -and $sdkEntry.Line -ne "CRSDK_ROOT:PATH=$normalizedSdk") {
        throw "This build directory uses a different SDK. Choose a fresh -BuildDir."
    }
}

$configure = @('-S', $PSScriptRoot, '-B', $buildPath, '-A', 'x64', "-DCRSDK_ROOT=$sdkPath")
if ($Generator) {
    $configure += @('-G', $Generator)
}
& $cmakeCommand.Source @configure
if ($LASTEXITCODE -ne 0) {
    throw "CMake configuration failed with exit code $LASTEXITCODE."
}

& $cmakeCommand.Source --build $buildPath --config Release
if ($LASTEXITCODE -ne 0) {
    throw "Native host build failed with exit code $LASTEXITCODE."
}

$hostPath = Join-Path $buildPath 'Release/alpha_tether_host.exe'
Write-Host "Native host built at $hostPath"
if ($Discover) {
    & $hostPath --enumerate-once
    if ($LASTEXITCODE -ne 0) {
        throw "Camera discovery failed with exit code $LASTEXITCODE."
    }
}
