[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Out,
    [switch]$Test
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath "$PSScriptRoot/../..").Path
$null = New-Item -ItemType Directory -Force -Path $Out
$compiler = Get-Command cl.exe -ErrorAction Stop
$options = @('/nologo', '/std:c11', '/LD', '/MT', '/O2', '/W4', '/WX',
    '/D_CRT_SECURE_NO_WARNINGS', '/DCDM_MSI_CUSTOM_ACTION', '/DCJSON_HIDE_SYMBOLS')
if ($Test) { $options += '/DCDM_ENABLE_TEST_FAILPOINTS=1' }

# The installer DLL stays in the MSI Binary table and uses only system DLLs.
$build = New-Item -ItemType Directory -Force -Path (Join-Path $Out 'lifecycle-build')
Push-Location -LiteralPath $build.FullName
try {
    & $compiler.Source @options "$PSScriptRoot/install-lifecycle.c" `
        "$root/src/platform/browser_registration_windows.c" `
        "$root/src/platform/daemon_autostart.c" `
        "$root/src/platform/ipc_transport_windows.c" `
        "$root/src/vendor/cJSON.c" `
        /link /MACHINE:X64 /OUT:../cdm-lifecycle.dll msi.lib advapi32.lib | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'Could not build the x64 MSI lifecycle actions.' }
} finally {
    Pop-Location
}
