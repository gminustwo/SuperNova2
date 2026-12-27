# Test run: tools/run_game.ps1 <log> <seconds> [KEY=VALUE ...]
# Starts build/<program>.exe (runtime/project.h) on extracted/<LARECOMP_GAME> (smg1 by default) from the repo root with those environment variables, waits until it
# exits or <seconds> pass, then stops it. stderr goes to <log> (a path, or a name: build/<name>.log).
# Run test sessions from PowerShell: Git Bash with the MSYS2 bin directories first on PATH starts the game
# without the LARECOMP_* variables (no error, they just have no effect).
# Only processes of build/<program>.exe are waited for and stopped: the user's playtest copy (another folder) may be
# running at the same time.
# Example (intro replay, A every 300 frames, debug frame at 9000):
#   $in = (2500..5500 | ? { ($_ - 2500) % 300 -eq 0 } | % { "${_}:A:8" }) -join ","
#   tools/run_game.ps1 intro 300 "LARECOMP_INPUT=$in" LARECOMP_DEBUG_FRAME=9000 LARECOMP_WINDOW_SHOT=9005 LARECOMP_EXIT_AFTER_SHOT=1
param([string]$Log, [int]$Seconds, [Parameter(ValueFromRemainingArguments = $true)][string[]]$Vars)
$root = Split-Path $PSScriptRoot -Parent
$prog = (Select-String -Path (Join-Path $root "runtime\project.h") -Pattern '#define PROJECT_EXE "([^"]+)"').Matches[0].Groups[1].Value
$exe = if ($env:NOVA_EXE) { $env:NOVA_EXE } else { Join-Path $root "build\$prog.exe" }  # (NOVA_EXE: a copy, for long runs beside new builds)
# (the variables are the PowerShell session's: put back as they were once the run ends - left set, one run's switches
# carried into the next run started from the same session)
$saved = @{}
foreach ($k in @("PATH", "LARECOMP_NO_LAUNCHER") + ($Vars | ForEach-Object { ($_ -split '=', 2)[0] })) {
    if (-not $saved.ContainsKey($k)) { $saved[$k] = [Environment]::GetEnvironmentVariable($k) }
}
$env:PATH = "C:\msys64\ucrt64\bin;" + $env:PATH
$env:LARECOMP_NO_LAUNCHER = "1"
# (NOVA_AFFINITY=<mask>: only those logical processors, as on a smaller PC: 0xFF the first eight; the game inherits it)
if ($env:NOVA_AFFINITY) { (Get-Process -Id $PID).ProcessorAffinity = [IntPtr][Convert]::ToInt64($env:NOVA_AFFINITY, 16) }
foreach ($v in $Vars) { $k, $val = $v -split '=', 2; Set-Item -Path "env:$k" -Value $val }
if (-not [System.IO.Path]::IsPathRooted($Log) -and $Log -notmatch '[\/]') { $Log = Join-Path $root "build\$Log.log" }
Start-Process -FilePath $exe -ArgumentList "--play" `
    -WorkingDirectory $root -RedirectStandardError $Log -NoNewWindow | Out-Null
# (the game may re-execute itself for a free guest address range: wait by its path, not by the first PID)
function Get-TestGame { Get-Process ([IO.Path]::GetFileNameWithoutExtension($exe)) -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe } }
$t = 0
while ($t -lt $Seconds) {
    Start-Sleep 2; $t += 2
    if (-not (Get-TestGame)) { break }
}
Get-TestGame | Stop-Process -Force -Confirm:$false
foreach ($k in $saved.Keys) {
    if ($null -eq $saved[$k]) { Remove-Item -Path "env:$k" -ErrorAction SilentlyContinue }
    else { Set-Item -Path "env:$k" -Value $saved[$k] }
}
"ran $t s, log $Log"
