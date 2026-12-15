[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$SourceDir,
    [Parameter(Mandatory = $true)][string]$Out
)

$ErrorActionPreference = 'Stop'
$thumbprint = $env:CDM_SIGNING_THUMBPRINT
$timestamp = $env:CDM_TIMESTAMP_URL
if ($thumbprint -notmatch '^[a-fA-F0-9]{40}$' -or $timestamp -notmatch '^https?://\S+$') {
    throw 'Configure the signing certificate thumbprint and RFC 3161 timestamp URL.'
}
$cert = Get-Item -LiteralPath "Cert:\CurrentUser\My\$thumbprint"
if (-not $cert.HasPrivateKey) { throw 'The signing account cannot access the signing key.' }
$signTool = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits/10/bin/10.0.26100.0/x64/signtool.exe'

$verify = {
    param([string]$Path)
    & $signTool verify /pa /all /tw /v $Path | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Authenticode verification failed for $Path." }
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    if ($signature.Status -ne 'Valid' -or
        $signature.SignerCertificate.Thumbprint -ne $cert.Thumbprint -or
        -not $signature.TimeStamperCertificate) {
        throw "Unexpected publisher or missing timestamp for $Path."
    }
}.GetNewClosure()

$sign = {
    param([string]$Path)
    & $signTool sign /sha1 $thumbprint /fd SHA256 /tr $timestamp /td SHA256 $Path | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Signing failed for $Path." }
    & $verify $Path
}.GetNewClosure()

& "$PSScriptRoot/build-setup.ps1" -SourceDir $SourceDir -Out $Out -Sign $sign
& "$PSScriptRoot/check-setup.ps1" -Out $Out -VerifySignature $verify
