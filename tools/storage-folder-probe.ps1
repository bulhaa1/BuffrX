# What this checks: #21 storage folder changes through config.set on an isolated, private engine.
# It exercises Clips, Recordings and Screenshots folder patches with spaces and Unicode, checks the
# returned config, the persisted config.json, storage.usage, created folders, unchanged old files,
# a rejected patch rollback, and persistence across a clean restart. Buffering stays off. The
# private capture target is the present-loop fixture window id. Prerequisite: a windowed
# buffrx-present-loop.exe must already be running before this probe starts; the probe targets it
# and never launches it. The engine runs from a private copy of the explicitly passed built
# binary, with its own data root, pipe, runtime root and child-only environment.
#
# Optional -InteractivePicker: opens the real native folder dialog through app.pick_folder and
# asks the person to Cancel once and then choose a folder inside the private run root. There is no
# automatic OS input, SendKeys or global key injection. The direct protocol picker path is tested;
# the Settings Browse button's ui_settings.cpp callback is not clicked by this probe.
#
# Run (do not stage or reuse a stale runtime exe):
#   powershell -NoProfile -File tools\storage-folder-probe.ps1 -Engine build\buffrx-engine.exe
#   powershell -NoProfile -File tools\storage-folder-probe.ps1 -Engine build\buffrx-engine.exe -InteractivePicker -KeepData
#
# Shutdown is sent as WM_ENDSESSION (0x0016, wParam TRUE) only to a window owned by the started PID
# with class BuffrX.Engine.MessageWindow. app.quit is not a protocol command. A failed clean stop
# falls back to Stop-Process by that PID only.
param(
  [string]$Engine = '',
  [string]$RuntimeRoot = '',
  [switch]$KeepData,
  [switch]$InteractivePicker
)

$ErrorActionPreference = 'Stop'
if (-not $Engine) {
  throw 'Pass -Engine <freshly built buffrx-engine.exe> explicitly; there is no default binary.'
}
if (-not (Test-Path -LiteralPath $Engine -PathType Leaf)) {
  throw "The built engine was not found: $Engine"
}
$engineSource = (Resolve-Path -LiteralPath $Engine).Path
if ([IO.Path]::GetFileName($engineSource) -ne 'buffrx-engine.exe') {
  throw "The built engine must be named buffrx-engine.exe: $engineSource"
}
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if (-not $RuntimeRoot) { $RuntimeRoot = Join-Path $repo 'runtime' }
if (-not (Test-Path -LiteralPath $RuntimeRoot -PathType Container)) {
  throw "The OBS runtime root was not found: $RuntimeRoot"
}
$runtimeRoot = (Resolve-Path -LiteralPath $RuntimeRoot).Path
$runtimeBin = Join-Path $runtimeRoot 'bin\64bit'
if (-not (Test-Path -LiteralPath (Join-Path $runtimeBin 'obs.dll') -PathType Leaf)) {
  throw "No obs.dll in the runtime bin directory: $runtimeBin"
}
$muxerSource = Join-Path $runtimeBin 'obs-ffmpeg-mux.exe'
if (-not (Test-Path -LiteralPath $muxerSource -PathType Leaf)) {
  throw "No obs-ffmpeg-mux.exe in the runtime bin directory: $runtimeBin"
}

# Unique names/types per run so a second probe in the same PowerShell process cannot collide.
if (-not ('StorageFolderProbeAsk' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading.Tasks;
public static class StorageFolderProbeAsk {
    static void Write(Stream s, string payload) {
        var body = Encoding.UTF8.GetBytes(payload);
        s.Write(BitConverter.GetBytes((uint)body.Length), 0, 4);
        s.Write(body, 0, body.Length);
        s.Flush();
    }
    static string Read(Stream s) {
        while (true) {
            var head = new byte[4];
            int n = 0;
            while (n < 4) {
                int r = s.Read(head, n, 4 - n);
                if (r <= 0) throw new IOException("the engine closed the pipe");
                n += r;
            }
            uint length = BitConverter.ToUInt32(head, 0);
            var body = new byte[length];
            n = 0;
            while (n < length) {
                int r = s.Read(body, n, (int)length - n);
                if (r <= 0) throw new IOException("the engine closed the pipe");
                n += r;
            }
            var text = Encoding.UTF8.GetString(body);
            if (text.Contains("\"event\"")) continue;
            return text;
        }
    }
    static string Escape(string text) {
        if (text == null) return "";
        var b = new StringBuilder();
        foreach (char c in text) {
            if (c == '\\' || c == '"') { b.Append('\\'); b.Append(c); }
            else if (c == '\r') b.Append("\\r");
            else if (c == '\n') b.Append("\\n");
            else if (c < ' ') b.Append(' ');
            else b.Append(c);
        }
        return b.ToString();
    }
    public static string Ask(string pipeName, string payload, int ms) {
        try {
            using (var pipe = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous)) {
                pipe.Connect(3000);
                Write(pipe, payload);
                var reply = Task.Run(() => Read(pipe));
                if (!reply.Wait(ms)) return "{\"ok\":false,\"error\":\"no reply in time\"}";
                return reply.Result;
            }
        } catch (Exception ex) {
            return "{\"ok\":false,\"error\":\"pipe error: " + Escape(ex.Message) + "\"}";
        }
    }
}
public static class StorageFolderProbeWin {
    public delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc callback, IntPtr lParam);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint processId);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassName(IntPtr hWnd, StringBuilder name, int count);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);
    // WM_ENDSESSION (0x0016), wParam TRUE. Exact class and PID only: never a name or a broad search.
    public static int PostEndSession(uint processId) {
        int posted = 0;
        EnumWindows((hWnd, lParam) => {
            uint owner;
            GetWindowThreadProcessId(hWnd, out owner);
            if (owner != processId) return true;
            var name = new StringBuilder(128);
            GetClassName(hWnd, name, name.Capacity);
            if (name.ToString() == "BuffrX.Engine.MessageWindow") {
                if (PostMessage(hWnd, 0x0016, new IntPtr(1), IntPtr.Zero)) posted++;
            }
            return true;
        }, IntPtr.Zero);
        return posted;
    }
}
'@
}

