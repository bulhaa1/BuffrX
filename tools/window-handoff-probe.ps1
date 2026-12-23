# Decoded proof that a window switch records the new window: two present loops with the same title and class but
# different programs and pictures (A is grey with a frame counter, B cycles colours over a half blue), on a private
# engine. Clips, the screenshot and a new recording are decoded after each switch.
#
#   powershell -File tools\window-handoff-probe.ps1 -Ffmpeg <path to ffmpeg.exe>
#
# Privacy: sound is off, auto capture is off, and the engine stops if the capture ever falls back to the display.
param(
  [Parameter(Mandatory = $true)][string]$Ffmpeg,
  [string]$Engine = 'build\buffrx-engine.exe',
  [string]$Loop = 'build\buffrx-present-loop.exe',
  [switch]$Keep
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

Add-Type -TypeDefinition @'
using System; using System.IO; using System.IO.Pipes; using System.Text; using System.Threading.Tasks;
public static class HandoffAsk {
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
            var body = Encoding.UTF8.GetBytes(payload);
            pipe.Write(BitConverter.GetBytes((uint)body.Length), 0, 4); pipe.Write(body, 0, body.Length); pipe.Flush();
            var reply = Task.Run(() => Read(pipe));
            if (!reply.Wait(ms)) return "{\"ok\":false,\"error\":\"no reply in time\"}";
            return reply.Result;
        }
    }
}
'@
Add-Type -Namespace Handoff -Name Win -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
public delegate bool EnumProc(IntPtr h, IntPtr l);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
[DllImport("user32.dll")] public static extern IntPtr SendMessageTimeout(IntPtr h, uint m, IntPtr w, IntPtr l, uint f, uint t, out IntPtr r);
'@

$script:failures = 0
function Check([string]$what, [bool]$ok, [string]$detail = '') {
  $suffix = if ($detail) { '  ' + $detail } else { '' }
  if ($ok) { Write-Host ('  ok   ' + $what + $suffix) } else { Write-Host ('  FAIL ' + $what + $suffix) -ForegroundColor Red; $script:failures++ }
}
function Ask([string]$command, $arguments = @{}) {
  $json = $arguments | ConvertTo-Json -Depth 8 -Compress
  ([HandoffAsk]::Ask($script:pipe, '{"id":1,"cmd":"' + $command + '","args":' + $json + '}', 60000)) | ConvertFrom-Json
}
function Wait-Until([scriptblock]$condition, [int]$seconds = 30) {
  for ($i = 0; $i -lt $seconds * 4; $i++) { if (& $condition) { return $true }; Start-Sleep -Milliseconds 250 }
  return $false
}
function Never-Display { if ((Ask 'status.get').data.capture.display_fallback) { throw 'the capture fell back to the display: stopping before anything is kept' } }
# Which window one decoded frame shows: A is grey, B's red and green add to about 255.
function Shows([string]$file, [switch]$Video) {
  $raw = Join-Path $script:dataRoot 'frame.rgb'
  $native = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
  $seek = if ($Video) { @('-sseof', '-0.5') } else { @() }
  $null = (& $Ffmpeg -hide_banner -loglevel error -y @seek -i $file -frames:v 1 -vf 'crop=iw/2:ih/2,scale=1:1:flags=area' -f rawvideo -pix_fmt rgb24 $raw 2>&1)
  $ErrorActionPreference = $native
  $p = [IO.File]::ReadAllBytes($raw)
  $script:pixel = "rgb=$($p[0]),$($p[1]),$($p[2])"
  if (($p[0] + $p[1]) -gt 190 -and $p[2] -gt 90) { return 'B' }
  if ([math]::Abs($p[0] - $p[1]) -lt 25 -and $p[0] -lt 130) { return 'A' }
  return '?'
}
function Files([string]$filter) { @(Get-ChildItem -LiteralPath $script:clips -Recurse -File -Filter $filter | Where-Object { $_.Name -notmatch '\.part' -and $_.FullName -notmatch '\\Timeline\\' }) }
function New-File([string]$filter, [string[]]$before) {
  $script:fresh = $null
  $null = Wait-Until { $script:fresh = @(Files $filter | Where-Object { $before -notcontains $_.FullName }) | Select-Object -First 1; [bool]$script:fresh } 30
  Start-Sleep -Seconds 1
  $script:fresh
}

