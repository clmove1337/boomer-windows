param(
    [switch]$Uninstall
)

$ErrorActionPreference = 'Stop'

$Repo = 'clmove1337/boomer-windows'
$DownloadUrl = "https://github.com/$Repo/releases/latest/download/boomer.exe"
$InstallDir = Join-Path $env:LOCALAPPDATA 'Programs\boomer'
$ExePath = Join-Path $InstallDir 'boomer.exe'
$StartupDir = [Environment]::GetFolderPath('Startup')
$ShortcutPath = Join-Path $StartupDir 'boomer.lnk'
$SettingsPath = 'HKCU:\Software\Boomer'

function Stop-Boomer {
    foreach ($process in (Get-Process -Name 'boomer' -ErrorAction SilentlyContinue)) {
        if ($process.Path -ine $ExePath) { continue }
        Stop-Process -InputObject $process -Force
        if (!$process.WaitForExit(5000)) { throw "Boomer did not exit: $ExePath" }
    }
}

if ($Uninstall) {
    Stop-Boomer
    if (Test-Path $ShortcutPath) {
        Remove-Item -Path $ShortcutPath -Force
        Write-Host "Removed startup shortcut: $ShortcutPath"
    }
    if (Test-Path $InstallDir) {
        Remove-Item -Path $InstallDir -Recurse -Force
        Write-Host "Removed install directory: $InstallDir"
    }
    Write-Host 'boomer has been uninstalled.'
    return
}

[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
$TempExe = "$ExePath.$([Guid]::NewGuid().ToString('N')).tmp"
$InstallLock = $null

try {
    Write-Host "Downloading boomer.exe from $DownloadUrl..."
    Invoke-WebRequest -Uri $DownloadUrl -OutFile $TempExe -UseBasicParsing
    $InstallLock = [IO.FileStream]::new("$ExePath.update.lock", [IO.FileMode]::OpenOrCreate,
        [IO.FileAccess]::Write, [IO.FileShare]::None, 4096, [IO.FileOptions]::DeleteOnClose)

    $SavedStartup = $null
    $SavedHotkey = $null
    $Settings = Get-Item -LiteralPath $SettingsPath -ErrorAction SilentlyContinue
    if ($Settings) {
        try {
            $SavedStartup = $Settings.GetValue('StartupEnabled')
            $SavedHotkey = $Settings.GetValue('Hotkey')
        } finally {
            $Settings.Close()
        }
    }
    $HadShortcut = Test-Path -LiteralPath $ShortcutPath -PathType Leaf
    $HadInstall = Test-Path -LiteralPath $ExePath -PathType Leaf
    $EnableStartup = if ($null -ne $SavedStartup) {
        [bool]$SavedStartup
    } else {
        $HadShortcut -or !$HadInstall
    }

    $Shell = New-Object -ComObject WScript.Shell
    $Shortcut = $Shell.CreateShortcut($ShortcutPath)
    Stop-Boomer
    Move-Item -LiteralPath $TempExe -Destination $ExePath -Force
    if (!(Test-Path -LiteralPath $SettingsPath)) { New-Item -Path $SettingsPath -Force | Out-Null }

    # Older Boomer versions could save a custom hotkey in the shortcut.
    if (!$SavedHotkey -and $HadShortcut -and
        $Shortcut.Arguments -match '--hotkey=(?<Hotkey>[a-zA-Z0-9+]{1,63})(?:\s|$)') {
        New-ItemProperty -LiteralPath $SettingsPath -Name Hotkey -Value $Matches.Hotkey -PropertyType String -Force |
            Out-Null
    }
    if ($EnableStartup) {
        $Shortcut.TargetPath = $ExePath
        $Shortcut.Arguments = '--daemon'
        $Shortcut.WorkingDirectory = $InstallDir
        $Shortcut.Description = 'boomer screen zoom daemon'
        $Shortcut.Save()
    } elseif ($HadShortcut) {
        Remove-Item -LiteralPath $ShortcutPath -Force
    }
    New-ItemProperty -LiteralPath $SettingsPath -Name StartupEnabled -Value ([int]$EnableStartup) -PropertyType DWord -Force |
        Out-Null

    Start-Process -FilePath $ExePath -ArgumentList '--daemon'
} finally {
    if ($InstallLock) { $InstallLock.Dispose() }
    if (Test-Path -LiteralPath $TempExe) {
        Remove-Item -LiteralPath $TempExe -Force -ErrorAction SilentlyContinue
    }
}

Write-Host "Installed to: $ExePath"
if ($EnableStartup) { Write-Host "Startup shortcut: $ShortcutPath" }
Write-Host 'Boomer was started. The tray icon shows the zoom shortcut.'
