# Hands-free proof of the backup copy (track 6 of the group layout) on a private engine: a replay clip with no
# missed sound drops it, a clip with missed sound puts it first, a clip while a removed app plays drops it, a
# manual recording is remuxed the same way after stop, and Timeline saves decide per range.
#
#   powershell -File tools\audio-spare-probe.ps1 -Ffmpeg <path to ffmpeg.exe>
#
# Privacy: the engine plans capture only for programs named Probe* (BUFFRX_TEST_AUTO_ONLY) and its backup copy
# records only the ProbeLeak fixture (BUFFRX_TEST_SPARE_PID), the microphone is off and the picture is the present
# loop's window. Every program already running is marked removed, so the person's sound is never written. The
# fixtures play quiet tones on the default output: run it while nobody is listening.
#
# Honest limits: the backup copy here is an INCLUDE capture of one fixture, not the product's EXCLUDE-self capture
# (that capture was proven on its own in the step 0 spike); the Timeline is told a game runs (BUFFRX_TEST_TIMELINE_GAME).
param(
  [Parameter(Mandatory = $true)][string]$Ffmpeg,
  [string]$Engine = 'build\buffrx-engine.exe',
  [string]$Fixture = 'build\buffrx-audio-fixture.exe',
  [string]$Loop = 'build\buffrx-present-loop.exe',
  [switch]$Keep,
  # Keeps the backup copy open while a removed program plays, so the chunk overwrite is proven without the live mute.
  [switch]$NoMute
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
# Another engine's own captures are listed as audible buffrx-engine.exe sessions outside this engine's tree:
# they read as BuffrX sound and rightly forbid the backup copy, so the leak checks would fail for no fault.
$others = @(Get-CimInstance Win32_Process -Filter "Name = 'buffrx-engine.exe'")
if ($others.Count) { throw ('close the running BuffrX first (pid ' + (($others | ForEach-Object { $_.ProcessId }) -join ', ') + ')') }

Add-Type -TypeDefinition @'
using System; using System.IO; using System.IO.Pipes; using System.Text; using System.Threading.Tasks;
public static class SpareAsk {
    static void Write(Stream s, string payload) {
        var body = Encoding.UTF8.GetBytes(payload);
        s.Write(BitConverter.GetBytes((uint)body.Length), 0, 4); s.Write(body, 0, body.Length); s.Flush();
    }
    static string Read(Stream s) {
        while (true) {
            var head = new byte[4]; int n = 0;
            while (n < 4) { int r = s.Read(head, n, 4 - n); if (r <= 0) throw new IOException("closed"); n += r; }
            uint length = BitConverter.ToUInt32(head, 0); var body = new byte[length]; n = 0;
            while (n < length) { int r = s.Read(body, n, (int)length - n); if (r <= 0) throw new IOException("closed"); n += r; }
            var text = Encoding.UTF8.GetString(body);
            if (text.Contains("\"event\"")) continue;
            return text;
        }
    }
    public static string Ask(string pipeName, string payload, int ms) {
        using (var pipe = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous)) {
            pipe.Connect(3000);
            Write(pipe, payload);
            var reply = Task.Run(() => Read(pipe));
            if (!reply.Wait(ms)) return "{\"ok\":false,\"error\":\"no reply in time\"}";
            return reply.Result;
        }
    }
}
'@

