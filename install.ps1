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

function Stop-Boomer {
    $procs = Get-Process -Name 'boomer' -ErrorAction SilentlyContinue
    if ($procs) {
        $procs | Stop-Process -Force
        Start-Sleep -Milliseconds 200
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

Stop-Boomer

New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
$TempExe = "$ExePath.tmp"

try {
    Write-Host "Downloading boomer.exe from $DownloadUrl..."
    Invoke-WebRequest -Uri $DownloadUrl -OutFile $TempExe -UseBasicParsing
    Move-Item -Path $TempExe -Destination $ExePath -Force
} finally {
    if (Test-Path $TempExe) {
        Remove-Item -Path $TempExe -Force -ErrorAction SilentlyContinue
    }
}

$Shell = New-Object -ComObject WScript.Shell
$Shortcut = $Shell.CreateShortcut($ShortcutPath)
$Shortcut.TargetPath = $ExePath
$Shortcut.Arguments = '--daemon'
$Shortcut.WorkingDirectory = $InstallDir
$Shortcut.Description = 'boomer screen zoom daemon'
$Shortcut.Save()

Start-Process -FilePath $ExePath -ArgumentList '--daemon'

Write-Host "Installed to: $ExePath"
Write-Host "Startup shortcut: $ShortcutPath"
Write-Host 'boomer daemon is running. Press Win+Shift+Z to zoom.'
