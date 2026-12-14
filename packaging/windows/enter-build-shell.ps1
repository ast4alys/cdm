$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -version '[17.0,18.0)' -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio 2022 with the C++ toolset is required.' }
$vcvars = Join-Path $vs 'VC/Auxiliary/Build/vcvarsall.bat'
$variables = & cmd.exe /d /c "call `"$vcvars`" x64 10.0.26100.0 -vcvars_ver=14.44 >nul && set"
if ($LASTEXITCODE -ne 0) { throw 'Could not initialize the x64 developer shell.' }
foreach ($line in $variables) {
    if ($line -match '^([^=]+)=(.*)$') {
        Set-Item -LiteralPath "Env:$($Matches[1])" -Value $Matches[2]
    }
}
if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64' -or $env:VCToolsVersion -notlike '14.44.*' -or
    $env:WindowsSDKVersion.TrimEnd('\') -ne '10.0.26100.0') {
    throw 'MSVC 14.44 and Windows SDK 10.0.26100.0 for x64 are required.'
}
$env:GPUI_FXC_PATH = Join-Path $env:WindowsSdkVerBinPath 'x64\fxc.exe'
if (!(Test-Path -LiteralPath $env:GPUI_FXC_PATH -PathType Leaf)) {
    throw 'The x64 Windows SDK shader compiler fxc.exe is required.'
}
