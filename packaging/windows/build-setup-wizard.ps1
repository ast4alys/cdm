[CmdletBinding()]
param([Parameter(Mandatory = $true)][string]$Out)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath "$PSScriptRoot/../..").Path
$output = (New-Item -ItemType Directory -Force -Path $Out).FullName
$build = (New-Item -ItemType Directory -Force -Path (Join-Path $output 'wizard-build')).FullName
$sdk = if ($env:CDM_WIX_SDK_DIR) { $env:CDM_WIX_SDK_DIR } else { $build }
$sdkVersion = '4.0.6'
$packages = [ordered]@{
    'wixtoolset.bootstrappercore.native' = 'B2EFC209ABE6E22A9278008DC2D3B36A06872B5D37F1D95E6DCE7374D21056D2'
    'wixtoolset.balutil' = '86C263990274F6F3340132CF355316D55385CA53AC16533977D9DE85D1E4C8A5'
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
$headers = @('BootstrapperEngine.h', 'BootstrapperApplication.h', 'BAFunctions.h')
foreach ($package in $packages.Keys) {
    $filename = "$package.$sdkVersion.nupkg"
    $archive = Join-Path $sdk $filename
    if (!(Test-Path -LiteralPath $archive -PathType Leaf)) {
        $archive = Join-Path $build $filename
        if (!(Test-Path -LiteralPath $archive -PathType Leaf)) {
            $uri = "https://api.nuget.org/v3-flatcontainer/$package/$sdkVersion/$filename"
            $download = "$archive.download"
            Invoke-WebRequest -Uri $uri -OutFile $download -UseBasicParsing
            if ((Get-FileHash -LiteralPath $download -Algorithm SHA256).Hash -ne $packages[$package]) {
                throw "Unexpected SHA-256 for the downloaded $filename."
            }
            Move-Item -LiteralPath $download -Destination $archive
        }
    }
    if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $packages[$package]) {
        throw "Unexpected SHA-256 for $archive."
    }
    $zip = [System.IO.Compression.ZipFile]::OpenRead($archive)
    try {
        foreach ($header in $headers) {
            $entry = $zip.GetEntry("build/native/include/$header")
            if ($entry) {
                [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $build $header), $true)
            }
        }
    } finally {
        $zip.Dispose()
    }
}

Push-Location -LiteralPath $build
try {
    & cl.exe /nologo /LD /MT /O2 /W4 /WX /std:c++17 /I. "$PSScriptRoot/setup-wizard.cpp" `
        /link /MACHINE:X64 /OUT:../cdm-setup-wizard.dll user32.lib shell32.lib advapi32.lib comctl32.lib | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'Could not build the x64 setup wizard extension.' }
} finally {
    Pop-Location
}

$license = [IO.File]::ReadAllText((Join-Path $root 'LICENSE')).Trim()
$license = $license.Replace('\', '\\').Replace('{', '\{').Replace('}', '\}')
$license = $license -replace '\r?\n\r?\n', '\par\par ' -replace '\r?\n', ' '
[IO.File]::WriteAllText((Join-Path $output 'setup-license.rtf'),
    "{\rtf1\ansi{\fonttbl{\f0 Segoe UI;}}\f0\fs20 $license}", [Text.Encoding]::ASCII)

Add-Type -AssemblyName System.Drawing
# The existing ICO embeds a full-resolution PNG for its 256-pixel entry.
# Read that frame directly because GDI cannot convert PNG-compressed ICO frames.
$icon = [IO.File]::ReadAllBytes((Join-Path $root 'resources/cdm.ico'))
$count = [BitConverter]::ToUInt16($icon, 4)
$stream = $null
for ($i = 0; $i -lt $count; $i++) {
    $entry = 6 + 16 * $i
    if ($icon[$entry] -eq 0 -and $icon[$entry + 1] -eq 0) {
        $offset = [BitConverter]::ToInt32($icon, $entry + 12)
        $length = [BitConverter]::ToInt32($icon, $entry + 8)
        $stream = [IO.MemoryStream]::new($icon, $offset, $length, $false)
        break
    }
}
if (!$stream) { throw 'The CDM installer artwork needs the 256-pixel frame in resources/cdm.ico.' }
$mark = [Drawing.Image]::FromStream($stream)
$rail = [Drawing.Bitmap]::new(312, 828)
$graphics = [Drawing.Graphics]::FromImage($rail)
$background = [Drawing.Drawing2D.LinearGradientBrush]::new(
    [Drawing.Rectangle]::new(0, 0, $rail.Width, $rail.Height),
    [Drawing.Color]::FromArgb(233, 246, 251), [Drawing.Color]::FromArgb(195, 229, 244),
    [Drawing.Drawing2D.LinearGradientMode]::Vertical)
try {
    $graphics.FillRectangle($background, 0, 0, $rail.Width, $rail.Height)
    $graphics.InterpolationMode = [Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $graphics.DrawImage($mark, 76, 226, 160, 160)
    $rail.Save((Join-Path $output 'setup-rail.png'), [Drawing.Imaging.ImageFormat]::Png)
} finally {
    $background.Dispose()
    $graphics.Dispose()
    $rail.Dispose()
    $mark.Dispose()
    $stream.Dispose()
}