$bin = Join-Path $repo 'work\audio-spare-runtime\bin\64bit'
if (-not (Test-Path -LiteralPath (Join-Path $bin 'obs.dll'))) {
  New-Item -ItemType Directory -Force $bin | Out-Null
  Copy-Item -Path (Join-Path $repo 'runtime\bin\64bit\*') -Destination $bin -Recurse -Force
}
Copy-Item -LiteralPath (Join-Path $repo $Engine) -Destination (Join-Path $bin 'buffrx-engine.exe') -Force
$engineExe = Join-Path $bin 'buffrx-engine.exe'
Copy-Item -LiteralPath (Join-Path $repo $Loop) -Destination (Join-Path $bin 'handoff-a.exe') -Force
Copy-Item -LiteralPath (Join-Path $repo $Loop) -Destination (Join-Path $bin 'handoff-b.exe') -Force

$script:dataRoot = Join-Path $env:TEMP ('buffrx-handoff-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
$script:clips = Join-Path $script:dataRoot 'clips'
New-Item -ItemType Directory -Force $script:clips | Out-Null
$script:pipe = 'buffrx-handoff-' + [guid]::NewGuid().ToString('N').Substring(0, 6)
$started = @(); $e = $null
try {
  $started += Start-Process -FilePath (Join-Path $bin 'handoff-a.exe') -ArgumentList '--seconds', '300', '--probe', '1', '--width', '640', '--height', '360' -WorkingDirectory $bin -PassThru
  $started += Start-Process -FilePath (Join-Path $bin 'handoff-b.exe') -ArgumentList '--seconds', '300', '--width', '640', '--height', '360' -WorkingDirectory $bin -PassThru
  $a = 'BuffrX present loop:BuffrX.PresentLoop:handoff-a.exe'
  $b = 'BuffrX present loop:BuffrX.PresentLoop:handoff-b.exe'
  $config = [ordered]@{
    config_version = 15; codec_auto_picked = $true; start_buffering = $false; auto_game_capture = $false
    notifications = $false; notification_sound = $false; desktop_enabled = $false; mic_enabled = $false
    capture_mode = 'window'; window_id = $a; window_name = 'handoff a'; capture_cursor = $false; screenshot_clipboard = $false
    capture_fps = 30; codec = 'h264'; container = 'mp4'; buffer_seconds = 30; keyframe_seconds = 1; timeline_minutes = 0
    clips_dir = ($script:clips -replace '\\', '/'); screenshots_dir = (($script:clips + '\Screenshots') -replace '\\', '/')
    hotkey_save = ''; hotkey_quick = ''; hotkey_screenshot = ''; hotkey_record = ''; hotkey_toggle_ui = ''; hotkey_view_clip = ''; hotkey_marker = ''
  }
  Set-Content -LiteralPath (Join-Path $script:dataRoot 'config.json') -NoNewline -Value ($config | ConvertTo-Json -Depth 8 -Compress)
  Start-Sleep -Seconds 2
  $env:BUFFRX_DATA_ROOT = $script:dataRoot; $env:BUFFRX_PIPE = $script:pipe; $env:BUFFRX_RUNTIME_ROOT = (Join-Path $repo 'runtime')
  $env:WEBVIEW2_USER_DATA_FOLDER = (Join-Path $script:dataRoot 'webview')
  $e = Start-Process -FilePath $engineExe -WorkingDirectory $bin -PassThru -WindowStyle Hidden
  $started += $e
  foreach ($name in 'BUFFRX_DATA_ROOT', 'BUFFRX_PIPE', 'BUFFRX_RUNTIME_ROOT', 'WEBVIEW2_USER_DATA_FOLDER') { Remove-Item ('Env:' + $name) -ErrorAction SilentlyContinue }
  if (-not (Wait-Until { try { [bool](Ask 'status.get').ok } catch { $false } } 30)) { throw 'no engine' }
  $ids = @((Ask 'sources.windows').data | ForEach-Object { [string]$_.id })
  Check 'both windows are listed, told apart by program' (($ids -contains $a) -and ($ids -contains $b))
  if (-not (($ids -contains $a) -and ($ids -contains $b))) { throw 'a test window is missing' }

  $null = Ask 'buffer.start'
  Start-Sleep -Seconds 7
  Never-Display
  $before = @(Files '*.mp4' | ForEach-Object { $_.FullName })
  $null = Ask 'buffer.save' @{ seconds = 4 }
  $clip = New-File '*.mp4' $before
  Check 'the first clip shows window A' ($clip -and (Shows $clip.FullName -Video) -eq 'A') $script:pixel

  $null = Ask 'capture.set' @{ mode = 'window'; window_id = $b; window_name = 'handoff b' }
  Start-Sleep -Seconds 1
  $before = @(Files '*.png' | ForEach-Object { $_.FullName })
  # A screenshot may be refused while the new window has no frame yet; it must never show the old window.
  $refused = @(); $took = $null
  $null = Wait-Until {
    $script:took = Ask 'screenshot.take'
    if (-not $script:took.ok) { $script:refusal = [string]$script:took.error }
    [bool]$script:took.ok
  } 15
  if ($script:refusal) { Write-Host ('  note screenshot refused first: ' + $script:refusal) }
  $shot = New-File '*.png' $before
  $script:pixel = 'no screenshot file'
  Check 'a screenshot after the switch shows window B' ($shot -and (Shows $shot.FullName) -eq 'B') $script:pixel
  Start-Sleep -Seconds 6
  Never-Display
  $before = @(Files '*.mp4' | ForEach-Object { $_.FullName })
  $null = Ask 'buffer.save' @{ seconds = 4 }
  $clip = New-File '*.mp4' $before
  Check 'a clip after the switch shows window B' ($clip -and (Shows $clip.FullName -Video) -eq 'B') $script:pixel

  $null = Ask 'capture.set' @{ mode = 'window'; window_id = $a; window_name = 'handoff a' }
  $before = @(Files '*.mp4' | ForEach-Object { $_.FullName })
  $null = Ask 'recording.start'
  Start-Sleep -Seconds 6
  $null = Ask 'recording.stop'
  $rec = New-File '*.mp4' $before
  Start-Sleep -Seconds 2
  Check 'a recording started right after switching back shows window A' ($rec -and (Shows $rec.FullName -Video) -eq 'A') $script:pixel
  Never-Display
} finally {
  if ($e -and -not $e.HasExited) {
    try { $null = Ask 'buffer.stop' } catch { }
    $target = [uint32]$e.Id
    [Handoff.Win]::EnumWindows({ param($h, $l) $p = [uint32]0; [void][Handoff.Win]::GetWindowThreadProcessId($h, [ref]$p); if ($p -eq $target) { $r = [IntPtr]::Zero; [void][Handoff.Win]::SendMessageTimeout($h, 0x0016, [IntPtr]1, [IntPtr]::Zero, 2, 3000, [ref]$r) }; $true }, [IntPtr]::Zero) | Out-Null
    $null = $e.WaitForExit(15000)
  }
  foreach ($process in $started) { try { if (-not $process.HasExited) { $process.Kill() } } catch { } }
  if ($Keep) { Write-Host "data kept at $($script:dataRoot)" } else { Remove-Item -LiteralPath $script:dataRoot -Recurse -Force -ErrorAction SilentlyContinue }
}
if ($script:failures -gt 0) { Write-Host ('window handoff probe: ' + $script:failures + ' check(s) failed'); exit 1 }
Write-Host 'window handoff probe: all checks passed'
