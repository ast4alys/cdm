# Build the internal MSI used by build-setup.ps1.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$SourceDir,
    [Parameter(Mandatory = $true)][string]$Out,
    [scriptblock]$Sign
)

$ErrorActionPreference = 'Stop'
$wix = Get-Command wix -ErrorAction SilentlyContinue
if (-not $wix) {
    throw 'Install the pinned WiX tool with: dotnet tool install --global wix --version 4.0.6'
}
$toolVersion = & $wix.Source --version
if ($LASTEXITCODE -ne 0 -or $toolVersion -notmatch '^4\.0\.6(?:\+\S+)?$') {
    throw "WiX 4.0.6 is required. Found: $toolVersion"
}

$metadataJson = & python -B "$PSScriptRoot/prepare-msi.py" $SourceDir (Join-Path $Out 'internal')
if ($LASTEXITCODE -ne 0) { throw 'Could not prepare the desktop MSI payload.' }
$metadata = $metadataJson | ConvertFrom-Json
$msi = Join-Path $metadata.directory "cdm-$($metadata.product)-windows-x86_64.msi"
$marker = Join-Path $metadata.directory 'install-source'
$payload = Join-Path $metadata.directory 'payload.wxs'
$lifecycle = Join-Path $metadata.directory 'cdm-lifecycle.dll'
& "$PSScriptRoot/build-lifecycle.ps1" -Out $metadata.directory
if ($Sign) { & $Sign $lifecycle }

$buildOptions = @(
    'build', '-arch', 'x64',
    '-d', "MsiVersion=$($metadata.msi)",
    '-d', "ProductVersion=$($metadata.product)",
    '-d', "EstimatedSizeKiB=$($metadata.estimatedSizeKiB)",
    '-d', "IconSource=$PSScriptRoot/../../resources/cdm.ico",
    '-d', "MarkerSource=$marker",
    '-d', "LifecycleSource=$lifecycle",
    "$PSScriptRoot/cdm.wxs", $payload, '-o', $msi
)
& $wix.Source @buildOptions | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'WiX could not build the desktop MSI.' }
if ($Sign) { & $Sign $msi }

[pscustomobject]@{
    Path = $msi
    ProductVersion = $metadata.product
    NumericVersion = $metadata.msi
    EstimatedSizeKiB = $metadata.estimatedSizeKiB
}
