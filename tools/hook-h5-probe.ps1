# H5 (docs/hook-plan.md): a game must not be left frozen when BuffrX releases the hook, and an exclusive-fullscreen game must
# hook as OBS hooks it. The "game" is our own build\buffrx-present-loop.exe, never a real game. Every engine runs on its own
# data root and pipe, auto game capture off except in scenario B, and every process is stopped by the PID recorded here.
#   powershell -File tools\hook-h5-probe.ps1 [-Scenarios A,B]
#   A: hook the window, swap the capture away (source released), hook again, force-kill the engine; look for stalls.
#   B: real D3D11 exclusive fullscreen (takes the screen for ~45 s) with game detection on; the hook must deliver.
# A stall is one frame that took more than 250 ms (the test tool prints it with a tick); 1000 ms or more is a freeze.
param([string[]]$Scenarios = @('A', 'B'), [int]$FreezeMs = 1000)

$repo = Split-Path -Parent $PSScriptRoot
$run = Join-Path $repo ('work\hook-h5\run-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
$bin = Join-Path $run 'bin'
New-Item -ItemType Directory -Force -Path $bin | Out-Null
$failures = 0
function Say([string]$t, [bool]$ok = $true) { if (-not $ok) { $script:failures++ }; $t }
$started = New-Object System.Collections.Generic.List[int]

Copy-Item (Join-Path $repo 'build\buffrx-engine.exe') $bin -Force
Get-ChildItem (Join-Path $repo 'runtime\bin\64bit\*.dll') | Copy-Item -Destination $bin -Force
Copy-Item (Join-Path $repo 'build\buffrx-present-loop.exe') $bin -Force

function Start-PrivateEngine([string]$name, [bool]$auto) {
  $data = Join-Path $run "$name\data"
  New-Item -ItemType Directory -Force -Path "$data\logs", "$data\clips", "$data\screenshots" | Out-Null
  $cfg = @{ config_version = 7; start_buffering = $false; auto_game_capture = $auto; game_only = $false; timeline_minutes = 0
            capture_mode = 'display'; clips_dir = ("$data\clips" -replace '\\', '/'); screenshots_dir = ("$data\screenshots" -replace '\\', '/') }
  $cfg | ConvertTo-Json -Compress | Set-Content (Join-Path $data 'config.json') -Encoding UTF8 -NoNewline
  $pipe = 'buffrx-h5-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
  $env:BUFFRX_DATA_ROOT = $data; $env:BUFFRX_PIPE = $pipe; $env:BUFFRX_RUNTIME_ROOT = Join-Path $repo 'runtime'
  $p = Start-Process -FilePath (Join-Path $bin 'buffrx-engine.exe') -WorkingDirectory $bin -PassThru
  $started.Add($p.Id)
  $ok = $false
  for ($i = 0; $i -lt 40 -and -not $ok; $i++) { Start-Sleep -Milliseconds 500; $r = Ask 'hello'; $ok = $r -match '"ok":true' }
  [pscustomobject]@{ Proc = $p; Data = $data; Pipe = $pipe; Ready = $ok }
}
function Ask([string]$cmd, [string]$json = '{}') { & (Join-Path $repo 'tools\engine-ask.ps1') $cmd $json 2>&1 | Out-String }
function Stop-ByPid([int]$id) { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue; Start-Sleep -Milliseconds 800 }
function Status() { try { (Ask 'status.get' | ConvertFrom-Json).data } catch { $null } }
function Wait-State([string]$state, [int]$seconds) {
  for ($i = 0; $i -lt $seconds * 2; $i++) { $s = Status; if ($s -and $s.stats.hook_state -eq $state) { return $s }; Start-Sleep -Milliseconds 500 }
  return Status
}
function Start-Loop([string]$name, [string[]]$loopArgs) {
  $out = Join-Path $run "$name-loop.txt"
  $p = Start-Process -FilePath (Join-Path $bin 'buffrx-present-loop.exe') -WorkingDirectory $bin -ArgumentList $loopArgs -PassThru -RedirectStandardOutput $out
  $started.Add($p.Id)
  [pscustomobject]@{ Proc = $p; Out = $out }
}
function Stalls([string]$file) {
  if (-not (Test-Path $file)) { return @() }
  @(Select-String -Path $file -Pattern 'PRESENT_LOOP_STALL at=([\d.]+) ms=(\d+) tick=(\d+)' | ForEach-Object {
      [pscustomobject]@{ At = [double]$_.Matches[0].Groups[1].Value; Ms = [int]$_.Matches[0].Groups[2].Value; Tick = [int64]$_.Matches[0].Groups[3].Value } })
}

try {
  if ($Scenarios -contains 'A') {
    'SCENARIO A: release and kill while hooked (windowed present-loop)'
    $loop = Start-Loop 'A' @('--seconds', '90', '--width', '1280', '--height', '720', '--cap', '60', '--motion', '1', '--settle', '3')
    Start-Sleep -Seconds 2
    $e = Start-PrivateEngine 'A' $false
    if (-not $e.Ready) { Say 'FAIL A private engine did not answer' $false } else {
      $win = (Ask 'sources.windows' | ConvertFrom-Json).data | Where-Object { $_.exe -like '*present-loop*' } | Select-Object -First 1
      if (-not $win) { Say 'FAIL A the present-loop window is not listed' $false } else {
        $set = @{ mode = 'game'; game_title = $win.id; auto_game_capture = $false; game_only = $false } | ConvertTo-Json -Compress
        $null = Ask 'capture.set' $set
        $s = Wait-State 'hooked' 30
        Say ("INFO A hook_state={0} method={1}" -f $s.stats.hook_state, $s.stats.capture_method) ($s.stats.hook_state -eq 'hooked')
        $t1 = [Environment]::TickCount64
        $null = Ask 'capture.set' (@{ mode = 'display' } | ConvertTo-Json -Compress)
        Start-Sleep -Seconds 8
        Say ("INFO A source swapped away at tick {0}; loop alive={1} responding={2}" -f $t1, (-not $loop.Proc.HasExited), $loop.Proc.Responding)
        $null = Ask 'capture.set' $set
        $s = Wait-State 'hooked' 30
        Say ("INFO A hooked again: hook_state={0}" -f $s.stats.hook_state) ($s.stats.hook_state -eq 'hooked')
        Start-Sleep -Seconds 3
        $t2 = [Environment]::TickCount64
        Stop-ByPid $e.Proc.Id   # abrupt: no source release, no shutdown
        Start-Sleep -Seconds 10
        Say ("INFO A engine force-killed at tick {0}; loop alive={1} responding={2}" -f $t2, (-not $loop.Proc.HasExited), $loop.Proc.Responding) (-not $loop.Proc.HasExited -and $loop.Proc.Responding)
        $st = Stalls $loop.Out
        foreach ($x in $st) { "INFO A stall {0} ms at loop t={1}s (tick {2}; {3} ms after swap, {4} ms after kill)" -f $x.Ms, $x.At, $x.Tick, ($x.Tick - $t1), ($x.Tick - $t2) }
        $near = @($st | Where-Object { $_.Ms -ge $FreezeMs -and (([math]::Abs($_.Tick - $t1) -lt 12000) -or ([math]::Abs($_.Tick - $t2) -lt 15000)) })
        Say ("{0} A no freeze of {1} ms or more near the release or the kill ({2} stall(s) of any size seen)" -f $(if ($near.Count -eq 0) { 'ok  ' } else { 'FAIL' }), $FreezeMs, $st.Count) ($near.Count -eq 0)
      }
    }
    Stop-ByPid $e.Proc.Id
    Stop-ByPid $loop.Proc.Id
  }

  if ($Scenarios -contains 'C') {
    'SCENARIO C: time to the first hooked frame, then a re-hook right after a release and one after a long pause'
    $loop = Start-Loop 'C' @('--seconds', '150', '--width', '1280', '--height', '720', '--cap', '60', '--motion', '1', '--settle', '3')
    Start-Sleep -Seconds 2
    $e = Start-PrivateEngine 'C' $false
    if ($e.Ready) {
      $win = (Ask 'sources.windows' | ConvertFrom-Json).data | Where-Object { $_.exe -like '*present-loop*' } | Select-Object -First 1
      $set = @{ mode = 'game'; game_title = $win.id; auto_game_capture = $false; game_only = $false } | ConvertTo-Json -Compress
      $hookOnce = {
        param([string]$label)
        $sw = [Diagnostics.Stopwatch]::StartNew(); $null = Ask 'capture.set' $set
        $last = ''; $first = $null
        while ($sw.Elapsed.TotalSeconds -lt 40) {
          $s = Status; if ($s) { $st = [string]$s.stats.hook_state; if ($st -ne $last) { "INFO C $label +{0:n1}s hook_state={1} method={2}" -f $sw.Elapsed.TotalSeconds, $st, $s.stats.capture_method; $last = $st }; if ($st -eq 'hooked') { $first = $sw.Elapsed.TotalSeconds; break } }
          Start-Sleep -Milliseconds 250
        }
        if ($null -ne $first) { "INFO C $label first hooked frame after {0:n1} s" -f $first } else { Say "FAIL C $label never reached hooked in 40 s (last $last)" $false }
      }
      & $hookOnce 'first hook'
      $null = Ask 'capture.set' (@{ mode = 'display' } | ConvertTo-Json -Compress); Start-Sleep -Seconds 3
      & $hookOnce 're-hook after 3 s'
      $null = Ask 'capture.set' (@{ mode = 'display' } | ConvertTo-Json -Compress); Start-Sleep -Seconds 25
      & $hookOnce 're-hook after 25 s'
      Say ("INFO C loop alive={0} responding={1} stalls={2}" -f (-not $loop.Proc.HasExited), $loop.Proc.Responding, (Stalls $loop.Out).Count)
      Get-Content (Join-Path $e.Data 'logs\engine.log') | Select-String -Pattern 're-armed|no frame|blocked|capturing the game' | ForEach-Object { 'LOG ' + $_.Line.Substring(0, [Math]::Min(170, $_.Line.Length)) }
    } else { Say 'FAIL C private engine did not answer' $false }
    if ($e) { Stop-ByPid $e.Proc.Id }
    Stop-ByPid $loop.Proc.Id
  }

  if ($Scenarios -contains 'B') {
    'SCENARIO B: exclusive fullscreen, detection on (screen is taken for ~45 s)'
    $busy = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -match 'Marvel-Win64|RobRun|Rob Run|PreyGame|AmongUs|cs2|csgo|Finals' })
    if ($busy.Count) { Say ("FAIL B a real game is running ({0}); not starting a detecting engine" -f $busy[0].ProcessName) $false } else {
      $e = Start-PrivateEngine 'B' $true
      if (-not $e.Ready) { Say 'FAIL B private engine did not answer' $false } else {
        $loop = Start-Loop 'B' @('--seconds', '45', '--width', '1920', '--height', '1080', '--exclusive', '1', '--cap', '60', '--motion', '1', '--settle', '3')
        $deadline = (Get-Date).AddSeconds(40); $seen = $null; $samples = @()
        while ((Get-Date) -lt $deadline -and -not $loop.Proc.HasExited) {
          Start-Sleep -Seconds 2
          $s = Status
          if ($s) { $samples += ("t+{0}s hook_state={1} method={2} capture_fps={3} exclusive={4} mode={5}" -f [int]((Get-Date) - $deadline.AddSeconds(-40)).TotalSeconds, $s.stats.hook_state, $s.stats.capture_method, $s.stats.capture_fps, $s.game.hook_miss.exclusive, $s.capture.mode); if ($s.stats.hook_state -eq 'hooked') { $seen = $s } }
        }
        $samples | Select-Object -First 25 | ForEach-Object { 'INFO B ' + $_ }
        $loop.Proc.WaitForExit(15000) | Out-Null
        $summary = (Select-String -Path $loop.Out -Pattern 'PRESENT_LOOP (seconds|_EXCLUSIVE|_FAIL|_PRESENT_FAIL)' | ForEach-Object { $_.Line }) -join ' | '
        "INFO B loop: $summary"
        Say ("{0} B the exclusive-fullscreen window was hooked (hook_state hooked at least once)" -f $(if ($seen) { 'ok  ' } else { 'FAIL' })) ([bool]$seen)
        $st = Stalls $loop.Out; "INFO B stalls: " + $st.Count + $(if ($st.Count) { ' worst ' + ($st | Measure-Object Ms -Maximum).Maximum + ' ms' } else { '' })
      }
      Stop-ByPid $e.Proc.Id
      if ($loop) { Stop-ByPid $loop.Proc.Id }
    }
  }
} finally {
  foreach ($id in $started) { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue }
  Remove-Item Env:BUFFRX_DATA_ROOT, Env:BUFFRX_PIPE, Env:BUFFRX_RUNTIME_ROOT -ErrorAction SilentlyContinue
  $alive = @($started | Where-Object { Get-Process -Id $_ -ErrorAction SilentlyContinue })
  "PIDs started: $($started -join ', '); still alive: $($alive.Count)"
}
"$failures failure(s). Run folder: work\hook-h5\$(Split-Path -Leaf $run)"
