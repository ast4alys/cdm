[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Out,
    [scriptblock]$VerifySignature
)

$ErrorActionPreference = 'Stop'
$root = "$PSScriptRoot/../.."
$version = & python -B "$root/scripts/version.py" get product
if ($LASTEXITCODE -ne 0) { throw 'Could not resolve the release version.' }
$numericVersion = & python -B "$root/scripts/version.py" windows-msi
if ($LASTEXITCODE -ne 0) { throw 'Could not resolve the MSI version.' }
$baseName = "cdm-$version-windows-x86_64"
$setup = Get-Item -LiteralPath (Join-Path $Out "$baseName-setup.exe")
$internal = Join-Path $Out "internal/$baseName"
$inspect = Join-Path $internal "inspect-$([guid]::NewGuid())"
$wix = (Get-Command wix).Source
& $wix burn extract $setup.FullName -out "$inspect/payload" -outba "$inspect/ba" | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Could not extract setup.' }

[xml]$manifest = Get-Content -LiteralPath "$inspect/ba/manifest.xml" -Raw
$ns = [Xml.XmlNamespaceManager]::new($manifest.NameTable)
$ns.AddNamespace('b', 'http://wixtoolset.org/schemas/v4/2008/Burn')
$bundle = $manifest.DocumentElement
$chain = $bundle.SelectNodes('b:Chain/*', $ns)
$payloads = $bundle.SelectNodes('b:Payload', $ns)
$containers = $bundle.SelectNodes('b:Container', $ns)
$downloads = $bundle.SelectNodes('.//@DownloadUrl', $ns)
$registration = $bundle.SelectSingleNode('b:Registration', $ns)
$arp = $registration.SelectSingleNode('b:Arp', $ns)
$files = @(Get-ChildItem -LiteralPath "$inspect/payload" -Recurse -File)
if ($bundle.GetAttribute('Win64') -ne 'yes' -or $downloads.Count -ne 0 -or
    $registration.GetAttribute('Version') -ne $numericVersion -or
    $registration.GetAttribute('PerMachine') -ne 'no' -or
    $arp.GetAttribute('DisplayName') -cne 'cdm' -or
    $arp.GetAttribute('DisableModify') -ne 'yes' -or
    $arp.GetAttribute('DisableRemove') -ne 'yes' -or
    $chain.Count -ne 1 -or $chain[0].LocalName -ne 'MsiPackage' -or
    $chain[0].GetAttribute('Version') -ne $numericVersion -or
    $chain[0].GetAttribute('PerMachine') -ne 'no' -or
    $containers.Count -ne 1 -or $containers[0].GetAttribute('Attached') -ne 'yes' -or
    $payloads.Count -ne 1 -or $payloads[0].GetAttribute('Packaging') -ne 'embedded' -or
    $payloads[0].GetAttribute('Container') -ne $containers[0].GetAttribute('Id') -or
    $chain[0].SelectNodes('b:PayloadRef', $ns).Count -ne 1 -or
    $chain[0].SelectSingleNode('b:PayloadRef', $ns).GetAttribute('Id') -ne $payloads[0].GetAttribute('Id') -or
    $files.Count -ne 1 -or $files[0].Name -ne "$baseName.msi") {
    throw 'Expected one embedded x64 per-user MSI and no remote payloads.'
}
$msiPath = $files[0].FullName
if ((Get-FileHash -LiteralPath $msiPath).Hash -ne (Get-FileHash -LiteralPath "$internal/$baseName.msi").Hash) {
    throw 'The embedded MSI differs from the package build output.'
}

# Query MSI tables in read-only mode. A # prefix denotes an internal cabinet.
$installer = New-Object -ComObject WindowsInstaller.Installer
$db = $installer.GetType().InvokeMember('OpenDatabase', 'InvokeMethod', $null, $installer, @($msiPath, 0))
function Read-Column([string]$Sql) {
    $view = $db.GetType().InvokeMember('OpenView', 'InvokeMethod', $null, $db, @($Sql))
    $null = $view.GetType().InvokeMember('Execute', 'InvokeMethod', $null, $view, $null)
    while ($record = $view.GetType().InvokeMember('Fetch', 'InvokeMethod', $null, $view, $null)) {
        $record.GetType().InvokeMember('StringData', 'GetProperty', $null, $record, @(1))
    }
    $null = $view.GetType().InvokeMember('Close', 'InvokeMethod', $null, $view, $null)
}
$media = @(Read-Column 'SELECT `Cabinet` FROM `Media`')
$preflight = Read-Column 'SELECT `Condition` FROM `InstallExecuteSequence` WHERE `Action` = ''CdmQuiesce'''
if ($preflight -cne 'NOT UPGRADINGPRODUCTCODE') {
    throw 'Setup must check for a running cdm even when the previous install is unregistered.'
}
$streams = @(Read-Column 'SELECT `Name` FROM `_Streams`')
if ($media.Count -ne 1 -or $media[0] -notmatch '^#.+$' -or $media[0].Substring(1) -cnotin $streams) {
    throw 'Expected one internal cabinet in the MSI.'
}

