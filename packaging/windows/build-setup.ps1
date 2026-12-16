# Build the Windows x64 offline setup EXE from the prepared desktop stage.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$SourceDir,
    [Parameter(Mandatory = $true)][string]$Out,
    [scriptblock]$Sign
)

$ErrorActionPreference = 'Stop'
if ($Sign) {
    foreach ($program in @('cdm.exe', 'cdm-gui.exe', 'cdm_native_host.exe')) {
        & $Sign (Join-Path $SourceDir $program)
    }
}
$msi = & "$PSScriptRoot/build-msi.ps1" -SourceDir $SourceDir -Out $Out -Sign $Sign
$wix = (Get-Command wix).Source
$bal = 'WixToolset.Bal.wixext/4.0.6'
$util = 'WixToolset.Util.wixext/4.0.6'
$name = "cdm-$($msi.ProductVersion)-windows-x86_64-setup.exe"
$internal = Split-Path -Path $msi.Path -Parent
$buildOutput = Join-Path $internal $name
$setup = Join-Path $Out $name
& "$PSScriptRoot/build-setup-wizard.ps1" -Out $internal
$wizard = Join-Path $internal 'cdm-setup-wizard.dll'
if ($Sign) { & $Sign $wizard }

$buildOptions = @(
    'build', '-arch', 'x64', '-ext', $bal, '-ext', $util,
    '-d', "MsiVersion=$($msi.NumericVersion)",
    '-d', "ProductVersion=$($msi.ProductVersion)",
    '-d', "IconSource=$PSScriptRoot/../../resources/cdm.ico",
    '-d', "MsiSource=$($msi.Path)",
    '-d', "SetupFileName=$name",
    '-d', "SetupTheme=$PSScriptRoot/setup-theme.xml",
    '-d', "SetupLicense=$(Join-Path $internal 'setup-license.rtf')",
    '-d', "SetupRail=$(Join-Path $internal 'setup-rail.png')",
    '-d', "SetupWizard=$wizard",
    '-d', "EstimatedSizeKiB=$($msi.EstimatedSizeKiB)",
    "$PSScriptRoot/bundle.wxs", '-o', $buildOutput
)
& $wix @buildOptions | Out-Host
if ($LASTEXITCODE -ne 0) {
    throw "WiX could not build the bundle. Verify that these pinned extensions are installed: $bal and $util."
}

if ($Sign) {
    $engine = Join-Path $internal 'burn-engine.exe'
    $reattached = Join-Path $internal 'reattached.exe'
    & $wix burn detach $buildOutput -engine $engine | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'Could not detach the Burn engine.' }
    & $Sign $engine
    & $wix burn reattach $buildOutput -engine $engine -o $reattached | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'Could not reattach the signed Burn engine.' }
    Move-Item -LiteralPath $reattached -Destination $buildOutput -Force
    & $Sign $buildOutput
}
Move-Item -LiteralPath $buildOutput -Destination $setup -Force
Write-Host "Setup: $setup"
