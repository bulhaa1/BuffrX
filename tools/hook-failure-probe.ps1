# H10 part B: drive the hook state machine in throwaway engines with BUFFRX_TEST_HOOK, without a real game.
#
#   powershell -File tools/hook-failure-probe.ps1
#   powershell -File tools/hook-failure-probe.ps1 -Scenarios no-frame -MaxSeconds 45
#   powershell -File tools/hook-failure-probe.ps1 -Scenarios no-frame -MaxSeconds 90
#
# One engine per scenario, each with its own data root, pipe and BUFFRX_TEST_HOOK value. The only window captured is
# our own build\buffrx-present-loop.exe, started and stopped by PID here. The engine is the freshly built build\ copy,
# run from a private bin with the runtime DLLs beside it; the staged runtime\bin\64bit\buffrx-engine.exe is never run.
# Logs stay under work\hook-probe\run-*\<scenario>\logs\engine.log.
param(
  [string[]]$Scenarios = @('file-missing', 'unsigned', 'inject-fail', 'no-frame'),
  [int]$PollMs = 500,
  [int]$MaxSeconds = 45
)

$ErrorActionPreference = 'Stop'
# powershell -File passes "-Scenarios a,b,c" as one token; split it the way tools/encoder-swap-probe.ps1 does.
$Scenarios = @($Scenarios | ForEach-Object { $_ -split ',' })
$script:Lines = New-Object System.Collections.Generic.LIST[string]
function Say([string]$text) { $script:Lines.Add($text); Write-Output $text }

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$workRoot = Join-Path $repo 'work\hook-probe'
$binDir = Join-Path $workRoot 'bin'
$runDir = Join-Path $workRoot ('run-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force $binDir | Out-Null
New-Item -ItemType Directory -Force $runDir | Out-Null

# The engine just built, beside its DLLs. build\ alone holds only four of the twenty DLLs it needs.
$builtEngine = Join-Path $repo 'build\buffrx-engine.exe'
$builtLoop = Join-Path $repo 'build\buffrx-present-loop.exe'
$runtimeBin = Join-Path $repo 'runtime\bin\64bit'
if (-not (Test-Path -LiteralPath $builtEngine)) { throw "no freshly built engine at $builtEngine" }
if (-not (Test-Path -LiteralPath $builtLoop)) { throw "no present loop at $builtLoop" }
Copy-Item -LiteralPath $builtEngine (Join-Path $binDir 'buffrx-engine.exe') -Force
Copy-Item -LiteralPath $builtLoop (Join-Path $binDir 'buffrx-present-loop.exe') -Force
foreach ($dll in (Get-ChildItem -LiteralPath $runtimeBin -Filter '*.dll')) {
  Copy-Item -LiteralPath $dll.FullName (Join-Path $binDir $dll.Name) -Force
}
Get-ChildItem -LiteralPath $runtimeBin -Filter 'obs-*.exe' | Copy-Item -Destination $binDir -Force
$engineExe = Join-Path $binDir 'buffrx-engine.exe'
$runtimeRoot = (Resolve-Path (Join-Path $repo 'runtime')).Path

# Same length-prefixed pipe client as tools/engine-ask.ps1, renamed so it cannot collide with a loaded EngineAsk type.
if (-not ('HookProbeAsk' -as [type])) {
  Add-Type -TypeDefinition @'
using System; using System.IO; using System.IO.Pipes; using System.Runtime.InteropServices; using System.Text; using System.Threading.Tasks;
public static class HookProbeAsk {
  delegate bool WindowCallback(IntPtr window, IntPtr parameter);
  [DllImport("user32.dll")] static extern bool EnumWindows(WindowCallback callback, IntPtr parameter);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint process);
  [DllImport("user32.dll")] static extern bool PostMessage(IntPtr window, uint message, IntPtr wparam, IntPtr lparam);
  public static void EndSession(uint id) {
    EnumWindows((window, unused) => {
      uint process;
      GetWindowThreadProcessId(window, out process);
      if (process == id) PostMessage(window, 0x0016, new IntPtr(1), IntPtr.Zero);
      return true;
    }, IntPtr.Zero);
  }
  static void Write(Stream s, string payload) {
    var body = Encoding.UTF8.GetBytes(payload);
    s.Write(BitConverter.GetBytes((uint)body.Length), 0, 4); s.Write(body, 0, body.Length); s.Flush();
  }
  static string Read(Stream s) {
    while (true) {
      var head = new byte[4]; int n = 0;
      while (n < 4) { int r = s.Read(head, n, 4 - n); if (r <= 0) throw new IOException("the engine closed the pipe"); n += r; }
      uint length = BitConverter.ToUInt32(head, 0); var body = new byte[length]; n = 0;
      while (n < length) { int r = s.Read(body, n, (int)length - n); if (r <= 0) throw new IOException("the engine closed the pipe"); n += r; }
      var text = Encoding.UTF8.GetString(body);
      if (text.Contains("\"event\"")) continue;
      return text;
    }
  }
  public static string Ask(string pipeName, string payload, int ms) {
    using (var pipe = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous)) {
      pipe.Connect(5000);
      Write(pipe, payload);
      var reply = Task.Run(() => Read(pipe));
      if (!reply.Wait(ms)) return "{\"ok\":false,\"error\":\"no reply in time\"}";
      return reply.Result;
    }
  }
}
'@
}

