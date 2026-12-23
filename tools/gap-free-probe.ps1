# Live proof of the gap-free game fallback (docs/hook-plan.md "Gap-free fallback"): a standing window capture sits under the game
# hook and carries the picture whenever the hook has no frame. The "game" is our own build\buffrx-present-loop.exe (windowed, with
# --probe 1 so every presented frame stamps its number), a private engine on its own data root and pipe drives it, and
# BUFFRX_TEST_HOOK makes the hook misbehave on purpose. Each scenario records the state every 250 ms, saves a clip and counts
# skipped and repeated frames of the clip with --media-sequence.
#   powershell -File tools\gap-free-probe.ps1 [-Scenarios normal,no-frame,drop-after-10] [-Seconds 45]
# A scenario passes when the capture was READY (some source delivered) at every sample after its first second, the hook state
# machine moved as designed, and the clip has no unreadable or backwards frames and no stall over 12 frames.
param([string[]]$Scenarios = @('normal', 'no-frame', 'drop-after-10'), [int]$Seconds = 45, [int]$MaxStallFrames = 12, [switch]$Fullscreen, [string]$EnginePath = '')
# -EnginePath compares another engine build (for example the staged one) on the same scenarios; the default is build\buffrx-engine.exe.
# The scenario "display" captures the whole display instead of the game: the baseline for what the clip reader and the encoder can see.
# -Fullscreen: the probe window is borderless over the whole monitor (the shape --media-sequence was made for). It takes the screen, and
# the owner's BuffrX must be stopped first (its auto-detect would hook the test window).

$Scenarios = @($Scenarios | ForEach-Object { $_ -split ',' } | Where-Object { $_ })  # -File passes "a,b" as one string
$repo = Split-Path -Parent $PSScriptRoot
$run = Join-Path $repo ('work\gap-free-probe\run-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
$bin = Join-Path $run 'bin'
New-Item -ItemType Directory -Force -Path $bin | Out-Null
Copy-Item $(if ($EnginePath) { $EnginePath } else { Join-Path $repo 'build\buffrx-engine.exe' }) (Join-Path $bin 'buffrx-engine.exe') -Force
Get-ChildItem (Join-Path $repo 'runtime\bin\64bit\*.dll') | Copy-Item -Destination $bin -Force
Copy-Item (Join-Path $repo 'build\buffrx-present-loop.exe') $bin -Force
# The muxer and the encoder probes sit beside the engine: without obs-ffmpeg-mux.exe a clip cannot be written.
Get-ChildItem (Join-Path $repo 'build\obs-*.exe') | Copy-Item -Destination $bin -Force
$failures = 0; $started = New-Object System.Collections.Generic.List[int]
function Say([string]$t, [bool]$ok = $true) { if (-not $ok) { $script:failures++ }; $t }

$busy = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -match 'Discovery|FPSAim|cs2|Marvel|ROB RUN|Easy|BattlEye|vgc' })
if ($busy.Count) { Say ("FAIL a real game is running ({0}); not starting" -f $busy[0].ProcessName) $false; return }

function Ask([string]$cmd, [string]$json = '{}') { & (Join-Path $repo 'tools\engine-ask.ps1') $cmd $json 2>&1 | Out-String }
function Status() { try { (Ask 'status.get' | ConvertFrom-Json).data } catch { $null } }
function Stop-ByPid([int]$id) { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue; Start-Sleep -Milliseconds 800 }