$shortcuts = @(Read-Column 'SELECT `Directory_` FROM `Shortcut`')
$targets = @(Read-Column 'SELECT `Target` FROM `Shortcut`')
if ($shortcuts.Count -ne 3 -or 'CdmStartMenuFolder' -cnotin $shortcuts -or
    'DesktopFolder' -cnotin $shortcuts -or 'StartupFolder' -cnotin $shortcuts -or
    @($targets | Where-Object { $_ -cne '[CdmInstallFolder]cdm-gui.exe' }).Count -ne 0) {
    throw 'Expected Start Menu, desktop, and sign-in shortcuts to the CDM GUI.'
}

$bundleId = $chain[0].SelectSingleNode('b:MsiProperty[@Id="CDM_BUNDLE_ID"]', $ns)
$bundleFile = $chain[0].SelectSingleNode('b:MsiProperty[@Id="CDM_BUNDLE_FILE"]', $ns)
if (!$bundleId -or $bundleId.GetAttribute('Value') -cne '[WixBundleProviderKey]' -or
    $registration.GetAttribute('ProviderKey') -ne $registration.GetAttribute('Id') -or !$bundleFile -or
    $bundleFile.GetAttribute('Value') -cne $registration.GetAttribute('ExecutableName')) {
    throw 'Expected the MSI to receive the cached setup executable name and bundle ID.'
}

$uninstallKey = 'Software\Microsoft\Windows\CurrentVersion\Uninstall\org.cdm'
$uninstallValues = @{
    DisplayName = 'cdm'
    DisplayVersion = $version
    Publisher = '[Manufacturer]'
    DisplayIcon = '[CdmInstallFolder]cdm-gui.exe'
    UninstallString = '"[LocalAppDataFolder]Package Cache\[CDM_BUNDLE_ID]\[CDM_BUNDLE_FILE]" /burn.clean.room /uninstall'
}
$estimate = @(Read-Column ('SELECT `Value` FROM `Registry` WHERE `Root` = 1 AND `Key` = ''{0}'' AND `Name` = ''EstimatedSize''' -f $uninstallKey))
if ($estimate.Count -ne 1 -or $estimate[0] -notmatch '^#[1-9][0-9]*$') {
    throw 'Expected a positive installed size in KiB in the public uninstall registration.'
}
foreach ($name in $uninstallValues.Keys) {
    $values = @(Read-Column ('SELECT `Value` FROM `Registry` WHERE `Root` = 1 AND `Key` = ''{0}'' AND `Name` = ''{1}''' -f $uninstallKey, $name))
    if ($values.Count -ne 1 -or $values[0] -cne $uninstallValues[$name]) {
        throw "Expected the per-user cdm uninstall registration to contain $name."
    }
}

$desktopIcon = @(Read-Column 'SELECT `Icon_` FROM `Shortcut` WHERE `Shortcut` = ''DesktopCdm''')
$icons = @(Read-Column 'SELECT `Name` FROM `Icon`')
if ($desktopIcon.Count -ne 1 -or $desktopIcon[0] -cne 'cdm.ico' -or 'cdm.ico' -cnotin $icons) {
    throw 'Expected the desktop shortcut to use the bundled cdm icon.'
}

$pathName = @(Read-Column 'SELECT `Name` FROM `Environment` WHERE `Environment` = ''CdmUserPath''')
$pathValue = @(Read-Column 'SELECT `Value` FROM `Environment` WHERE `Environment` = ''CdmUserPath''')
$pathCondition = @(Read-Column 'SELECT `Condition` FROM `Component` WHERE `Component` = ''UserPath''')
if ($pathName.Count -ne 1 -or $pathName[0] -cne '=-PATH' -or
    $pathValue.Count -ne 1 -or $pathValue[0] -cne '[~];[CdmInstallFolder]' -or
    $pathCondition.Count -ne 1 -or $pathCondition[0] -cne 'CDM_ADD_TO_PATH = "1"') {
    throw 'Expected an opt-in per-user append and uninstall removal for the cdm PATH entry.'
}

