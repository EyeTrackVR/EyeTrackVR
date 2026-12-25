# Checks the installer over a stand-in for an installed Python version, then uninstalls it. For CI: it changes this PC's
# EyeTrackVR install and sign-in entry
param([Parameter(Mandatory)][string]$Installer)
$ErrorActionPreference = 'Stop'

$app = Join-Path ${env:ProgramFiles(x86)} 'EyeTrackVR'  # a 32-bit installer, like the Python version's
$data = Join-Path $env:LOCALAPPDATA 'EyeTrackVR'
$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
if ((Test-Path $app) -or (Test-Path "$data\eyetrack_settings.json")) { throw 'EyeTrackVR is already on this PC' }

function Check([bool]$ok, [string]$what) {
    if (-not $ok) { throw "Failed: $what" }
    Write-Host "ok: $what"
}
function Invoke-Program([string]$file, [string[]]$arguments) {
    $process = Start-Process $file -ArgumentList $arguments -PassThru
    $null = $process.Handle  # or ExitCode stays empty
    if (-not $process.WaitForExit(300000)) { $process.Kill(); throw "$file did not finish" }
    Check ($process.ExitCode -eq 0) "$(Split-Path $file -Leaf) $arguments"
}

New-Item -ItemType Directory -Force "$app\_internal", "$app\assets\models", $data | Out-Null
'old' | Set-Content "$app\_internal\python314.dll", "$app\eyetrackapp.exe", "$app\assets\models\old.onnx"
'{}' | Set-Content "$app\eyetrack_settings.json", "$data\eyetrack_settings.json"
@{ applications = @(@{ binary_path_windows = "$app\eyetrackapp.exe" }) } | ConvertTo-Json -Depth 3 | Set-Content -Encoding ascii "$data\app.vrmanifest"
if (-not (Test-Path $run)) { New-Item $run -Force | Out-Null }
Set-ItemProperty $run EyeTrackVR "`"$app\eyetrackapp.exe`" --background"

# Without /RELAUNCH, or the app would stay open
Invoke-Program $Installer '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART'
Check (-not (Test-Path "$app\_internal")) 'the Python version''s libraries are gone'
Check (-not (Test-Path "$app\eyetrackapp.exe")) 'the old program is gone'
Check (-not (Test-Path "$app\assets\models\old.onnx")) 'old models are gone'
Check (Test-Path "$app\eyetrack_settings.json") 'settings in the program folder are kept'
Check (Test-Path "$data\eyetrack_settings.json") 'settings are kept'
Check ((Get-ItemPropertyValue $run EyeTrackVR) -eq "`"$app\EyeTrackVR.exe`" --background") 'the sign-in entry starts the new program'
$manifest = Get-Content -Raw "$data\app.vrmanifest" | ConvertFrom-Json
Check ($manifest.applications[0].binary_path_windows -eq "$app\EyeTrackVR.exe") 'SteamVR starts the new program'
Check (Test-Path "$app\opencv_videoio_ffmpeg*_64.dll") 'FFmpeg is there for network cameras'
# Also shows that no library is missing
Invoke-Program "$app\EyeTrackVR.exe" '--unregister-integrations'

Invoke-Program "$app\unins000.exe" '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART'
# The uninstaller goes on in a copy of itself
for ($i = 0; $i -lt 60 -and (Test-Path "$app\unins000.exe"); $i++) { Start-Sleep 1 }
Check (-not (Test-Path "$app\EyeTrackVR.exe")) 'the program is removed'
Check (Test-Path "$data\eyetrack_settings.json") 'uninstalling keeps the settings'