function Ask([object]$e, [string]$command, [string]$arguments = '{}', [int]$ms = 10000) {
  $payload = '{"id":1,"cmd":"' + $command + '","args":' + $arguments + '}'
  [HookProbeAsk]::Ask($e.Pipe, $payload, $ms)
}
function Field([string]$reply, [string]$name) {
  $m = [regex]::Match($reply, '"' + $name + '"\s*:\s*"([^"]*)"')
  if ($m.Success) { $m.Groups[1].Value } else { '' }
}
function LogText([object]$e) {
  if (Test-Path -LiteralPath $e.Log) { Get-Content -LiteralPath $e.Log -Raw } else { '' }
}
# Log lines carry a wall-clock prefix; return seconds from the first game_capture source line.
function LogSeconds([string]$text, [string]$pattern, [datetime]$anchor) {
  $m = [regex]::Match($text, '\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) r[0-9a-f]+\][^\r\n]*' + [regex]::Escape($pattern))
  if (-not $m.Success) { return $null }
  try {
    $when = [datetime]::ParseExact($m.Groups[1].Value, 'yyyy-MM-dd HH:mm:ss.fff', [Globalization.CultureInfo]::InvariantCulture)
    return [math]::Round(($when - $anchor).TotalSeconds, 1)
  } catch { return $null }
}

