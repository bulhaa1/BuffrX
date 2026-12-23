# Read-only watcher for a real-game session on the owner's running engine: polls `status.get` over the engine's own pipe,
# prints a line only when something changes (hook state, capture method, target, size, exclusive flag, buffer state), a
# heartbeat every 30 s, hook-related engine.log lines as they appear, and the moment the engine or the game goes away.
# It opens no handle on the game: the game's presence is read from `tasklist`, and the engine is only asked questions.
#   powershell -File tools\hook-live-monitor.ps1 [-Game cs2.exe] [-Minutes 20] [-Pipe buffrx]
param([string]$Game = 'cs2.exe', [int]$Minutes = 20, [string]$Pipe = 'buffrx', [int]$EveryMs = 2000)

$repo = Split-Path -Parent $PSScriptRoot
$out = Join-Path $repo ('work\hook-live\session-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '.txt')
New-Item -ItemType Directory -Force -Path (Split-Path $out) | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()
function Log([string]$t) { $l = ('[{0}] {1}' -f (Get-Date -Format 'HH:mm:ss'), $t); Add-Content -Path $out -Value $l; $l }

function Ask([string]$cmd) {
  $c = New-Object System.IO.Pipes.NamedPipeClientStream('.', $Pipe, [System.IO.Pipes.PipeDirection]::InOut)
  try {
    $c.Connect(1500)
    $body = [Text.Encoding]::UTF8.GetBytes('{"id":1,"cmd":"' + $cmd + '","args":{}}')
    $c.Write([BitConverter]::GetBytes([uint32]$body.Length), 0, 4); $c.Write($body, 0, $body.Length); $c.Flush()
    $head = New-Object byte[] 4; $n = 0
    while ($n -lt 4) { $r = $c.Read($head, $n, 4 - $n); if ($r -le 0) { return $null }; $n += $r }
    $len = [BitConverter]::ToUInt32($head, 0); $buf = New-Object byte[] $len; $n = 0
    while ($n -lt $len) { $r = $c.Read($buf, $n, $len - $n); if ($r -le 0) { return $null }; $n += $r }
    return [Text.Encoding]::UTF8.GetString($buf)
  } catch { return $null } finally { $c.Dispose() }
}
function GameUp() { (tasklist /FI "IMAGENAME eq $Game" /NH 2>$null | Out-String) -match [regex]::Escape($Game) }

$logFile = Join-Path $env:LOCALAPPDATA 'BuffrX\logs\engine.log'
$logPos = if (Test-Path $logFile) { (Get-Item $logFile).Length } else { 0 }
$last = ''; $gameWas = $false; $engineWas = $true; $beat = 0; $polls = 0; $fails = 0
Log "monitor start: game=$Game pipe=$Pipe every=${EveryMs}ms for $Minutes min (read-only)"
while ($sw.Elapsed.TotalMinutes -lt $Minutes) {
  $g = GameUp
  if ($g -ne $gameWas) { Log ("GAME {0}" -f $(if ($g) { "$Game appeared" } else { "$Game is gone" })); $gameWas = $g }
  $raw = Ask 'status.get'; $polls++
  if ($null -eq $raw) {
    $fails++; if ($engineWas) { Log 'ENGINE not answering on its pipe (crashed, closed or busy)'; $engineWas = $false }
  } else {
    if (-not $engineWas) { Log 'ENGINE answers again'; $engineWas = $true }
    try {
      $d = ($raw | ConvertFrom-Json).data; $s = $d.stats
      $key = '{0}|{1}|{2}|{3}x{4}|excl={5}|buf={6}|crashed={7}' -f $s.hook_state, $s.capture_method, $d.capture.target, $d.capture.width, $d.capture.height, $d.game.hook_miss.exclusive, $d.buffer_state, ($d.game.hook_crashed -join ',')
      if ($key -ne $last) { Log ("STATE hook_state={0} method={1} target='{2}' size={3}x{4} mode={5} exclusive={6} buffer={7} fps={8}/{9} dropped={10} reason='{11}'" -f $s.hook_state, $s.capture_method, $d.capture.target, $d.capture.width, $d.capture.height, $d.capture.mode, $d.game.hook_miss.exclusive, $d.buffer_state, $s.capture_fps, $s.encoder_fps, $s.dropped, $s.fallback_reason); $last = $key }
      if ($sw.Elapsed.TotalSeconds - $beat -ge 30) { $beat = $sw.Elapsed.TotalSeconds; Log ("beat fps={0}/{1} dropped={2} behind={3} ring={4}s mem={5}MB" -f $s.capture_fps, $s.encoder_fps, $s.dropped, $s.encoder_behind, $s.ring.held_seconds, $s.process_mb) }
    } catch { Log ('status parse failed: ' + $_.Exception.Message) }
  }
  if (Test-Path $logFile) {
    $len = (Get-Item $logFile).Length
    if ($len -lt $logPos) { $logPos = 0 }
    if ($len -gt $logPos) {
      $fs = [IO.File]::Open($logFile, 'Open', 'Read', 'ReadWrite'); try { [void]$fs.Seek($logPos, 'Begin'); $sr = New-Object IO.StreamReader($fs); $txt = $sr.ReadToEnd(); $logPos = $fs.Position } finally { $fs.Dispose() }
      foreach ($line in ($txt -split "`r?`n")) { if ($line -match 'hook|re-armed|blocked|crash|exclusive|fallback|no frame|stalled|slow command|watchdog|\[error\]|\[warn\].*(capture|game)') { Log ('LOG ' + $line.Substring(0, [Math]::Min(220, $line.Length))) } }
    }
  }
  Start-Sleep -Milliseconds $EveryMs
}
Log ("monitor end: {0} polls, {1} unanswered" -f $polls, $fails)
"report: $out"