$registryKeys = @(Read-Column 'SELECT `Key` FROM `Registry`')
foreach ($browser in @('Google\Chrome', 'Microsoft\Edge', 'Mozilla')) {
    if ("Software\$browser\NativeMessagingHosts\org.cdm.browser.windows" -cnotin $registryKeys) {
        throw "The MSI is missing the native messaging registration for $browser."
    }
}

[xml]$theme = Get-Content -LiteralPath "$inspect/ba/thm.xml" -Raw
$productVersion = $bundle.SelectSingleNode("b:Variable[@Id='CdmProductVersion']", $ns)
$welcomeVersion = $theme.SelectSingleNode("//*[local-name()='Page' and @Name='Install']/*[local-name()='Label' and normalize-space(.)='Version [CdmProductVersion]']")
if (!$productVersion -or $productVersion.GetAttribute('Value') -cne $version -or !$welcomeVersion) {
    throw "Expected the wizard to display the release version $version."
}
foreach ($control in @{
    Install = @('CdmReviewTitle', 'InstallButton')
    License = @('EulaRichedit', 'CdmLicenseAccepted')
    Destination = @('CdmInstallDir', 'CdmSpace')
    Tasks = @('CdmDesktopShortcut', 'CdmStartMenuShortcut', 'CdmStartOnLogin', 'CdmAddToPath')
    Modify = @('CdmRemoveData', 'UninstallButton')
    Progress = @('OverallCalculatedProgressbar')
    Success = @('CdmLaunch', 'CdmBrowserSetup', 'CdmFinishInstall')
}.GetEnumerator()) {
    foreach ($name in $control.Value) {
        if (!$theme.SelectSingleNode("//*[local-name()='Page' and @Name='$($control.Key)']//*[@Name='$name']")) {
            throw "Missing wizard control $($control.Key)/$name."
        }
    }
}
foreach ($asset in @('setup-rail.png', 'license.rtf', 'cdm-setup-wizard.dll')) {
    if (!(Test-Path -LiteralPath "$inspect/ba/$asset" -PathType Leaf)) {
        throw "The bootstrapper container is missing $asset."
    }
}
$tasksPage = $theme.SelectSingleNode("//*[local-name()='Page' and @Name='Tasks']")
if (!$tasksPage.SelectSingleNode("./*[local-name()='Label' and @Name='CdmStartMenuFolder']") -or
    $tasksPage.SelectSingleNode("./*[local-name()='Editbox']")) {
    throw 'The Start Menu folder must be displayed as a fixed label.'
}
foreach ($setting in @{
    CDM_INSTALL_DIR = '[CdmInstallDir]'
    CDM_DESKTOP_SHORTCUT = '[CdmDesktopShortcut]'
    CDM_START_MENU_SHORTCUT = '[CdmStartMenuShortcut]'
    CDM_START_MENU_FOLDER = '[CdmStartMenuFolder]'
    CDM_START_ON_LOGIN = '[CdmStartOnLogin]'
    CDM_ADD_TO_PATH = '[CdmAddToPath]'
    CDM_REMOVE_USER_DATA = '[CdmRemoveData]'
}.GetEnumerator()) {
    $binding = $chain[0].SelectSingleNode("b:MsiProperty[@Id='$($setting.Key)']", $ns)
    if (!$binding -or $binding.GetAttribute('Value') -cne $setting.Value) {
        throw "Expected the MSI property $($setting.Key) to be bound to $($setting.Value)."
    }
}
foreach ($setting in @{CdmRemoveData = '0'; CdmLaunch = '1'; CdmStartOnLogin = '0'}.GetEnumerator()) {
    $variable = $bundle.SelectSingleNode("b:Variable[@Id='$($setting.Key)']", $ns)
    if (!$variable -or $variable.GetAttribute('Value') -cne $setting.Value) {
        throw "Unexpected default for $($setting.Key)."
    }
}

if ($VerifySignature) {
    $engine = Join-Path $inspect 'burn-engine.exe'
    & $wix burn detach $setup.FullName -engine $engine | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'Could not verify the attached Burn engine.' }
    & $VerifySignature $engine
    & $VerifySignature $msiPath
    & $VerifySignature (Join-Path $inspect 'ba/cdm-setup-wizard.dll')
    & $VerifySignature $setup.FullName
}
Write-Host "Validated $($setup.Name): one embedded MSI with an internal cabinet."