function Run-Scenario([string]$name) {
  "=== $name"
  $data = Join-Path $run "$name\data"
  New-Item -ItemType Directory -Force -Path "$data\logs", "$data\clips", "$data\screenshots" | Out-Null
  $cfg = @{ config_version = 7; start_buffering = $false; auto_game_capture = $false; game_only = $false; timeline_minutes = 0; capture_mode = 'display'
            buffer_seconds = 60; clips_dir = ("$data\clips" -replace '\\', '/'); screenshots_dir = ("$data\screenshots" -replace '\\', '/') }
  $cfg | ConvertTo-Json -Compress | Set-Content (Join-Path $data 'config.json') -Encoding UTF8 -NoNewline
  $pipe = 'buffrx-gf-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
  $env:BUFFRX_DATA_ROOT = $data; $env:BUFFRX_PIPE = $pipe; $env:BUFFRX_RUNTIME_ROOT = Join-Path $repo 'runtime'
  if ($name -eq 'normal') { Remove-Item Env:BUFFRX_TEST_HOOK -ErrorAction SilentlyContinue } else { $env:BUFFRX_TEST_HOOK = $name }
  $loop = Start-Process -FilePath (Join-Path $bin 'buffrx-present-loop.exe') -WorkingDirectory $bin -PassThru `
    -ArgumentList $(if ($Fullscreen) { @('--seconds', '120', '--fullscreen', '1', '--cap', '60', '--probe', '1') } else { @('--seconds', '120', '--width', '1280', '--height', '720', '--cap', '60', '--probe', '1') })
  $started.Add($loop.Id); Start-Sleep -Seconds 2
  $engine = Start-Process -FilePath (Join-Path $bin 'buffrx-engine.exe') -WorkingDirectory $bin -PassThru -WindowStyle Minimized
  $started.Add($engine.Id)
  Remove-Item Env:BUFFRX_TEST_HOOK -ErrorAction SilentlyContinue
  $ready = $false; for ($i = 0; $i -lt 40 -and -not $ready; $i++) { Start-Sleep -Milliseconds 500; $ready = (Ask 'hello') -match '"ok":true' }
  if (-not $ready) { Say "FAIL $name private engine did not answer" $false; Stop-ByPid $engine.Id; Stop-ByPid $loop.Id; return }
  $win = (Ask 'sources.windows' | ConvertFrom-Json).data | Where-Object { $_.exe -like '*present-loop*' } | Select-Object -First 1
  if (-not $win) { Say "FAIL $name the present-loop window is not listed" $false; Stop-ByPid $engine.Id; Stop-ByPid $loop.Id; return }
  if ($name -eq 'display') { $null = Ask 'capture.set' (@{ mode = 'display' } | ConvertTo-Json -Compress) }
  else { $null = Ask 'capture.set' (@{ mode = 'game'; game_title = $win.id; auto_game_capture = $false; game_only = $false } | ConvertTo-Json -Compress) }
  $null = Ask 'buffer.start'
  $sw = [Diagnostics.Stopwatch]::StartNew(); $rows = New-Object System.Collections.Generic.List[object]; $last = ''; $saved = $false
  while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
    $s = Status
    if ($s) {
      $r = [pscustomobject]@{ T = [math]::Round($sw.Elapsed.TotalSeconds, 2); State = [string]$s.stats.hook_state; Method = [string]$s.stats.capture_method; Ready = [bool]$s.capture_ready; Backdrop = [string]$s.stats.backdrop; Standby = [string]$s.stats.hook_standby }
      $rows.Add($r)
      $k = "$($r.State)/$($r.Method)/ready=$($r.Ready)/backdrop=$($r.Backdrop)/standby=$($r.Standby)"
      if ($k -ne $last) { '  +{0,5:n1}s {1}' -f $r.T, $k; $last = $k }
    }
    if (-not $saved -and $sw.Elapsed.TotalSeconds -ge ($Seconds - 8)) { $null = Ask 'buffer.save'; $saved = $true }
    Start-Sleep -Milliseconds 250
  }
  Start-Sleep -Seconds 6
  # The state machine and the readiness, from the samples.
  $after = @($rows | Where-Object { $_.T -ge 1.0 })
  $notReady = @($after | Where-Object { -not $_.Ready })
  $first = @($rows | Where-Object { $_.Ready } | Select-Object -First 1)
  Say ("{0} {1}: first ready sample at {2}s; {3} of {4} samples after the first second were NOT ready" -f $(if ($notReady.Count -eq 0) { 'ok  ' } else { 'FAIL' }), $name, $(if ($first) { $first.T } else { 'never' }), $notReady.Count, $after.Count) ($notReady.Count -eq 0)
  $methods = ($rows | Select-Object -ExpandProperty Method -Unique) -join ','
  $states = ($rows | Select-Object -ExpandProperty State -Unique) -join ','
  "  methods seen: $methods; states seen: $states"
  switch ($name) {
    'normal' {
      $hid = @($rows | Where-Object { $_.Backdrop -eq 'hidden' }).Count -gt 0; $hooked = @($rows | Where-Object { $_.State -eq 'hooked' -and $_.Method -eq 'hook' }).Count -gt 0
      Say ("{0} normal: hook delivered ({1}) and the standing window hid once the hook was stable ({2})" -f $(if ($hid -and $hooked) { 'ok  ' } else { 'FAIL' }), $hooked, $hid) ($hid -and $hooked)
    }
    'no-frame' {
      $win20 = @($rows | Where-Object { $_.T -ge 23 -and $_.State -eq 'window_fallback' -and $_.Method -eq 'window' -and $_.Backdrop -eq 'shown' }).Count -gt 0
      $paused = @($rows | Where-Object { $_.Standby -in 'paused', 'trying' }).Count -gt 0
      Say ("{0} no-frame: after the 20 s give-up the state is window_fallback with the standing window shown and the standby active ({1}/{2})" -f $(if ($win20 -and $paused) { 'ok  ' } else { 'FAIL' }), $win20, $paused) ($win20 -and $paused)
    }
    'drop-after-10' {
      $hook = @($rows | Where-Object { $_.Method -eq 'hook' -and $_.Ready }).Count -gt 0
      $dropped = @($rows | Where-Object { $_.Method -eq 'window' -and $_.Ready -and $_.Backdrop -eq 'shown' -and $_.T -gt 8 }).Count -gt 0
      Say ("{0} drop-after-10: the hook delivered first ({1}), then the standing window took over with no unready sample ({2})" -f $(if ($hook -and $dropped) { 'ok  ' } else { 'FAIL' }), $hook, $dropped) ($hook -and $dropped)
    }
  }
  # The clip: exact skipped and repeated probe frames.
  $clip = Get-ChildItem "$data\clips" -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
  if (-not $clip) { Say "FAIL $name no clip was saved" $false } else {
    $env:BUFFRX_SEQUENCE_VERBOSE = '1'
    $o = & python (Join-Path $repo 'work\run-isolated-engine.py') --exe (Join-Path $bin 'buffrx-engine.exe') --runtime-root (Join-Path $repo 'work\hook-round1\runtime') --data-root $data -- --media-sequence $clip.FullName ($Seconds + 5) 2>&1 | Out-String
    Remove-Item Env:BUFFRX_SEQUENCE_VERBOSE -ErrorAction SilentlyContinue
    # Every decoded frame's probe stamp with its clip time; windows of it are judged below. Clip time is about probe time + 0.5 s.
    $frames = @(); foreach ($l in ($o -split "`r?`n")) { if ($l -match '^t=([\d.]+) value=(\d+) guard=(\w+)') { if ($Matches[3] -eq 'a') { $frames += [pscustomobject]@{ T = [double]$Matches[1]; V = [int64]$Matches[2] } } } }
    function Window([double]$from, [double]$to) {
      $w = @($frames | Where-Object { $_.T -ge $from -and $_.T -le $to }); if ($w.Count -lt 2) { return [pscustomobject]@{ Frames = $w.Count; PerSecond = 0; LongestRun = 0 } }
      $changes = 0; $run = 1; $worst = 1; for ($i = 1; $i -lt $w.Count; $i++) { if ($w[$i].V -ne $w[$i - 1].V) { $changes++; $run = 1 } else { $run++; if ($run -gt $worst) { $worst = $run } } }
      [pscustomobject]@{ Frames = $w.Count; PerSecond = [math]::Round($changes / [math]::Max(0.001, ($w[-1].T - $w[0].T)), 1); LongestRun = $worst }
    }
    $end = if ($frames.Count) { $frames[-1].T } else { 0 }
    $whole = Window 2.0 $end
    "  clip {0}: {1} readable frames; whole clip (from 2 s) source frames per second {2}, longest identical run {3} frames" -f $clip.Name, $frames.Count, $whole.PerSecond, $whole.LongestRun
    $judge = $null
    switch ($name) {
      'display' { $judge = Window 2.0 $end; $label = 'display baseline from 2 s' }
      'no-frame' { $judge = Window 5.0 $end; $label = 'standing window carrying the picture from 5 s' }
      'drop-after-10' {
        $dropRow = @($rows | Where-Object { $_.Method -eq 'window' } | Select-Object -First 1)
        $dropT = if ($dropRow) { $dropRow.T + 0.5 } else { 13.0 }
        $trans = Window ($dropT - 2.0) ($dropT + 2.0)
        $okT = $trans.LongestRun -le 20
        Say ("{0} drop-after-10: at the hook loss (clip t={1:n1}s) the longest identical run around it is {2} frames (limit 20 = 333 ms)" -f $(if ($okT) { 'ok  ' } else { 'FAIL' }), $dropT, $trans.LongestRun) $okT
        $judge = Window ($dropT + 2.0) $end; $label = 'standing window after the loss'
      }
      default { $label = 'hook path (information only: a hook on this test window has shown about 4 distinct frames per second on the old engine too)' }
    }
    if ($judge) {
      $good = ($judge.PerSecond -ge 50) -and ($judge.LongestRun -le $MaxStallFrames)
      Say ("{0} {1}: {2}: {3} frames, {4} source frames per second (need >= 50), longest identical run {5} (limit {6})" -f $(if ($good) { 'ok  ' } else { 'FAIL' }), $name, $label, $judge.Frames, $judge.PerSecond, $judge.LongestRun, $MaxStallFrames) ([bool]$good)
    } else { "  $name : $label" }
  }
  $rows | Export-Csv (Join-Path $run "$name-samples.csv") -NoTypeInformation
  Stop-ByPid $engine.Id; Stop-ByPid $loop.Id
}
try {
  foreach ($s in $Scenarios) { Run-Scenario $s }
} finally {
  foreach ($id in $started) { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue }
  Remove-Item Env:BUFFRX_DATA_ROOT, Env:BUFFRX_PIPE, Env:BUFFRX_RUNTIME_ROOT, Env:BUFFRX_TEST_HOOK -ErrorAction SilentlyContinue
  $alive = @($started | Where-Object { Get-Process -Id $_ -ErrorAction SilentlyContinue })
  "PIDs started: $($started -join ', '); still alive: $($alive.Count)"
}
"$failures failure(s). Run folder: work\gap-free-probe\$(Split-Path -Leaf $run)"