function Uni([int[]]$codes) { -join ($codes | ForEach-Object { [char]$_ }) }
function Has-Prop($object, [string]$name) {
  return $object -and ($object.PSObject.Properties.Name -contains $name)
}
function Read-TextShared([string]$path) {
  if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return '' }
  try {
    $stream = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    try {
      $reader = New-Object IO.StreamReader($stream, [Text.Encoding]::UTF8)
      return $reader.ReadToEnd()
    } finally { $stream.Dispose() }
  } catch { return '' }
}
function Write-Utf8NoBom([string]$path, [string]$text) {
  [IO.File]::WriteAllText($path, $text, (New-Object Text.UTF8Encoding($false)))
}
function Read-JsonFile([string]$path) {
  if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return $null }
  try { return ([IO.File]::ReadAllText($path, [Text.Encoding]::UTF8) | ConvertFrom-Json) } catch { return $null }
}
function Get-FileHashText([string]$path) {
  if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return '' }
  return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
}
function Path-Within([string]$child, [string]$root) {
  if (-not $child -or -not $root) { return $false }
  try {
    $c = [IO.Path]::GetFullPath($child).TrimEnd('\')
    $r = [IO.Path]::GetFullPath($root).TrimEnd('\')
  } catch { return $false }
  return $c.Equals($r, [StringComparison]::OrdinalIgnoreCase) -or
         $c.StartsWith($r + '\', [StringComparison]::OrdinalIgnoreCase)
}
function Safe-Text([string]$text) {
  if ($null -eq $text) { return '' }
  $out = $text.Replace($script:runRoot, '<private>')
  if ($script:repo) { $out = $out.Replace($script:repo, '<repo>') }
  return $out
}
function Get-ValidatedPrivateRunRoot {
  if (-not $script:runRoot -or -not $script:expectedRunRoot -or -not $script:runLeaf -or -not $script:privateTempParent) { return $null }
  if ($script:runLeaf -notmatch '^buffrx-storage-folder-[0-9a-f]{32}$') { return $null }
  try { $full = [IO.Path]::GetFullPath($script:runRoot) } catch { return $null }
  if (-not $full.Equals($script:expectedRunRoot, [StringComparison]::Ordinal)) { return $null }
  $expected = [IO.Path]::Combine($script:privateTempParent, $script:runLeaf)
  if (-not $full.Equals($expected, [StringComparison]::Ordinal)) { return $null }
  $parent = [IO.Path]::GetDirectoryName($full)
  $leaf = [IO.Path]::GetFileName($full)
  if (-not $parent.Equals($script:privateTempParent, [StringComparison]::OrdinalIgnoreCase)) { return $null }
  if (-not $leaf.Equals($script:runLeaf, [StringComparison]::Ordinal)) { return $null }
  if (Test-Path -LiteralPath $full) {
    try {
      $item = Get-Item -LiteralPath $full -Force -ErrorAction Stop
      if (-not $item.PSIsContainer) { return $null }
      if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) { return $null }
    } catch { return $null }
  }
  return $full
}

$script:failures = 0
$script:checks = 0
function Check([string]$what, [bool]$ok, [string]$detail = '') {
  $script:checks++
  if ($ok) {
    Write-Host ('ok   ' + $what)
  } else {
    $script:failures++
    $suffix = if ($detail) { ' -- ' + (Safe-Text $detail) } else { '' }
    Write-Host ('FAIL ' + $what + $suffix)
  }
}

$privateTempParent = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\')
if (-not $privateTempParent -or -not [IO.Path]::IsPathRooted($privateTempParent) -or $privateTempParent.Length -le 3) {
  throw 'The private temp parent could not be resolved.'
}
$runGuid = [guid]::NewGuid().ToString('N')
$script:runLeaf = 'buffrx-storage-folder-' + $runGuid
$script:privateTempParent = $privateTempParent
$script:runRoot = [IO.Path]::Combine($privateTempParent, $script:runLeaf)
$script:expectedRunRoot = [IO.Path]::GetFullPath($script:runRoot)
$script:repo = $repo
$script:fixtureWindowId = 'BuffrX present loop:BuffrX.PresentLoop:buffrx-present-loop.exe'
$script:fixtureWindowName = 'BuffrX present loop'
$script:privateBin = Join-Path $script:runRoot 'bin'
$script:dataRoot = Join-Path $script:runRoot 'data'
$script:foldersRoot = Join-Path $script:runRoot 'folders'
$script:engineCopy = Join-Path $script:privateBin 'buffrx-engine.exe'
$script:activeEngine = $null
$script:preserved = New-Object System.Collections.ArrayList

function Add-Preserved([string]$path, [byte[]]$bytes) {
  $dir = Split-Path -Parent $path
  if ($dir) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
  [IO.File]::WriteAllBytes($path, $bytes)
  [void]$script:preserved.Add([pscustomobject]@{ Path = $path; Hash = (Get-FileHashText $path); Size = $bytes.Length })
}
function Check-Preserved([string]$label) {
  $bad = @()
  foreach ($item in $script:preserved) {
    if (-not (Test-Path -LiteralPath $item.Path -PathType Leaf)) { $bad += 'missing'; continue }
    $hash = Get-FileHashText $item.Path
    if ($hash -ne $item.Hash) { $bad += 'changed' }
  }
  Check ($label + ': pre-existing private files are untouched') ($bad.Count -eq 0) ($bad -join ', ')
}

function Ask-Cmd($engine, [string]$command, $arguments = $null, [int]$timeoutMs = 20000) {
  $argsJson = if ($null -eq $arguments) { '{}' }
              elseif ($arguments -is [string]) { $arguments }
              else { $arguments | ConvertTo-Json -Depth 16 -Compress }
  $payload = '{"id":1,"cmd":"' + $command + '","args":' + $argsJson + '}'
  $raw = [StorageFolderProbeAsk]::Ask($engine.Pipe, $payload, $timeoutMs)
  try { return ($raw | ConvertFrom-Json) } catch {
    return [pscustomobject]@{ ok = $false; error = ('unreadable reply: ' + $raw) }
  }
}
function Get-Config($engine) {
  $reply = Ask-Cmd $engine 'config.get'
  if (-not $reply.ok) { throw ('config.get failed: ' + [string]$reply.error) }
  return $reply.data
}
function Get-Usage($engine) {
  $reply = Ask-Cmd $engine 'storage.usage'
  if (-not $reply.ok) { throw ('storage.usage failed: ' + [string]$reply.error) }
  return $reply.data
}
function Get-Status($engine) {
  $reply = Ask-Cmd $engine 'status.get'
  if (-not $reply.ok) { throw ('status.get failed: ' + [string]$reply.error) }
  return $reply.data
}
function Get-ConfigPaths($cfg) {
  return [ordered]@{
    clips_dir       = [string]$cfg.clips_dir
    screenshots_dir = [string]$cfg.screenshots_dir
    recordings_dir  = [string]$cfg.recordings_dir
  }
}
function Check-Paths([string]$label, $cfg, [string]$clips, [string]$shots, [string]$recordings) {
  Check ($label + ': clips_dir is exact') ([string]$cfg.clips_dir -ceq $clips) ([string]$cfg.clips_dir)
  Check ($label + ': screenshots_dir is exact') ([string]$cfg.screenshots_dir -ceq $shots) ([string]$cfg.screenshots_dir)
  Check ($label + ': recordings_dir is exact') ([string]$cfg.recordings_dir -ceq $recordings) ([string]$cfg.recordings_dir)
}
function Check-Safety($label, $cfg, $status) {
  $before = $script:failures
  Check ($label + ': buffering is off in config') ($cfg.start_buffering -eq $false)
  Check ($label + ': desktop audio is off') ($cfg.desktop_enabled -eq $false)
  Check ($label + ': microphone is off') ($cfg.mic_enabled -eq $false)
  Check ($label + ': automatic app audio is not selected') ([string]$cfg.audio_capture_mode -eq 'desktop') ([string]$cfg.audio_capture_mode)
  Check ($label + ': Timeline is off') (([int]$cfg.timeline_minutes -eq 0) -and ($cfg.timeline_everywhere -eq $false))
  Check ($label + ': automatic game capture is off') ($cfg.auto_game_capture -eq $false)
  Check ($label + ': Games only is off') ($cfg.game_only -eq $false)
  Check ($label + ': private window target is the fixture window id') ([string]$cfg.window_id -ceq $script:fixtureWindowId) ([string]$cfg.window_id)
  Check ($label + ': capture mode stays window') ([string]$cfg.capture_mode -eq 'window') ([string]$cfg.capture_mode)
  Check ($label + ': engine is not buffering') ($status.buffering -eq $false -and [string]$status.buffer_state -eq 'off') ([string]$status.buffer_state)
  Check ($label + ': engine is not recording') ($status.recording -eq $false -and $status.recording_pending -eq $false)
  Check ($label + ': engine is not waiting for a game') ($status.game_wait -eq $false)
  Check ($label + ': no capture source is ready') ($status.capture_ready -eq $false)
  Check ($label + ': no capture frames were produced') (([int64]$status.stats.total_frames -eq 0) -and ([double]$status.stats.ring.filled -eq 0))
  Check ($label + ': Timeline writer is not active') ($status.timeline.writer -eq $false)
  Check ($label + ': audio meters are not active') ($status.stats.levels.active -eq $false)
  if ($script:failures -gt $before) {
    throw 'safety checks failed; aborting before further mutation'
  }
}
function Check-ConfigAndDisk($engine, [string]$label, [string]$clips, [string]$shots, [string]$recordings) {
  $before = $script:failures
  $cfg = Get-Config $engine
  Check-Paths ($label + ' config.get') $cfg $clips $shots $recordings
  $disk = Read-JsonFile (Join-Path $engine.DataRoot 'config.json')
  Check ($label + ': config.json parses') ($null -ne $disk)
  if ($disk) {
    Check ($label + ': config.json clips_dir matches') ([string]$disk.clips_dir -ceq $clips) ([string]$disk.clips_dir)
    Check ($label + ': config.json screenshots_dir matches') ([string]$disk.screenshots_dir -ceq $shots) ([string]$disk.screenshots_dir)
    Check ($label + ': config.json recordings_dir matches') ([string]$disk.recordings_dir -ceq $recordings) ([string]$disk.recordings_dir)
  }
  $status = Get-Status $engine
  Check-Safety $label $cfg $status
  if ($script:failures -gt $before) {
    throw 'config/disk/safety checks failed; aborting before further mutation'
  }
  return [pscustomobject]@{ Config = $cfg; Disk = $disk; Status = $status }
}
function Check-Usage($engine, [string]$label, [string]$clips, [string]$shots, [string]$sessionsRoot, [int]$clipCount, [int64]$clipBytes, [int]$shotCount, [int64]$shotBytes, [int]$recCount, [int64]$recBytes) {
  $usage = Get-Usage $engine
  Check ($label + ': usage clips_dir follows config') ([string]$usage.clips_dir -ceq $clips) ([string]$usage.clips_dir)
  Check ($label + ': usage screenshots_dir follows config') ([string]$usage.screenshots_dir -ceq $shots) ([string]$usage.screenshots_dir)
  Check ($label + ': usage sessions_root follows recordings base') ([string]$usage.sessions_root -ceq $sessionsRoot) ([string]$usage.sessions_root)
  Check ($label + ': usage clips count and bytes') (([int]$usage.clips_count -eq $clipCount) -and ([int64]$usage.clips_bytes -eq $clipBytes)) ("$($usage.clips_count)/$($usage.clips_bytes)")
  Check ($label + ': usage screenshots count and bytes') (([int]$usage.screenshots_count -eq $shotCount) -and ([int64]$usage.screenshots_bytes -eq $shotBytes)) ("$($usage.screenshots_count)/$($usage.screenshots_bytes)")
  Check ($label + ': usage recordings count and bytes') (([int]$usage.recordings_count -eq $recCount) -and ([int64]$usage.recordings_bytes -eq $recBytes)) ("$($usage.recordings_count)/$($usage.recordings_bytes)")
  Check ($label + ': usage free_bytes is present and non-negative') ((Has-Prop $usage 'free_bytes') -and ([int64]$usage.free_bytes -ge 0))
  return $usage
}
function Check-Directories([string]$label, [string[]]$paths) {
  foreach ($path in $paths) {
    Check ($label + ': directory exists (' + (Split-Path -Leaf $path) + ')') (Test-Path -LiteralPath $path -PathType Container)
  }
}

function Start-Engine([string]$label) {
  $pipe = 'buffrx-storage-' + [guid]::NewGuid().ToString('N').Substring(0, 12) + '-' + $label
  $stdout = Join-Path $script:dataRoot ('engine-' + $label + '-stdout.log')
  $stderr = Join-Path $script:dataRoot ('engine-' + $label + '-stderr.log')
  $saved = @{}
  $oldPath = [Environment]::GetEnvironmentVariable('PATH', 'Process')
  foreach ($entry in (Get-ChildItem Env: | Where-Object { $_.Name -like 'BUFFRX_*' })) {
    $saved[$entry.Name] = $entry.Value
  }
  $proc = $null
  try {
    foreach ($name in @($saved.Keys)) { [Environment]::SetEnvironmentVariable($name, $null, 'Process') }
    [Environment]::SetEnvironmentVariable('BUFFRX_DATA_ROOT', $script:dataRoot, 'Process')
    [Environment]::SetEnvironmentVariable('BUFFRX_PIPE', $pipe, 'Process')
    [Environment]::SetEnvironmentVariable('BUFFRX_RUNTIME_ROOT', $runtimeRoot, 'Process')
    [Environment]::SetEnvironmentVariable('BUFFRX_NO_HOTKEYS', '1', 'Process')
    [Environment]::SetEnvironmentVariable('BUFFRX_TEST_NO_DIALOGS', '1', 'Process')
    [Environment]::SetEnvironmentVariable('PATH', ($script:privateBin + ';' + $runtimeBin + ';' + $oldPath), 'Process')
    $proc = Start-Process -FilePath $script:engineCopy -WorkingDirectory $runtimeBin -WindowStyle Hidden -PassThru `
      -RedirectStandardOutput $stdout -RedirectStandardError $stderr
  } finally {
    foreach ($name in @('BUFFRX_DATA_ROOT', 'BUFFRX_PIPE', 'BUFFRX_RUNTIME_ROOT', 'BUFFRX_NO_HOTKEYS', 'BUFFRX_TEST_NO_DIALOGS')) {
      [Environment]::SetEnvironmentVariable($name, $null, 'Process')
    }
    [Environment]::SetEnvironmentVariable('PATH', $oldPath, 'Process')
    foreach ($name in @($saved.Keys)) { [Environment]::SetEnvironmentVariable($name, $saved[$name], 'Process') }
  }
  $engine = [pscustomobject]@{
    Process = $proc
    DataRoot = $script:dataRoot
    Pipe = $pipe
    Label = $label
    Log = Join-Path $script:dataRoot 'logs\engine.log'
    Hello = $null
  }
  $script:activeEngine = $engine
  $deadline = (Get-Date).AddSeconds(60)
  while ((Get-Date) -lt $deadline) {
    if ($proc.HasExited) {
      $tail = (Read-TextShared $engine.Log)
      if ($tail.Length -gt 1200) { $tail = $tail.Substring($tail.Length - 1200) }
      throw ('engine exited during startup, code ' + $proc.ExitCode + ': ' + (Safe-Text $tail))
    }
    $reply = Ask-Cmd $engine 'hello' $null 3000
    if ($reply.ok) {
      $reportedRoot = [string]$reply.data.data_root
      $actualRoot = ''
      try { $actualRoot = [IO.Path]::GetFullPath($reportedRoot).TrimEnd('\') } catch { $actualRoot = '' }
      $expectedRoot = [IO.Path]::GetFullPath($script:dataRoot).TrimEnd('\')
      if (-not $actualRoot.Equals($expectedRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw ('hello.data_root does not match the private data root (' + (Safe-Text $reportedRoot) + '); aborting before any mutation')
      }
      $engine.Hello = $reply.data
      return $engine
    }
    Start-Sleep -Milliseconds 250
  }
  throw 'the private engine did not answer hello on its pipe within 60 s'
}

function Stop-Engine($engine) {
  if (-not $engine -or -not $engine.Process) { return [pscustomobject]@{ Clean = $true; Posted = 0; ExitCode = 0 } }
  $proc = $engine.Process
  $posted = 0
  if (-not $proc.HasExited) {
    for ($i = 0; $i -lt 12 -and $posted -eq 0 -and -not $proc.HasExited; $i++) {
      $posted = [StorageFolderProbeWin]::PostEndSession([uint32]$proc.Id)
      if ($posted -eq 0) { Start-Sleep -Milliseconds 200 }
    }
    if ($posted -gt 0) { [void]$proc.WaitForExit(15000) }
    if (-not $proc.HasExited) {
      Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
      [void]$proc.WaitForExit(5000)
      return [pscustomobject]@{ Clean = $false; Posted = $posted; ExitCode = -1; Forced = $true }
    }
  }
  $code = $null
  if ($proc.HasExited) { $code = $proc.ExitCode }
  $log = Read-TextShared $engine.Log
  $clean = ($posted -gt 0) -and ($code -eq 0) -and ($log -match 'engine shutting down') -and ($log -match 'clean exit after')
  return [pscustomobject]@{ Clean = $clean; Posted = $posted; ExitCode = $code; Forced = $false }
}

function Assert-CleanStop($engine, [string]$label) {
  $result = Stop-Engine $engine
  $script:activeEngine = $null
  Check ($label + ': WM_ENDSESSION reached the engine message window') ($result.Posted -gt 0) ("posted=$($result.Posted)")
  Check ($label + ': engine exited with code 0') ($result.ExitCode -eq 0) ("exit=$($result.ExitCode)")
  Check ($label + ': engine log shows a clean shutdown') ($result.Clean -eq $true) ("posted=$($result.Posted) exit=$($result.ExitCode)")
  return $result
}

function Write-InitialConfig([string]$clips, [string]$shots, [string]$recs) {
  $config = [ordered]@{
    config_version             = 13
    capture_mode               = 'window'
    game_title                 = ''
    window_id                  = $script:fixtureWindowId
    window_name                = $script:fixtureWindowName
    auto_game_capture          = $false
    game_only                  = $false
    start_buffering            = $false
    timeline_minutes           = 0
    timeline_everywhere        = $false
    timeline_windowed_games    = $false
    desktop_enabled            = $false
    mic_enabled                = $false
    audio_capture_mode         = 'desktop'
    audio_tracks               = 1
    separate_tracks            = $false
    notifications              = $false
    notification_sound         = $false
    notify_sound_while_recording = $false
    notify_over_fullscreen     = $false
    launch_on_startup          = $false
    run_as_admin               = $false
    start_minimized            = $true
    pause_on_lock              = $false
    pause_on_battery           = $false
    crash_recovery             = $false
    codec                      = 'h264'
    codec_auto_picked          = $true
    codec_h264_default_migrated = $true
    container                  = 'mp4'
    quality                    = 'standard'
    buffer_seconds             = 60
    capture_fps                = 30
    output_width               = 1280
    output_height              = 720
    recordings_budget_gb       = 0
    min_free_gb                = 1
    clips_dir                  = $clips
    screenshots_dir            = $shots
    recordings_dir             = $recs
  }
  Write-Utf8NoBom (Join-Path $script:dataRoot 'config.json') ($config | ConvertTo-Json -Depth 8)
  $ui = [ordered]@{
    welcomed = $true
    update = [ordered]@{ checked_ms = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() }
  }
  Write-Utf8NoBom (Join-Path $script:dataRoot 'ui.json') ($ui | ConvertTo-Json -Depth 4)
}

$exitCode = 0
try {
  # Private copy: built engine, runtime DLLs, muxer and encoder capability helpers beside it.
  New-Item -ItemType Directory -Force -Path $script:privateBin, $script:dataRoot, $script:foldersRoot | Out-Null
  Copy-Item -LiteralPath $engineSource -Destination $script:engineCopy -Force
  foreach ($dll in (Get-ChildItem -LiteralPath $runtimeBin -Filter '*.dll' -File)) {
    Copy-Item -LiteralPath $dll.FullName -Destination (Join-Path $script:privateBin $dll.Name) -Force
  }
  Copy-Item -LiteralPath $muxerSource -Destination (Join-Path $script:privateBin 'obs-ffmpeg-mux.exe') -Force
  foreach ($helper in @('obs-nvenc-test.exe', 'obs-qsv-test.exe', 'obs-amf-test.exe')) {
    $source = Join-Path $runtimeBin $helper
    if (Test-Path -LiteralPath $source -PathType Leaf) {
      Copy-Item -LiteralPath $source -Destination (Join-Path $script:privateBin $helper) -Force
    }
  }
  Write-Host ('storage folder probe: engine SHA256 ' + (Get-FileHashText $script:engineCopy))

  $initialClips = Join-Path $script:dataRoot 'clips'
  $initialShots = Join-Path $script:dataRoot 'screenshots'
  $initialRecs = Join-Path $script:dataRoot 'recordings'
  New-Item -ItemType Directory -Force -Path $initialClips, $initialShots, (Join-Path $initialRecs 'Recordings') | Out-Null

  $pngBytes = [Convert]::FromBase64String('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAusB9Wl2nZkAAAAASUVORK5CYII=')
  $oldClipBytes = [Text.Encoding]::UTF8.GetBytes('private probe old clip marker')
  $oldRecBytes = [Text.Encoding]::UTF8.GetBytes('private probe old recording marker')
  Add-Preserved (Join-Path $initialClips 'old-clip.mp4') $oldClipBytes
  Add-Preserved (Join-Path $initialShots 'old-shot.png') $pngBytes
  Add-Preserved (Join-Path $initialRecs 'Recordings\old-recording.mp4') $oldRecBytes

  Write-InitialConfig $initialClips $initialShots $initialRecs
  $initialDisk = Read-JsonFile (Join-Path $script:dataRoot 'config.json')
  Check 'initial config targets window mode and the fixture window id' (($null -ne $initialDisk) -and ([string]$initialDisk.capture_mode -eq 'window') -and ([string]$initialDisk.window_id -ceq $script:fixtureWindowId))
  if ($script:failures -gt 0) { throw 'initial private config check failed; aborting before starting the engine' }

  $engine = Start-Engine 'first'
  $hello = $engine.Hello
  $helloRootOk = [IO.Path]::GetFullPath([string]$hello.data_root).TrimEnd('\').Equals([IO.Path]::GetFullPath($script:dataRoot).TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)
  Check 'hello reports the private data root' $helloRootOk ([string]$hello.data_root)
  if (-not $helloRootOk) { throw 'hello.data_root mismatch; aborting before any mutation' }
  $caps = @($hello.capabilities)
  $capsOk = ($caps -contains 'config.set') -and ($caps -contains 'storage.usage') -and ($caps -contains 'app.pick_folder')
  Check 'hello advertises config.set, storage.usage and app.pick_folder' $capsOk
  if (-not $capsOk) { throw 'hello is missing required capabilities; aborting before any mutation' }

  $base = Check-ConfigAndDisk $engine 'baseline' $initialClips $initialShots $initialRecs
  Check 'baseline paths are inside the private run root' ((Path-Within $base.Config.clips_dir $script:runRoot) -and (Path-Within $base.Config.screenshots_dir $script:runRoot) -and (Path-Within $base.Config.recordings_dir $script:runRoot))
  Check-Directories 'baseline' @($initialClips, $initialShots, $initialRecs, (Join-Path $initialRecs 'Timeline'))
  Check-Usage $engine 'baseline' $initialClips $initialShots (Join-Path $initialRecs 'Timeline') 1 $oldClipBytes.Length 1 $pngBytes.Length 1 $oldRecBytes.Length | Out-Null
  Check-Preserved 'baseline'

  $uClips = 'clips ' + (Uni @(0x65B0, 0x5B58, 0x6863)) + ' cafe' + (Uni @(0x00E9)) + ' 1'
  $uRecs = 'recordings ' + (Uni @(0x9332, 0x97F3)) + ' cafe' + (Uni @(0x00E9)) + ' 2'
  $uShots = 'screenshots ' + (Uni @(0x622A, 0x56FE)) + ' r' + (Uni @(0x00E9)) + 'sum' + (Uni @(0x00E9)) + ' 3'
  $newClips = Join-Path $script:foldersRoot $uClips
  $newScreens = $newClips + '\Screenshots'
  $newRecs = Join-Path $script:foldersRoot $uRecs
  $newShots = Join-Path $script:foldersRoot $uShots
  Check 'Unicode targets stay inside the private run root' ((Path-Within $newClips $script:runRoot) -and (Path-Within $newRecs $script:runRoot) -and (Path-Within $newShots $script:runRoot))
  # Recordings target is an existing folder; clips and screenshots targets are new subfolders.
  New-Item -ItemType Directory -Force -Path $newRecs | Out-Null

  # 1. Clips patch: the UI sends clips_dir and the companion screenshots_dir together.
  $patch = @{ clips_dir = $newClips; screenshots_dir = $newScreens }
  $reply = Ask-Cmd $engine 'config.set' @{ patch = $patch }
  Check 'clips patch accepted' ($reply.ok -eq $true) ([string]$reply.error)
  Check-Paths 'clips patch reply' $reply.data $newClips $newScreens $initialRecs
  Check-ConfigAndDisk $engine 'clips patch' $newClips $newScreens $initialRecs | Out-Null
  Check-Directories 'clips patch' @($newClips, $newScreens, $initialRecs, (Join-Path $initialRecs 'Timeline'))
  Check-Usage $engine 'clips patch before new files' $newClips $newScreens (Join-Path $initialRecs 'Timeline') 0 0 0 0 1 $oldRecBytes.Length | Out-Null
  $newClipBytes = [Text.Encoding]::UTF8.GetBytes('private probe new clip marker')
  Add-Preserved (Join-Path $newClips 'new-clip.mp4') $newClipBytes
  Add-Preserved (Join-Path $newScreens 'new-shot.png') $pngBytes
  Check-Usage $engine 'clips patch after new files' $newClips $newScreens (Join-Path $initialRecs 'Timeline') 1 $newClipBytes.Length 1 $pngBytes.Length 1 $oldRecBytes.Length | Out-Null
  Check-Preserved 'clips patch'

  # 2. Recordings patch: explicit override, separate from clips.
  $reply = Ask-Cmd $engine 'config.set' @{ patch = @{ recordings_dir = $newRecs } }
  Check 'recordings patch accepted' ($reply.ok -eq $true) ([string]$reply.error)
  Check-Paths 'recordings patch reply' $reply.data $newClips $newScreens $newRecs
  Check-ConfigAndDisk $engine 'recordings patch' $newClips $newScreens $newRecs | Out-Null
  Check-Directories 'recordings patch' @($newRecs, (Join-Path $newRecs 'Timeline'))
  $newRecBytes = [Text.Encoding]::UTF8.GetBytes('private probe new recording marker')
  Add-Preserved (Join-Path $newRecs 'Recordings\new-recording.mp4') $newRecBytes
  Check-Usage $engine 'recordings patch' $newClips $newScreens (Join-Path $newRecs 'Timeline') 1 $newClipBytes.Length 1 $pngBytes.Length 1 $newRecBytes.Length | Out-Null
  Check-Preserved 'recordings patch'

  # 3. Screenshots patch: independent folder, new Unicode subfolder.
  $reply = Ask-Cmd $engine 'config.set' @{ patch = @{ screenshots_dir = $newShots } }
  Check 'screenshots patch accepted' ($reply.ok -eq $true) ([string]$reply.error)
  Check-Paths 'screenshots patch reply' $reply.data $newClips $newShots $newRecs
  Check-ConfigAndDisk $engine 'screenshots patch' $newClips $newShots $newRecs | Out-Null
  Check-Directories 'screenshots patch' @($newShots, $newRecs, (Join-Path $newRecs 'Timeline'))
  Check-Usage $engine 'screenshots patch before new files' $newClips $newShots (Join-Path $newRecs 'Timeline') 1 $newClipBytes.Length 0 0 1 $newRecBytes.Length | Out-Null
  $newShotBytes = $pngBytes
  Add-Preserved (Join-Path $newShots 'new-shot.png') $newShotBytes
  Check-Usage $engine 'screenshots patch after new files' $newClips $newShots (Join-Path $newRecs 'Timeline') 1 $newClipBytes.Length 1 $newShotBytes.Length 1 $newRecBytes.Length | Out-Null
  Check-Preserved 'screenshots patch'

  # Rejected config.set: a patch that also carries folder changes must leave all state unchanged.
  $beforeCfg = Get-Config $engine
  $beforePaths = Get-ConfigPaths $beforeCfg
  $beforeDiskHash = Get-FileHashText (Join-Path $script:dataRoot 'config.json')
  $beforeUsage = Get-Usage $engine
  $refusedClips = Join-Path $script:foldersRoot 'refused-clips'
  $refusedShots = Join-Path $script:foldersRoot 'refused-shots'
  $refusedRecs = Join-Path $script:foldersRoot 'refused-recordings'
  $fiveApps = @()
  for ($i = 1; $i -le 5; $i++) {
    $fiveApps += @{ window = ('test:probe' + $i + '.exe:Probe ' + $i); exe = ('probe' + $i + '.exe'); title = ('Probe ' + $i); kind = ''; track = 2; volume = 1.0; muted = $false }
  }
  $badPatch = @{
    clips_dir = $refusedClips
    screenshots_dir = $refusedShots
    recordings_dir = $refusedRecs
    audio_apps = $fiveApps
  }
  $reply = Ask-Cmd $engine 'config.set' @{ patch = $badPatch }
  Check 'rejected patch is refused' (($reply.ok -eq $false) -and -not [string]::IsNullOrEmpty([string]$reply.error)) ([string]$reply.error)
  $afterCfg = Get-Config $engine
  $afterPaths = Get-ConfigPaths $afterCfg
  Check 'rejected patch leaves all three paths unchanged' (($beforePaths.clips_dir -ceq $afterPaths.clips_dir) -and ($beforePaths.screenshots_dir -ceq $afterPaths.screenshots_dir) -and ($beforePaths.recordings_dir -ceq $afterPaths.recordings_dir))
  Check 'rejected patch leaves config.json unchanged' ((Get-FileHashText (Join-Path $script:dataRoot 'config.json')) -eq $beforeDiskHash)
  $afterUsage = Get-Usage $engine
  Check 'rejected patch leaves storage.usage unchanged' (([string]$afterUsage.clips_dir -ceq [string]$beforeUsage.clips_dir) -and ([string]$afterUsage.screenshots_dir -ceq [string]$beforeUsage.screenshots_dir) -and ([string]$afterUsage.sessions_root -ceq [string]$beforeUsage.sessions_root) -and ([int]$afterUsage.clips_count -eq [int]$beforeUsage.clips_count) -and ([int64]$afterUsage.clips_bytes -eq [int64]$beforeUsage.clips_bytes) -and ([int]$afterUsage.screenshots_count -eq [int]$beforeUsage.screenshots_count) -and ([int64]$afterUsage.screenshots_bytes -eq [int64]$beforeUsage.screenshots_bytes) -and ([int]$afterUsage.recordings_count -eq [int]$beforeUsage.recordings_count) -and ([int64]$afterUsage.recordings_bytes -eq [int64]$beforeUsage.recordings_bytes))
  Check 'rejected patch does not create its target folders' (-not (Test-Path -LiteralPath $refusedClips) -and -not (Test-Path -LiteralPath $refusedShots) -and -not (Test-Path -LiteralPath $refusedRecs))
  $status = Get-Status $engine
  Check 'rejected patch keeps buffering off' ($status.buffering -eq $false -and [string]$status.buffer_state -eq 'off')
  Check-Safety 'rejected patch' $afterCfg $status
  Check-Preserved 'rejected patch'

  # Clean shutdown and restart on the same private data root.
  Assert-CleanStop $engine 'first run' | Out-Null
  $engine = $null
  $engine = Start-Engine 'restart'
  $restartRootOk = [IO.Path]::GetFullPath([string]$engine.Hello.data_root).TrimEnd('\').Equals([IO.Path]::GetFullPath($script:dataRoot).TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)
  Check 'restart reports the same private data root' $restartRootOk ([string]$engine.Hello.data_root)
  if (-not $restartRootOk) { throw 'restart hello.data_root mismatch; aborting before any mutation' }
  Check-ConfigAndDisk $engine 'restart' $newClips $newShots $newRecs | Out-Null
  Check-Directories 'restart' @($newClips, $newShots, $newRecs, (Join-Path $newRecs 'Timeline'))
  Check-Usage $engine 'restart' $newClips $newShots (Join-Path $newRecs 'Timeline') 1 $newClipBytes.Length 1 $newShotBytes.Length 1 $newRecBytes.Length | Out-Null
  Check-Preserved 'restart'

  if ($InteractivePicker) {
    Write-Host ''
    Write-Host 'Interactive picker flow (explicitly requested):'
    Write-Host '  The real native folder dialog opens through the isolated engine. Use the dialog yourself.'
    Write-Host '  No automatic OS input is sent.'
    $cancelCfg = Get-Config $engine
    $cancelPaths = Get-ConfigPaths $cancelCfg
    $cancelDiskHash = Get-FileHashText (Join-Path $script:dataRoot 'config.json')
    $cancelUsage = Get-Usage $engine
    Write-Host '  Step 1: press Cancel in the folder dialog.'
    $reply = Ask-Cmd $engine 'app.pick_folder' @{ title = 'Storage probe: press Cancel'; start = $newClips } 600000
    Check 'picker cancel returned ok' ($reply.ok -eq $true) ([string]$reply.error)
    $cancelPath = if ($reply.ok -and (Has-Prop $reply.data 'path')) { [string]$reply.data.path } else { $null }
    Check 'picker cancel returned an empty path' ($cancelPath -ceq '') ([string]$cancelPath)
    $afterCancel = Get-Config $engine
    $afterCancelPaths = Get-ConfigPaths $afterCancel
    Check 'picker cancel leaves config paths unchanged' (($cancelPaths.clips_dir -ceq $afterCancelPaths.clips_dir) -and ($cancelPaths.screenshots_dir -ceq $afterCancelPaths.screenshots_dir) -and ($cancelPaths.recordings_dir -ceq $afterCancelPaths.recordings_dir))
    Check 'picker cancel leaves config.json unchanged' ((Get-FileHashText (Join-Path $script:dataRoot 'config.json')) -eq $cancelDiskHash)
    $afterCancelUsage = Get-Usage $engine
    Check 'picker cancel leaves storage.usage paths and counts unchanged' (([string]$afterCancelUsage.clips_dir -ceq [string]$cancelUsage.clips_dir) -and ([string]$afterCancelUsage.screenshots_dir -ceq [string]$cancelUsage.screenshots_dir) -and ([string]$afterCancelUsage.sessions_root -ceq [string]$cancelUsage.sessions_root) -and ([int]$afterCancelUsage.clips_count -eq [int]$cancelUsage.clips_count) -and ([int64]$afterCancelUsage.clips_bytes -eq [int64]$cancelUsage.clips_bytes) -and ([int]$afterCancelUsage.screenshots_count -eq [int]$cancelUsage.screenshots_count) -and ([int64]$afterCancelUsage.screenshots_bytes -eq [int64]$cancelUsage.screenshots_bytes) -and ([int]$afterCancelUsage.recordings_count -eq [int]$cancelUsage.recordings_count) -and ([int64]$afterCancelUsage.recordings_bytes -eq [int64]$cancelUsage.recordings_bytes))

    $interactiveName = 'interactive ' + (Uni @(0x9078, 0x629E)) + ' 4'
    $interactiveTarget = Join-Path $script:foldersRoot $interactiveName
    New-Item -ItemType Directory -Force -Path $interactiveTarget | Out-Null
    Write-Host ('  Step 2: choose this private folder in the dialog: ' + $interactiveTarget)
    $reply = Ask-Cmd $engine 'app.pick_folder' @{ title = 'Storage probe: choose the private target'; start = $script:foldersRoot } 600000
    Check 'picker selection returned ok' ($reply.ok -eq $true) ([string]$reply.error)
    $picked = if ($reply.ok -and (Has-Prop $reply.data 'path')) { [string]$reply.data.path } else { '' }
    $pickedExact = $false
    if ($picked -ne '') {
      try {
        $pickedExact = [IO.Path]::GetFullPath($picked).TrimEnd('\').Equals([IO.Path]::GetFullPath($interactiveTarget).TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)
      } catch { $pickedExact = $false }
    }
    Check 'picker selection returned the requested private folder' $pickedExact ([string]$picked)
    if ($pickedExact) {
      # Mimic ui_settings.cpp: Clips sets screenshots_dir to <chosen>\Screenshots.
      $pickedShots = $picked + '\Screenshots'
      $reply = Ask-Cmd $engine 'config.set' @{ patch = @{ clips_dir = $picked; screenshots_dir = $pickedShots } }
      Check 'picked clips patch accepted' ($reply.ok -eq $true) ([string]$reply.error)
      Check-ConfigAndDisk $engine 'picked clips patch' $picked $pickedShots $newRecs | Out-Null
      Check-Usage $engine 'picked clips patch' $picked $pickedShots (Join-Path $newRecs 'Timeline') 0 0 0 0 1 $newRecBytes.Length | Out-Null
      Check-Preserved 'picked clips patch'
    }
  }

  Assert-CleanStop $engine 'final run' | Out-Null
  $engine = $null
  Check-Preserved 'final shutdown'
  Write-Host ('storage folder probe: ' + $script:checks + ' checks, ' + $script:failures + ' failures')
  if ($script:failures -gt 0) { $exitCode = 1 }
} catch {
  $script:failures++
  Write-Host ('FAIL unexpected: ' + (Safe-Text $_.Exception.Message))
  $exitCode = 1
} finally {
  if ($script:activeEngine) {
    try {
      $result = Stop-Engine $script:activeEngine
      if (-not $result.Clean) { Write-Host ('cleanup: engine stopped with posted=' + $result.Posted + ' exit=' + $result.ExitCode + ' forced=' + $result.Forced) }
    } catch { Write-Host ('cleanup: could not stop private engine: ' + (Safe-Text $_.Exception.Message)) }
    $script:activeEngine = $null
  }
  $validatedRunRoot = Get-ValidatedPrivateRunRoot
  if (-not $validatedRunRoot) {
    Write-Host 'cleanup: refusing recursive cleanup because the private run root failed validation'
  } elseif ($KeepData -or $script:failures -gt 0) {
    Write-Host ('private probe data kept at ' + $validatedRunRoot)
  } else {
    Remove-Item -LiteralPath $validatedRunRoot -Recurse -Force -ErrorAction SilentlyContinue
  }
}
exit $exitCode
