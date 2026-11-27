# Identify which Super I/O tachometer channel is which physical fan.
# Starts the current LoadGraphGUI and streams the "Super I/O fanN: X -> Y"
# transition lines from loadgraph.log with a wall-clock stamp, so each
# connector can be touched or unplugged in turn and the reacting channel read
# off the console. Then pin the wanted channel with "superio_fan_channel" in
# loadgraph.cfg (0 = automatic).
#
# Usage (PowerShell):  powershell -ExecutionPolicy Bypass -File tools\identify_fans.ps1 [seconds]
# Suggested sequence during the run:
#   1. note the channel table printed right after start
#   2. unplug the radiator fan (4-pin) for ~10 s, plug back
#   3. unplug the pump (3-pin) for ~10 s, plug back
#   4. load the CPU (any stress) to watch the fan curve move
param([int]$Seconds = 180)
$ErrorActionPreference = 'Continue'

$repo = Split-Path -Parent $PSScriptRoot
$exe  = Join-Path $repo 'build\bin\Release\LoadGraphGUI.exe'
if (-not (Test-Path $exe)) {
    Write-Output "LoadGraphGUI.exe not found at $exe - build the Release config first."
    exit 1
}

$log = Join-Path $env:USERPROFILE '.config\loadgraph\loadgraph.log'
if (-not (Test-Path $log)) {
    Write-Output "Log file not found: $log"
    exit 1
}

Get-Process LoadGraphGUI, LoadGraphTTY -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 1

# The tail runs as a job because Get-Content -Wait blocks; the main loop adds
# arrival timestamps (the file itself has none) and enforces the deadline.
# Started before the GUI so the channel table logged on the first poll cannot
# be missed (Get-Content -Wait survives the truncation Logger::Init performs).
$job = Start-Job -ArgumentList $log {
    param($logPath)
    Get-Content -LiteralPath $logPath -Wait -Tail 0 |
        Where-Object { $_ -match 'Super I/O fan' }
}

$p = Start-Process -FilePath $exe -WorkingDirectory (Split-Path $exe) -PassThru
Write-Output "GUI started (PID $($p.Id)). Streaming Super I/O transitions for $Seconds s."
Write-Output "Unplug/touch one connector at a time and watch which fanN reacts."
Write-Output ''

$deadline = (Get-Date).AddSeconds($Seconds)
try {
    while ((Get-Date) -lt $deadline) {
        Receive-Job $job | ForEach-Object {
            Write-Output ("{0}  {1}" -f (Get-Date -Format 'HH:mm:ss'), $_)
        }
        Start-Sleep -Milliseconds 500
    }
}
finally {
    Receive-Job $job | ForEach-Object {
        Write-Output ("{0}  {1}" -f (Get-Date -Format 'HH:mm:ss'), $_)
    }
    Remove-Job $job -Force
    if (-not $p.HasExited) { taskkill /PID $p.Id | Out-Null }
}

Write-Output ''
Write-Output 'Done. Set "superio_fan_channel": N (1..7) in loadgraph.cfg to pin the CPU fan row.'