$script:failures = 0
function Check([string]$what, [bool]$ok, [string]$detail = '') {
  $suffix = if ($detail) { '  ' + $detail } else { '' }
  if ($ok) { Write-Host ('  ok   ' + $what + $suffix) } else { Write-Host ('  FAIL ' + $what + $suffix) -ForegroundColor Red; $script:failures++ }
}
function Ask([string]$command, $arguments = @{}) {
  $json = if ($arguments -is [string]) { $arguments } else { $arguments | ConvertTo-Json -Depth 8 -Compress }
  ([SpareAsk]::Ask($script:pipe, '{"id":1,"cmd":"' + $command + '","args":' + $json + '}', 60000)) | ConvertFrom-Json
}
function Status { (Ask 'status.get').data }
function Wait-Until([scriptblock]$condition, [int]$seconds = 30) {
  for ($i = 0; $i -lt $seconds * 4; $i++) { if (& $condition) { return $true }; Start-Sleep -Milliseconds 250 }
  return $false
}
function Clips { @(Get-ChildItem -LiteralPath $script:clips -Recurse -File -Filter '*.mp4' | Where-Object { $_.Name -notmatch '\.part' -and $_.FullName -notmatch '\\Timeline\\' }) }
function New-Clip([string[]]$before, [int]$seconds = 30) {
  $found = $null
  $null = Wait-Until { $script:found = @(Clips | Where-Object { $before -notcontains $_.FullName -and (Test-Path -LiteralPath ($_.FullName + '.buffrx-audio.json')) }) | Select-Object -First 1; [bool]$script:found } $seconds
  $script:found
}
function Sidecar([string]$file) { Get-Content -LiteralPath ($file + '.buffrx-audio.json') -Raw | ConvertFrom-Json }
function Audio-Count([string]$file) {
  $native = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
  $text = (& $Ffmpeg -hide_banner -i $file 2>&1 | Out-String)
  $ErrorActionPreference = $native
  ([regex]::Matches($text, 'Stream #0:\d+[^:]*: Audio')).Count
}
# Mean level (dB) of one audio stream inside a narrow band: a tone present reads far above one that is not.
function Band([string]$file, [int]$stream, [int]$hz) {
  $native = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
  $text = (& $Ffmpeg -hide_banner -nostats -i $file -map ('0:a:' + $stream) -af ('bandpass=f=' + $hz + ':width_type=h:width=60,volumedetect') -f null - 2>&1 | Out-String)
  $ErrorActionPreference = $native
  $m = [regex]::Match($text, 'mean_volume:\s*(-?[\d\.]+|-inf)')
  if (-not $m.Success -or $m.Groups[1].Value -eq '-inf') { return -200.0 }
  [double]$m.Groups[1].Value
}
function Has([double]$db) { $db -gt -50 }
function Now-Ms { [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() }
# The same band over one end of the file: the first `seconds`, or the last with -Last.
function Band-Part([string]$file, [int]$stream, [int]$hz, [double]$seconds, [switch]$Last) {
  $native = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
  $where = if ($Last) { @('-sseof', ('-' + $seconds)) } else { @('-t', [string]$seconds) }
  $text = (& $Ffmpeg -hide_banner -nostats @where -i $file -map ('0:a:' + $stream) -af ('bandpass=f=' + $hz + ':width_type=h:width=60,volumedetect') -f null - 2>&1 | Out-String)
  $ErrorActionPreference = $native
  $m = [regex]::Match($text, 'mean_volume:\s*(-?[\d\.]+|-inf)')
  if (-not $m.Success -or $m.Groups[1].Value -eq '-inf') { return -200.0 }
  [double]$m.Groups[1].Value
}
function Index-Chunks {
  $index = Get-ChildItem -LiteralPath $script:clips -Recurse -File -Filter 'index.json' | Select-Object -First 1
  if (-not $index) { return @() }
  @((Get-Content -LiteralPath $index.FullName -Raw | ConvertFrom-Json).chunks)
}

$enginePath = (Resolve-Path (Join-Path $repo $Engine)).Path
$fixturePath = (Resolve-Path (Join-Path $repo $Fixture)).Path
$loopPath = (Resolve-Path (Join-Path $repo $Loop)).Path
$bin = Join-Path $repo 'work\audio-spare-runtime\bin\64bit'
if (-not (Test-Path -LiteralPath (Join-Path $bin 'obs.dll'))) {
  New-Item -ItemType Directory -Force $bin | Out-Null
  Copy-Item -Path (Join-Path $repo 'runtime\bin\64bit\*') -Destination $bin -Recurse -Force
}
Copy-Item -LiteralPath $enginePath -Destination (Join-Path $bin 'buffrx-engine.exe') -Force
$engineExe = Join-Path $bin 'buffrx-engine.exe'

$dataRoot = Join-Path $env:TEMP ('buffrx-spare-probe-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
$script:clips = Join-Path $dataRoot 'clips'
New-Item -ItemType Directory -Force $script:clips | Out-Null
$script:pipe = 'buffrx-spare-' + [guid]::NewGuid().ToString('N').Substring(0, 6)

$started = @()
function Start-Fixture([string]$name, [string]$mode, [int]$hz) {
  $exe = Join-Path $bin $name
  Copy-Item -LiteralPath $fixturePath -Destination $exe -Force
  $info = New-Object System.Diagnostics.ProcessStartInfo
  $info.FileName = $exe; $info.Arguments = "$mode $hz"; $info.WorkingDirectory = $bin; $info.UseShellExecute = $false
  $info.CreateNoWindow = $true; $info.RedirectStandardInput = $true; $info.RedirectStandardOutput = $true
  $process = [System.Diagnostics.Process]::Start($info)
  $script:started += $process
  Start-Sleep -Milliseconds 500
  $process
}

$e = $null
try {
  $windowId = 'BuffrX present loop:BuffrX.PresentLoop:buffrx-present-loop.exe'
  $loopProc = Start-Process -FilePath $loopPath -ArgumentList '--seconds', '900', '--motion', '1', '--width', '640', '--height', '360' -PassThru
  $started += $loopProc
  $leak = Start-Fixture 'ProbeLeak.exe' 'silence' 1000
  $tone = Start-Fixture 'ProbeTone.exe' 'tone' 440

  # Every program running now is removed before the engine starts, so no sound of the person's is planned or kept.
  $prefs = @{}
  foreach ($process in Get-Process) {
    if ($process.ProcessName -in @('conhost', 'OpenConsole') -or $process.ProcessName -like 'Probe*') { continue }
    $prefs[($process.ProcessName + '.exe').ToLowerInvariant()] = @{ excluded = $true }
  }
  $config = [ordered]@{
    config_version = 15; codec_auto_picked = $true; start_buffering = $false; auto_game_capture = $false
    notifications = $false; notification_sound = $false; mixer_enabled = $true
    audio_sources = @(
      @{ id = 'desktop-1'; kind = 'desktop'; name = 'Desktop'; enabled = $true; volume = 1.0; threshold_db = -60; track = -1 },
      @{ id = 'input-1'; kind = 'input'; name = 'Microphone'; device_id = 'default'; enabled = $false; volume = 1.0; threshold_db = -60; track = -1 })
    capture_mode = 'window'; window_id = $windowId; window_name = 'present loop'; capture_cursor = $false
    capture_fps = 30; codec = 'h264'; container = 'mp4'; quality = 'standard'; keyframe_seconds = 1
    buffer_seconds = 30; timeline_minutes = 30; timeline_everywhere = $true; chunk_seconds = 5
    clips_dir = ($script:clips -replace '\\', '/'); screenshots_dir = (($dataRoot + '\shots') -replace '\\', '/')
    audio_app_prefs = $prefs; screenshot_clipboard = $false
    hotkey_save = ''; hotkey_quick = ''; hotkey_screenshot = ''; hotkey_record = ''; hotkey_toggle_ui = ''; hotkey_view_clip = ''; hotkey_marker = ''
  }
  Set-Content -LiteralPath (Join-Path $dataRoot 'config.json') -NoNewline -Value ($config | ConvertTo-Json -Depth 8 -Compress)

  $env:BUFFRX_DATA_ROOT = $dataRoot; $env:BUFFRX_PIPE = $script:pipe; $env:BUFFRX_RUNTIME_ROOT = (Join-Path $repo 'runtime')
  $env:WEBVIEW2_USER_DATA_FOLDER = (Join-Path $dataRoot 'webview')
  if ($NoMute) { $env:BUFFRX_TEST_NO_SPARE_MUTE = '1' }
  $env:BUFFRX_TEST_AUTO_ONLY = 'probetone'; $env:BUFFRX_TEST_SPARE_PID = [string]$leak.Id; $env:BUFFRX_TEST_TIMELINE_GAME = '1'
  $e = Start-Process -FilePath $engineExe -WorkingDirectory $bin -PassThru -WindowStyle Hidden
  $started += $e
  foreach ($name in 'BUFFRX_DATA_ROOT', 'BUFFRX_PIPE', 'BUFFRX_RUNTIME_ROOT', 'BUFFRX_TEST_AUTO_ONLY', 'BUFFRX_TEST_SPARE_PID', 'BUFFRX_TEST_TIMELINE_GAME', 'BUFFRX_TEST_NO_SPARE_MUTE', 'WEBVIEW2_USER_DATA_FOLDER') {
    Remove-Item ('Env:' + $name) -ErrorAction SilentlyContinue
  }
  $up = Wait-Until { try { [bool](Ask 'status.get').ok } catch { $false } } 30
  Check 'the private engine answers on its own pipe' $up
  if (-not $up) { throw 'no engine' }

  $null = Ask 'buffer.start'
  $ready = Wait-Until {
    $a = (Status).audio.auto
    $desktop = @($a.lanes | Where-Object { $_.track -eq 3 })
    $members = @($desktop | ForEach-Object { @($_.apps) } | Where-Object { $_.exe -like 'ProbeTone*' -and $_.state -eq 'connected' })
    [bool]$a.group -and $members.Count -eq 1 -and $a.spare.state -eq 'ready'
  } 40
  $a = (Status).audio.auto
  Check 'group layout: ProbeTone records in Desktop and the backup copy is ready' $ready `
    ('spare=' + $a.spare.state + ' lanes=' + (@($a.lanes | ForEach-Object { 'T' + $_.track + ':' + ((@($_.apps) | ForEach-Object { $_.exe + '/' + $_.state }) -join '+') }) -join ' '))
  $leakApp = @($a.lanes | ForEach-Object { @($_.apps) } | Where-Object { $_.exe -like 'ProbeLeak*' })
  Check 'ProbeLeak is not captured (outside the test filter)' ($leakApp.Count -eq 0)

  # A: nothing missed -> the backup track is dropped.
  Start-Sleep -Seconds 10
  $before = @(Clips | ForEach-Object { $_.FullName })
  $null = Ask 'buffer.save' @{ seconds = 6 }
  $clipA = New-Clip $before
  Check 'clip A (nothing missed) was saved' ([bool]$clipA)
  if ($clipA) {
    $sc = Sidecar $clipA.FullName
    $count = Audio-Count $clipA.FullName
    $sources = @($sc.tracks | ForEach-Object { @($_.sources) }) -join ','
    Check 'clip A has five audio tracks, the backup dropped' ($count -eq 5 -and @($sc.tracks).Count -eq 5 -and $sources -notmatch 'spare') ("streams=$count labels=" + @($sc.tracks).Count + " sources=$sources")
    $t1 = Band $clipA.FullName 0 440; $t1leak = Band $clipA.FullName 0 1000
    Check 'clip A track 1 carries ProbeTone and not the leak' ((Has $t1) -and -not (Has $t1leak)) ("440Hz=$t1 dB 1000Hz=$t1leak dB")
  }

  # B: ProbeLeak plays, nothing captures it -> the backup copy becomes track 1.
  $leak.StandardInput.WriteLine('tone')
  $leakFrom = Now-Ms
  Start-Sleep -Seconds 14
  $before = @(Clips | ForEach-Object { $_.FullName })
  $null = Ask 'buffer.save' @{ seconds = 6 }
  $clipB = New-Clip $before
  Check 'clip B (missed sound) was saved' ([bool]$clipB)
  if ($clipB) {
    $sc = Sidecar $clipB.FullName
    $count = Audio-Count $clipB.FullName
    $first = @($sc.tracks)[0]
    Check 'clip B has five tracks and track 1 is the backup copy' ($count -eq 5 -and @($first.sources) -contains 'spare' -and $first.role -eq 'mix') ("streams=$count track1=" + (@($first.sources) -join ','))
    $t1leak = Band $clipB.FullName 0 1000
    $desktop = @($sc.tracks | Where-Object { $_.role -eq 'desktop' })
    $desktopIndex = if ($desktop.Count) { [int]$desktop[0].index - 1 } else { 2 }
    $dTone = Band $clipB.FullName $desktopIndex 440
    Check 'clip B track 1 carries the missed sound; the Desktop track still carries ProbeTone' ((Has $t1leak) -and (Has $dTone)) ("track1 1000Hz=$t1leak dB, desktop track 440Hz=$dTone dB")
    $env:BUFFRX_DATA_ROOT = $dataRoot
    try { $info = (& $engineExe --media-info $clipB.FullName | Select-Object -Last 1 | ConvertFrom-Json) } finally { Remove-Item Env:BUFFRX_DATA_ROOT -ErrorAction SilentlyContinue }
    Check 'clip B reads back as a complete layout the editor can level' ([bool]$info.audio_complete) ('audio_complete=' + $info.audio_complete)
  }

  # Timeline: an early range (before the leak) drops the backup; a late one uses it.
  $t = (Ask 'timeline.get').data
  $published = Wait-Until { $script:t = (Ask 'timeline.get').data; [double]$script:t.available_end_ms -ge 24000 } 40
  $t = $script:t
  $session = [string]$t.current_session
  Check 'the Timeline publishes the session' ($published -and $session) ('published to ' + [math]::Round([double]$t.available_end_ms))
  if ($session) {
    $start = [double]$t.available_start_ms
    $early = Ask 'timeline.save' @{ session = $session; start_ms = $start + 1000; end_ms = $start + 6000 }
    $earlyFile = [string]$early.data.file
    if ($early.ok -and $earlyFile) {
      $sc = Sidecar $earlyFile
      $count = Audio-Count $earlyFile
      Check 'an early Timeline range drops the backup track' ($count -eq 5 -and (@($sc.tracks | ForEach-Object { @($_.sources) }) -join ',') -notmatch 'spare') ("streams=$count")
    } else { Check 'an early Timeline range drops the backup track' $false ([string]$early.error) }
    $end = [double]$t.available_end_ms
    $late = Ask 'timeline.save' @{ session = $session; start_ms = $end - 6000; end_ms = $end }
    $lateFile = [string]$late.data.file
    if ($late.ok -and $lateFile) {
      $sc = Sidecar $lateFile
      $count = Audio-Count $lateFile
      $first = @($sc.tracks)[0]
      Check 'a late Timeline range puts the backup copy first' ($count -eq 5 -and @($first.sources) -contains 'spare') ("streams=$count track1=" + (@($first.sources) -join ','))
      $t1leak = Band $lateFile 0 1000
      Check 'the late range track 1 carries the missed sound' (Has $t1leak) ("1000Hz=$t1leak dB")
    } else { Check 'a late Timeline range puts the backup copy first' $false ([string]$late.error) }
    $chunkSidecars = @(Get-ChildItem -LiteralPath $dataRoot -Recurse -File -Filter '*.buffrx-audio.json' | Where-Object { $_.FullName -match '\\Timeline\\|sessions' })
    $withLeaks = @($chunkSidecars | Where-Object { (Get-Content -LiteralPath $_.FullName -Raw) -match '"leaks"' })
    Check 'Timeline chunk labels carry the missed-sound spans' ($withLeaks.Count -ge 1) ("chunks=" + $chunkSidecars.Count + " with leaks=" + $withLeaks.Count)
  }

  # C: the leak app is removed -> heard but forbidden -> the backup is never used.
  $null = Ask 'audio.set' @{ audio_app_prefs = @{ 'probeleak.exe' = @{ excluded = $true } } }
  $removedFrom = Now-Ms
  Start-Sleep -Seconds 18
  $before = @(Clips | ForEach-Object { $_.FullName })
  $null = Ask 'buffer.save' @{ seconds = 4 }
  $clipC = New-Clip $before
  if ($clipC) {
    $sc = Sidecar $clipC.FullName
    $count = Audio-Count $clipC.FullName
    $t1leak = Band $clipC.FullName 0 1000
    Check 'clip C (a removed app was heard) drops the backup and keeps the removed sound out' ($count -eq 5 -and (@($sc.tracks | ForEach-Object { @($_.sources) }) -join ',') -notmatch 'spare' -and -not (Has $t1leak)) ("streams=$count 1000Hz=$t1leak dB")
  } else { Check 'clip C was saved' $false }

  # The raw chunk files: what is on disk, not only what a save writes.
  $removedTo = Now-Ms
  $chunks = Index-Chunks
  $b = @($chunks | Where-Object { $_.wall_start_ms -gt ($leakFrom + 1500) -and $_.wall_end_ms -lt ($removedFrom - 1500) }) | Select-Object -First 1
  $c = @($chunks | Where-Object { $_.wall_start_ms -gt ($removedFrom + 2000) -and $_.wall_end_ms -lt $removedTo }) | Select-Object -First 1
  Check 'a chunk from the missed-sound phase and one from the removed phase are filed' ([bool]$b -and [bool]$c) ("chunks=" + $chunks.Count)
  if ($b -and $c) {
    $bSpare = Band $b.file 5 1000; $cSpare = Band $c.file 5 1000; $cDesk = Band $c.file 2 440
    Check 'the missed-sound chunk keeps the sound in its backup track' (Has $bSpare) ("1000Hz=$bSpare dB")
    Check 'the removed-phase chunk has none of it in its backup track' (-not (Has $cSpare)) ("1000Hz=$cSpare dB")
    Check 'the removed-phase chunk keeps its Desktop track' (Has $cDesk) ("440Hz=$cDesk dB")
    $t = (Ask 'timeline.get').data
    $base = [double]$b.start_ms - [double]$chunks[0].start_ms
    $to = [double]$c.end_ms - [double]$chunks[0].start_ms
    $span = Ask 'timeline.save' @{ session = [string]$t.current_session; start_ms = $base + 200; end_ms = $to - 200 }
    $spanFile = [string]$span.data.file
    if ($span.ok -and $spanFile) {
      $sc = Sidecar $spanFile
      $head = Band-Part $spanFile 0 1000 3; $tail = Band-Part $spanFile 0 1000 3 -Last; $tailTone = Band-Part $spanFile 0 440 3 -Last
      Check 'a save across both phases still uses the backup copy' (@(@($sc.tracks)[0].sources) -contains 'spare') (@(@($sc.tracks)[0].sources) -join ',')
      Check 'its start has the missed sound, its end has none of the removed sound and keeps the mix' ((Has $head) -and -not (Has $tail) -and (Has $tailTone)) ("start 1000Hz=$head end 1000Hz=$tail end 440Hz=$tailTone")
    } else { Check 'a save across both phases was written' $false ([string]$span.error) }
  }

  # D: a manual recording with missed sound is remuxed after stop, the backup first.
  $null = Ask 'audio.set' @{ audio_app_prefs = @{ 'probeleak.exe' = @{ excluded = $false } } }
  Start-Sleep -Seconds 4
  $before = @(Clips | ForEach-Object { $_.FullName })
  $null = Ask 'recording.start'
  Start-Sleep -Seconds 10
  $null = Ask 'recording.stop'
  $rec = $null
  $null = Wait-Until {
    $script:rec = @(Clips | Where-Object { $before -notcontains $_.FullName }) | Select-Object -First 1
    $script:rec -and (Test-Path -LiteralPath ($script:rec.FullName + '.buffrx-audio.json')) -and -not (Test-Path -LiteralPath ($script:rec.FullName + '.remux.part.mp4'))
  } 60
  $rec = $script:rec
  if ($rec) {
    Start-Sleep -Seconds 1
    $sc = Sidecar $rec.FullName
    $count = Audio-Count $rec.FullName
    $first = @($sc.tracks)[0]
    Check 'the recording is remuxed: five tracks, the backup copy first' ($count -eq 5 -and @($first.sources) -contains 'spare') ("streams=$count track1=" + (@($first.sources) -join ','))
  } else { Check 'the recording was written' $false }

  # E: a crash while a removed app plays. The chunk left open must come back without it.
  $null = Ask 'audio.set' @{ audio_app_prefs = @{ 'probeleak.exe' = @{ excluded = $true } } }
  Start-Sleep -Seconds 9
  $filed = @(Index-Chunks | ForEach-Object { [IO.Path]::GetFileName($_.file) })
  $e.Kill(); $null = $e.WaitForExit(10000)
  Start-Sleep -Seconds 2
  $open = @(Get-ChildItem -LiteralPath $script:clips -Recurse -File -Filter '*.mp4' | Where-Object { $_.FullName -match '\\Timeline\\' -and $filed -notcontains $_.Name } | Sort-Object LastWriteTime | Select-Object -Last 1)
  Check 'the killed engine left a chunk that was not filed' ($open.Count -eq 1)
  $env:BUFFRX_DATA_ROOT = $dataRoot; $env:BUFFRX_PIPE = $script:pipe; $env:BUFFRX_RUNTIME_ROOT = (Join-Path $repo 'runtime')
  $env:BUFFRX_TEST_AUTO_ONLY = 'probetone'; $env:BUFFRX_TEST_SPARE_PID = [string]$leak.Id
  $e = Start-Process -FilePath $engineExe -WorkingDirectory $bin -PassThru -WindowStyle Hidden
  $started += $e
  foreach ($name in 'BUFFRX_DATA_ROOT', 'BUFFRX_PIPE', 'BUFFRX_RUNTIME_ROOT', 'BUFFRX_TEST_AUTO_ONLY', 'BUFFRX_TEST_SPARE_PID') { Remove-Item ('Env:' + $name) -ErrorAction SilentlyContinue }
  Check 'the engine starts again' (Wait-Until { try { [bool](Ask 'status.get').ok } catch { $false } } 30)
  if ($open.Count -eq 1) {
    $name = $open[0].Name
    Check 'the open chunk was recovered at start' (Wait-Until { @(Index-Chunks | Where-Object { [IO.Path]::GetFileName($_.file) -eq $name }).Count -eq 1 } 20)
    $spare = Band $open[0].FullName 5 1000; $desk = Band $open[0].FullName 2 440
    Check 'the recovered chunk has no removed sound in its backup track and keeps its Desktop track' (-not (Has $spare) -and (Has $desk)) ("1000Hz=$spare dB 440Hz=$desk dB")
  }

  $log = Get-Content -LiteralPath (Join-Path $dataRoot 'logs\engine.log') -Raw -ErrorAction SilentlyContinue
  $errors = @(($log -split "`n") | Where-Object { $_ -match '\b(ERROR|error)\b' -and $_ -notmatch 'optional module' })
  Check 'the engine log has no errors' ($errors.Count -eq 0) (($errors | Select-Object -First 3) -join ' | ')
  Write-Host ('  spare lines: ' + ((($log -split "`n") | Where-Object { $_ -match 'spare|not recorded' }) -join ' / '))
} finally {
  if ($e -and -not $e.HasExited) {
    try { $null = Ask 'buffer.stop' } catch { }
    Add-Type -Namespace SpareProbe -Name Win -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
public delegate bool EnumProc(IntPtr h, IntPtr l);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern IntPtr SendMessageTimeout(IntPtr h, uint m, IntPtr w, IntPtr l, uint f, uint t, out IntPtr r);
'@ -ErrorAction SilentlyContinue
    $target = [uint32]$e.Id
    [SpareProbe.Win]::EnumWindows({ param($h, $l) $p = [uint32]0; [void][SpareProbe.Win]::GetWindowThreadProcessId($h, [ref]$p); if ($p -eq $target) { $r = [IntPtr]::Zero; [void][SpareProbe.Win]::SendMessageTimeout($h, 0x0016, [IntPtr]1, [IntPtr]::Zero, 2, 3000, [ref]$r) }; $true }, [IntPtr]::Zero) | Out-Null
    $null = $e.WaitForExit(15000)
  }
  foreach ($process in $started) {
    try { $process.StandardInput.WriteLine('quit') } catch { }
    try { if (-not $process.HasExited) { $process.WaitForExit(1500) | Out-Null } } catch { }
    try { if (-not $process.HasExited) { $process.Kill() } } catch { }
  }
  if ($Keep) { Write-Host "data kept at $dataRoot" } else { Remove-Item -LiteralPath $dataRoot -Recurse -Force -ErrorAction SilentlyContinue }
}
if ($script:failures -gt 0) { Write-Host ('backup copy probe: ' + $script:failures + ' check(s) failed'); exit 1 }
Write-Host 'backup copy probe: all checks passed'