function Start-Scenario([string]$mode) {
  $data = Join-Path $script:runDir $mode
  foreach ($part in @('logs', 'clips', 'screenshots')) {
    New-Item -ItemType Directory -Force (Join-Path $data $part) | Out-Null
  }
  $cfg = [ordered]@{
    config_version      = 15
    start_buffering     = $false
    auto_game_capture   = $false
    game_only           = $false
    timeline_minutes    = 0
    capture_fps         = 60
    capture_mode        = 'window'
    window_id           = 'BuffrX present loop:BuffrX.PresentLoop:buffrx-present-loop.exe'
    window_name         = 'BuffrX present loop'
    desktop_enabled     = $false
    mic_enabled         = $false
    mixer_enabled       = $false
    audio_capture_mode  = 'desktop'
    notifications       = $false
    clips_dir           = (Join-Path $data 'clips').Replace('\', '/')
    screenshots_dir     = (Join-Path $data 'screenshots').Replace('\', '/')
  } | ConvertTo-Json -Compress
  Set-Content -LiteralPath (Join-Path $data 'config.json') -Value $cfg -Encoding UTF8 -NoNewline

  $pipe = 'buffrx-hook-' + $mode + '-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
  $names = @('BUFFRX_DATA_ROOT', 'BUFFRX_PIPE', 'BUFFRX_RUNTIME_ROOT', 'BUFFRX_TEST_HOOK')
  $saved = @{}
  foreach ($name in $names) { $saved[$name] = [Environment]::GetEnvironmentVariable($name) }
  $proc = $null
  try {
    [Environment]::SetEnvironmentVariable('BUFFRX_DATA_ROOT', $data)
    [Environment]::SetEnvironmentVariable('BUFFRX_PIPE', $pipe)
    [Environment]::SetEnvironmentVariable('BUFFRX_RUNTIME_ROOT', $script:runtimeRoot)
    [Environment]::SetEnvironmentVariable('BUFFRX_TEST_HOOK', $mode)
    $proc = Start-Process -FilePath $script:engineExe -WorkingDirectory $script:binDir -PassThru -WindowStyle Hidden
  } finally {
    foreach ($name in $names) { [Environment]::SetEnvironmentVariable($name, $saved[$name]) }
  }
  $e = [pscustomobject]@{ Mode = $mode; Process = $proc; DataRoot = $data; Pipe = $pipe; Log = (Join-Path $data 'logs\engine.log') }
  Say "INFO $mode started own engine pid=$($proc.Id) pipe=$pipe data=$data"
  $ready = $false
  for ($i = 0; $i -lt 40 -and -not $ready; $i++) {
    Start-Sleep -Milliseconds 500
    try { $ready = (Ask $e 'hello' '{}' 2000) -match '"ok"\s*:\s*true' } catch { }
  }
  if (-not $ready) { throw "engine did not answer on its own pipe ($pipe)" }
  return $e
}

function Get-PresentLoopId([object]$e) {
  $reply = Ask $e 'sources.windows'
  $obj = $reply | ConvertFrom-Json
  if (-not $obj.ok) { throw "sources.windows failed: $reply" }
  $target = @($obj.data | Where-Object { $_.exe -like '*present-loop*' })[0]
  if (-not $target) { throw 'our present-loop window is not in sources.windows' }
  return $target.id
}

function Stop-Scenario([object]$e) {
  if (-not $e) { return }
  [HookProbeAsk]::EndSession($e.Process.Id)
  $deadline = (Get-Date).AddSeconds(15)
  while ((Get-Date) -lt $deadline) {
    $e.Process.Refresh()
    if ($e.Process.HasExited) { break }
    Start-Sleep -Milliseconds 500
  }
  if (-not $e.Process.HasExited) {
    Stop-Process -Id $e.Process.Id -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 300
    Say "WARN $($e.Mode) stopped own PID $($e.Process.Id) by force after 15 s"
  } elseif ((LogText $e) -match 'clean exit') {
    Say "ok $($e.Mode) clean exit"
  } else {
    Say "WARN $($e.Mode) exited without logging a clean exit"
  }
  $e.Process.Refresh()
  Say "stopped own PID $($e.Process.Id) for $($e.Mode): exited=$($e.Process.HasExited)"
}

# The present loop is our own D3D test window, never a real game. One PID for the whole run.
$loopProc = Start-Process -FilePath (Join-Path $binDir 'buffrx-present-loop.exe') -WorkingDirectory $binDir `
  -ArgumentList '--seconds', '3600', '--width', '1280', '--height', '720', '--motion', '1' -PassThru
Say "INFO present-loop own pid=$($loopProc.Id)"
Start-Sleep -Milliseconds 1200

$pidList = @("present-loop=$($loopProc.Id)")
try {
  foreach ($mode in $Scenarios) {
    $e = $null
    $setupDone = $false
    try {
      $e = Start-Scenario $mode
      $pidList += "$mode=$($e.Process.Id)"
      $gameId = Get-PresentLoopId $e
      Say "INFO $mode game id from sources.windows: $gameId"
      $captureArgs = @{ mode = 'game'; game_title = $gameId; auto_game_capture = $false; game_only = $false } | ConvertTo-Json -Compress
      $setReply = Ask $e 'capture.set' $captureArgs
      Say "INFO $mode capture.set reply: $setReply"
      if (($setReply | ConvertFrom-Json).ok) {
        $startReply = Ask $e 'buffer.start' '{}'
        Say "INFO $mode buffer.start reply: $startReply"
      }

      $t0 = Get-Date
      $samples = New-Object System.Collections.Generic.LIST[string]
      $states = New-Object System.Collections.Generic.LIST[string]
      $lastState = ''
      $giveUpSeen = $false
      $giveUpIndex = -1
      $noFrameAt = $null
      $firstReadyAt = $null
      $maxSamples = [int][math]::Ceiling($MaxSeconds * 1000.0 / $PollMs)
      for ($i = 0; $i -lt $maxSamples; $i++) {
        Start-Sleep -Milliseconds $PollMs
        $reply = Ask $e 'status.get'
        $state = Field $reply 'hook_state'
        $method = Field $reply 'capture_method'
        # capture_ready is a top-level boolean, and Field reads only strings, so it is matched as a boolean here.
        $readyNow = [regex]::Match($reply, '"capture_ready"\s*:\s*true').Success
        $elapsedNow = [math]::Round(((Get-Date) - $t0).TotalSeconds, 1)
        if ($readyNow -and $null -eq $firstReadyAt) { $firstReadyAt = $elapsedNow }
        if ($state -ne $lastState) {
          $elapsed = $elapsedNow
          $samples.Add(('{0,5:N1}s hook_state={1} capture_method={2} backdrop={3} hook_standby={4} capture_ready={5}' -f $elapsed, $state, $method, (Field $reply 'backdrop'), (Field $reply 'hook_standby'), $readyNow))
          $states.Add($state)
          if ($state -eq 'no_frame' -and $null -eq $noFrameAt) { $noFrameAt = $elapsed }
          $lastState = $state
        }
        $text = LogText $e
        if ($mode -eq 'no-frame' -and $text -match 'game capture produced no frame') {
          if (-not $giveUpSeen) { $giveUpIndex = $i }
          $giveUpSeen = $true
          # In the long run, sample past the old retry deadline to catch a resumed hook.
          if ($MaxSeconds -lt 85 -and $i -ge $giveUpIndex + [int](5 * 1000.0 / $PollMs)) { break }
        }
      }
      foreach ($line in $samples) { Say "TIMELINE $mode $line" }

      $log = LogText $e
      $status = Ask $e 'status.get'
      $reason = Field $status 'fallback_reason'
      $method = Field $status 'capture_method'
      $finalState = Field $status 'hook_state'
      $lastError = Field $status 'last_error'
      Say "INFO $mode final hook_state=$finalState capture_method=$method fallback_reason=$reason"
      if ($lastError) { Say "INFO $mode last_error=$lastError" }
      $e.Process.Refresh()
      $alive = -not $e.Process.HasExited

      $failures = New-Object System.Collections.Generic.LIST[string]
      if (-not $log) { $failures.Add('engine.log is missing') }
      if ($log -notmatch ('hook test mode active: ' + [regex]::Escape($mode))) { $failures.Add('no "hook test mode active: ' + $mode + '" in engine.log') }
      if (-not $alive) { $failures.Add('engine process exited during the scenario') }
      if ($log -match 'bcrash|driver_crash\.json') { $failures.Add('a crash was logged') }

      if ($mode -eq 'file-missing' -or $mode -eq 'unsigned') {
        if ($log -notmatch 'game hook files not verified') { $failures.Add('no "game hook files not verified" in engine.log') }
        if ($reason -notmatch 'hook files') { $failures.Add("fallback_reason does not name the hook files: '$reason'") }
        if ($finalState -ne 'blocked_by_signature') { $failures.Add("hook_state=$finalState, wanted blocked_by_signature") }
        if ($log -match 'capture source game_capture ->') { $failures.Add('a game_capture source was created') }
        if ($method -eq 'hook') { $failures.Add('capture_method=hook') }
        if ($mode -eq 'unsigned' -and $reason -notmatch 'OBS Project, LLC') {
          $failures.Add("fallback_reason does not name OBS Project, LLC: '$reason'")
        }
      } elseif ($mode -eq 'inject-fail') {
        $texts = $log + "`n" + $setReply + "`n" + $status
        if ($texts -notmatch 'test: injection failed') { $failures.Add('no "test: injection failed" in engine.log, status or capture.set reply') }
        if ($log -match 'bcrash|crash handler|driver_crash') { $failures.Add('a crash was logged') }
        Say "INFO $mode observed hook_state=$finalState capture_method=$method (recorded as seen, not asserted)"
      } elseif ($mode -eq 'no-frame') {
        if ($states.Count -eq 0 -or $states[0] -ne 'injecting') {
          Say "INFO $mode first sampled hook_state=$(if ($states.Count) { $states[0] } else { '(none)' }) (wanted injecting)"
          $failures.Add('injecting was not the first observed hook_state')
        }
        # OBS parity: BuffrX no longer destroys and recreates the source to retry, so no re-arm line can appear.
        if ($log -match 'game hook re-armed') { $failures.Add('a "game hook re-armed" line is in engine.log; the re-arm chain was removed') }
        if ($states -notcontains 'no_frame') { $failures.Add('no_frame was never observed (expected after about 5 s)') }
        # Exactly one give-up line: the single window fallback after kHookFallbackMs (about 20 s).
        $giveUps = @([regex]::Matches($log, 'game capture produced no frame')).Count
        if ($giveUps -ne 1) { $failures.Add("expected exactly one 'game capture produced no frame' line, saw $giveUps") }
        if ($states -notcontains 'window_fallback') { $failures.Add('window_fallback was never observed after the give-up (expected within about 5 s)') }
        # F2, gap-free fallback: the give-up keeps the game source and carries the picture on a standing window. No window
        # source is swapped in, the standing window is made, the game source is paused, and capture is ready from the first seconds.
        if (@([regex]::Matches($log, 'capture source window_capture ->')).Count -gt 1) {
          $failures.Add('a window source was swapped in after startup: the standby must keep its source')
        }
        if ($log -notmatch 'standby window capture made') { $failures.Add('no standing window was made under the game source') }
        if ($log -notmatch 'game hook paused') { $failures.Add('the game source was not paused for the standby') }
        if ($log -match 'game hook resumed' -or (Field $status 'hook_standby') -ne 'paused') {
          $failures.Add('the hook resumed while the same game was captured on its standing window')
        }
        if ($null -eq $firstReadyAt) { $failures.Add('capture_ready was never true (the standing window should deliver from the first seconds)') }
        elseif ($firstReadyAt -gt 10) { $failures.Add("capture_ready first true at $firstReadyAt s (wanted within 10 s)") }
        if ($finalState -ne 'window_fallback') { $failures.Add("final hook_state=$finalState, wanted window_fallback (the standing window)") }
        if ($method -ne 'window') { $failures.Add("final capture_method=$method, wanted window") }
        Say ("INFO {0} no_frame first sampled at {1} s (expected about 5 s)" -f $mode, $(if ($null -ne $noFrameAt) { $noFrameAt } else { '?' }))
        # Note-level source lines are not written to engine.log; the test-mode line is the first timed mark.
        $anchor = $null
        $src = [regex]::Match($log, '\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+) r[0-9a-f]+\][^\r\n]*hook test mode active: no-frame')
        if ($src.Success) {
          try { $anchor = [datetime]::ParseExact($src.Groups[1].Value, 'yyyy-MM-dd HH:mm:ss.fff', [Globalization.CultureInfo]::InvariantCulture) } catch { }
        }
        $when = if ($anchor) { LogSeconds $log 'game capture produced no frame' $anchor } else { $null }
        $line = @([regex]::Matches($log, '\[[^\r\n]*\] \[[a-z]+\][^\r\n]*game capture produced no frame[^\r\n]*') | ForEach-Object { $_.Value })[0]
        Say ("INFO {0} log event 'game capture produced no frame' expected ~20s observed {1}s: {2}" -f $mode, $(if ($null -ne $when) { $when } else { '?' }), $line)
        Say "INFO $mode final hook_state=$finalState (recorded as seen, not asserted)"
      }

      # Surprising engine.log lines, kept short: anything with a strong word that is not an expected test line.
      foreach ($line in @([regex]::Matches($log, '\[[^\r\n]*\] \[(warn|error)\][^\r\n]*') | ForEach-Object { $_.Value })) {
        if ($line -match 'hook test mode|game hook files not verified|game hook blocked|capture refused|test: injection failed|produced no frame|window fallback|optional module unavailable|game hook paused|game hook resumed|game hook delivering|standby window') { continue }
        Say "INFO $mode log: $line"
      }

      $setupDone = $true
      if ($failures.Count) {
        foreach ($f in $failures) { Say "FAIL $mode $f" }
      } else {
        Say "ok $mode scenario passed"
      }
    } catch {
      if ($setupDone) { Say "FAIL $mode line $($_.InvocationInfo.ScriptLineNumber): $($_.Exception.Message)" }
      else { Say "NOT RUN $mode line $($_.InvocationInfo.ScriptLineNumber): $($_.Exception.Message)" }
    } finally {
      Stop-Scenario $e
    }
  }
} finally {
  if (-not $loopProc.HasExited) { Stop-Process -Id $loopProc.Id -Force -ErrorAction SilentlyContinue }
  Start-Sleep -Milliseconds 300
  $loopProc.Refresh()
  Say "stopped own PID $($loopProc.Id) for present-loop: exited=$($loopProc.HasExited)"
  Say ('started_pids: ' + ($pidList -join ', '))
  $script:Lines | Set-Content -LiteralPath (Join-Path $runDir 'probe-results.txt') -Encoding UTF8
}
