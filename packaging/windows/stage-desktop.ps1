[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [Parameter(Mandatory = $true)][string]$StageDir
)

$ErrorActionPreference = 'Stop'
& python -B "$PSScriptRoot/stage_desktop.py" stage --build-dir $BuildDir --stage-dir $StageDir
exit $LASTEXITCODE
