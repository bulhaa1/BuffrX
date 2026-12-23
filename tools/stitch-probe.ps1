# Live proof of the stitched all-displays capture (capture_all_displays) on a PC with any number of screens.
# A private engine on its own data root and pipe runs with BUFFRX_TEST_FAKE_DISPLAYS: the engine lays out the screens listed in a
# file and fills each tile with a SOLID COLOUR instead of capturing a screen, so the nested scene, the canvas plan, the encoder cap,
# HDR, the hotplug rebuild and the retry of a left-out screen all run for real while nothing of the owner's desktop is captured.
#   powershell -File tools\stitch-probe.ps1 [-Scenarios layout,h264-cap,x264,hdr,hotplug,idle,single]
# 'single' is the one scenario that captures a real screen (the plain display source a one-screen desk falls back to), for a few
# seconds, in memory only: no clip, no screenshot, nothing written. Leave it out of the list to keep the probe screen-free.
# Run it from a build that has the hook: build\buffrx-engine.exe is copied, the owner's engine is never touched.
param([string[]]$Scenarios = @('layout', 'h264-cap', 'x264', 'hdr', 'hotplug', 'idle', 'single'), [string]$EnginePath = '')

Add-Type -AssemblyName System.Drawing
$Scenarios = @($Scenarios | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$repo = Split-Path -Parent $PSScriptRoot
$run = Join-Path $repo ('work\stitch-probe\run-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
$bin = Join-Path $run 'bin'
New-Item -ItemType Directory -Force -Path $bin | Out-Null
Copy-Item $(if ($EnginePath) { $EnginePath } else { Join-Path $repo 'build\buffrx-engine.exe' }) (Join-Path $bin 'buffrx-engine.exe') -Force
Get-ChildItem (Join-Path $repo 'runtime\bin\64bit\*.dll') | Copy-Item -Destination $bin -Force
Get-ChildItem (Join-Path $repo 'build\obs-*.exe') | Copy-Item -Destination $bin -Force   # the muxer: without it a clip cannot be written
$script:failures = 0
$script:started = New-Object System.Collections.Generic.List[int]
function Check([bool]$ok, [string]$text) { if (-not $ok) { $script:failures++ }; '{0} {1}' -f $(if ($ok) { 'ok  ' } else { 'FAIL' }), $text }

function Ask([string]$cmd, [string]$json = '{}') { & (Join-Path $repo 'tools\engine-ask.ps1') $cmd $json 2>&1 | Out-String }
function Status() { try { (Ask 'status.get' | ConvertFrom-Json).data } catch { $null } }
function Stop-Engine([int]$id) {
  # A clean end: WM_ENDSESSION to the windows of this PID only.
  Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public static class StitchProbeEnd {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static int Send(uint target) { int n = 0;
    EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == target && PostMessage(h, 0x0016, new IntPtr(1), IntPtr.Zero)) n++; return true; }, IntPtr.Zero);
    return n; }
}
"@ -ErrorAction SilentlyContinue
  try { $null = [StitchProbeEnd]::Send([uint32]$id) } catch {}
  for ($i = 0; $i -lt 20 -and (Get-Process -Id $id -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Milliseconds 500 }
  Stop-Process -Id $id -Force -ErrorAction SilentlyContinue
}

# What the layout rules say, computed here independently of the engine: each screen scaled to the tallest height, side by side,
# then the whole picture fitted inside the canvas and centred. Returns the centre of each tile in canvas pixels.
function Expected-Centres($screens, [int]$canvasW, [int]$canvasH) {
  $tall = ($screens | ForEach-Object { $_.H } | Measure-Object -Maximum).Maximum
  $widths = $screens | ForEach-Object { [math]::Round($_.W * $tall / $_.H) }
  $total = ($widths | Measure-Object -Sum).Sum
  $s = [math]::Min($canvasW / $total, $canvasH / $tall)
  $left = ($canvasW - $total * $s) / 2; $top = ($canvasH - $tall * $s) / 2
  $x = 0.0; $out = @()
  for ($i = 0; $i -lt $screens.Count; $i++) {
    $out += [pscustomobject]@{ X = [int]($left + ($x + $widths[$i] / 2) * $s); Y = [int]($top + $tall * $s / 2) }
    $x += $widths[$i]
  }
  $out
}
# Which of red, green, blue, yellow or grey a pixel is (a solid colour that went through the GPU and a PNG).
function Colour-Name([System.Drawing.Color]$c) {
  if ($c.R -gt 200 -and $c.G -lt 60 -and $c.B -lt 60) { return 'red' }
  if ($c.G -gt 200 -and $c.R -lt 60 -and $c.B -lt 60) { return 'green' }
  if ($c.B -gt 200 -and $c.R -lt 60 -and $c.G -lt 60) { return 'blue' }
  if ($c.R -gt 200 -and $c.G -gt 200 -and $c.B -lt 60) { return 'yellow' }
  if ([math]::Abs($c.R - 128) -lt 25 -and [math]::Abs($c.G - 128) -lt 25 -and [math]::Abs($c.B - 128) -lt 25) { return 'grey' }
  return ('rgb({0},{1},{2})' -f $c.R, $c.G, $c.B)
}
# The colour of a lossy picture (a JPEG thumbnail, an HDR clip tone-mapped to SDR): the channel that clearly leads.
function Dominant-Name([System.Drawing.Color]$c) {
  $hi = 60
  if ($c.R -gt $c.G + $hi -and $c.R -gt $c.B + $hi) { return 'red' }
  if ($c.G -gt $c.R + $hi -and $c.G -gt $c.B + $hi) { return 'green' }
  if ($c.B -gt $c.R + $hi -and $c.B -gt $c.G + $hi) { return 'blue' }
  if ($c.R -gt $c.B + $hi -and $c.G -gt $c.B + $hi) { return 'yellow' }
  if ([math]::Abs($c.R - $c.G) -lt 40 -and [math]::Abs($c.G - $c.B) -lt 40 -and $c.R -gt 60) { return 'grey' }
  return ('rgb({0},{1},{2})' -f $c.R, $c.G, $c.B)
}
$palette = @('red', 'green', 'blue', 'yellow', 'grey')

function Start-Engine([string]$name, [hashtable]$config, [string[]]$displayLines) {
  $script:data = Join-Path $run "$name\data"
  New-Item -ItemType Directory -Force -Path "$data\logs", "$data\clips", "$data\screenshots" | Out-Null
  $script:displaysFile = Join-Path $run "$name\displays.txt"
  $script:failFile = Join-Path $run "$name\fail.txt"
  Set-Content $displaysFile $displayLines -Encoding ASCII
  Set-Content $failFile '' -Encoding ASCII
  $base = @{ config_version = 7; start_buffering = $false; auto_game_capture = $false; game_only = $false; timeline_minutes = 0
             capture_mode = 'display'; capture_all_displays = $true; desktop_enabled = $false; mic_enabled = $false; codec_auto_picked = $true
             buffer_seconds = 30; capture_fps = 30
             clips_dir = ("$data\clips" -replace '\\', '/'); screenshots_dir = ("$data\screenshots" -replace '\\', '/') }
  foreach ($k in $config.Keys) { $base[$k] = $config[$k] }
  $base | ConvertTo-Json -Compress | Set-Content (Join-Path $data 'config.json') -Encoding UTF8 -NoNewline
  $pipe = 'buffrx-st-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
  $env:BUFFRX_DATA_ROOT = $data; $env:BUFFRX_PIPE = $pipe; $env:BUFFRX_RUNTIME_ROOT = Join-Path $repo 'runtime'
  $env:BUFFRX_TEST_FAKE_DISPLAYS = $displaysFile; $env:BUFFRX_TEST_STITCH_FAIL_FILE = $failFile; $env:BUFFRX_WEB_ROOT = Join-Path $repo 'ui\dist'; $env:BUFFRX_WEBVIEW_DEBUG_PORT = '9341'
  $e = Start-Process -FilePath (Join-Path $bin 'buffrx-engine.exe') -WorkingDirectory $bin -PassThru -WindowStyle Minimized
  $script:started.Add($e.Id)
  $ready = $false; for ($i = 0; $i -lt 40 -and -not $ready; $i++) { Start-Sleep -Milliseconds 500; $ready = (Ask 'hello') -match '"ok":true' }
  if (-not $ready) { Check $false "$name private engine did not answer"; Stop-Engine $e.Id; return $null }
  return $e
}
function Log-Text() { $f = Get-ChildItem $data -Recurse -Filter 'engine.log' -ErrorAction SilentlyContinue | Select-Object -First 1; if ($f) { Get-Content $f.FullName -Raw } else { '' } }
function Wait-Ready([int]$seconds = 25) {
  $sw = [Diagnostics.Stopwatch]::StartNew()
  while ($sw.Elapsed.TotalSeconds -lt $seconds) { $s = Status; if ($s -and $s.capture_ready) { return $true }; Start-Sleep -Milliseconds 400 }
  return $false
}
function Last-Canvas() {
  $m = [regex]::Matches((Log-Text), 'combined display scene: \d+ displays, canvas (\d+)x(\d+)')
  if ($m.Count -eq 0) { return $null }
  [pscustomobject]@{ W = [int]$m[$m.Count - 1].Groups[1].Value; H = [int]$m[$m.Count - 1].Groups[2].Value; Count = $m.Count }
}
function Shot() {
  $r = Ask 'screenshot.take' '{"format":"png"}' | ConvertFrom-Json
  if (-not $r.ok) { return $null }
  Start-Sleep -Milliseconds 400
  $r.data.file
}
function Check-Colours($screens, [string]$label) {
  $file = Shot
  if (-not $file) { Check $false "$label screenshot failed"; return }
  $bmp = New-Object System.Drawing.Bitmap $file
  try {
    $centres = Expected-Centres $screens $bmp.Width $bmp.Height
    for ($i = 0; $i -lt $screens.Count; $i++) {
      $got = Colour-Name $bmp.GetPixel([math]::Min($centres[$i].X, $bmp.Width - 1), [math]::Min($centres[$i].Y, $bmp.Height - 1))
      Check ($got -eq $palette[$i % 5]) ("$label tile {0} at ({1},{2}) of {3}x{4} is {5} (want {6})" -f ($i + 1), $centres[$i].X, $centres[$i].Y, $bmp.Width, $bmp.Height, $got, $palette[$i % 5])
    }
  } finally { $bmp.Dispose() }
  return
}
# The thumbnail the panel draws for a clip: the whole stitched picture, not squashed, with every tile where it belongs.
function Check-Thumbnail($clip, $screens, $canvas, [string]$label) {
  $reply = Ask 'clips.thumbnail' (@{ file = $clip.FullName } | ConvertTo-Json -Compress) | ConvertFrom-Json
  $file = if ($reply.ok) { $reply.data.thumbnail } else { '' }
  if (-not $file -or -not (Test-Path $file)) { Check $false "$label the clip has a thumbnail ($($reply.error))"; return }
  $bmp = New-Object System.Drawing.Bitmap $file
  try {
    $aspect = $bmp.Width / $bmp.Height; $want = $canvas.W / $canvas.H
    Check ([math]::Abs($aspect / $want - 1) -lt 0.03) ("$label thumbnail {0}x{1} keeps the picture's shape ({2:n2}:1, canvas {3:n2}:1)" -f $bmp.Width, $bmp.Height, $aspect, $want)
    $centres = Expected-Centres $screens $bmp.Width $bmp.Height
    for ($i = 0; $i -lt $screens.Count; $i++) {
      $got = Dominant-Name $bmp.GetPixel([math]::Min($centres[$i].X, $bmp.Width - 1), [math]::Min($centres[$i].Y, $bmp.Height - 1))
      Check ($got -eq $palette[$i % 5]) ("$label thumbnail tile {0} is {1} (want {2})" -f ($i + 1), $got, $palette[$i % 5])
    }
  } finally { $bmp.Dispose() }
}
function Save-Clip() {
  $before = @(Get-ChildItem "$data\clips" -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue | Where-Object { $_.Name -notmatch '\.part\.' }).Count
  $null = Ask 'buffer.save'
  for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Milliseconds 500; $now = @(Get-ChildItem "$data\clips" -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue | Where-Object { $_.Name -notmatch '\.part\.' }); if ($now.Count -gt $before) { Start-Sleep -Milliseconds 800; return ($now | Sort-Object LastWriteTime -Descending | Select-Object -First 1) } }
  return $null
}
function Clip-Info($clip) {
  $o = & (Join-Path $bin 'buffrx-engine.exe') --media-info $clip.FullName 2>$null | Out-String
  try { $o.Trim() | ConvertFrom-Json } catch { $null }
}
# One expression run in the clip page over the WebView2 DevTools port (BUFFRX_WEBVIEW_DEBUG_PORT); returns its string value.
function Cdp-Eval([int]$port, [string]$expression) {
  $targets = Invoke-RestMethod "http://127.0.0.1:$port/json" -TimeoutSec 5
  $page = $targets | Where-Object { $_.type -eq 'page' -and $_.webSocketDebuggerUrl } | Select-Object -First 1
  if (-not $page) { return $null }
  $ws = New-Object System.Net.WebSockets.ClientWebSocket
  $null = $ws.ConnectAsync([Uri]$page.webSocketDebuggerUrl, [Threading.CancellationToken]::None).Wait(5000)
  $msg = @{ id = 1; method = 'Runtime.evaluate'; params = @{ expression = $expression; returnByValue = $true } } | ConvertTo-Json -Compress -Depth 5
  $bytes = [Text.Encoding]::UTF8.GetBytes($msg)
  $null = $ws.SendAsync([ArraySegment[byte]]$bytes, 'Text', $true, [Threading.CancellationToken]::None).Wait(5000)
  $buf = New-Object byte[] 65536; $text = ''
  do { $res = $ws.ReceiveAsync([ArraySegment[byte]]$buf, [Threading.CancellationToken]::None); $null = $res.Wait(8000); $text += [Text.Encoding]::UTF8.GetString($buf, 0, $res.Result.Count) } until ($res.Result.EndOfMessage)
  $null = $ws.CloseAsync('NormalClosure', '', [Threading.CancellationToken]::None).Wait(2000)
  ($text | ConvertFrom-Json).result.result.value
}
function Reset-Env() { foreach ($v in 'BUFFRX_DATA_ROOT', 'BUFFRX_PIPE', 'BUFFRX_TEST_FAKE_DISPLAYS', 'BUFFRX_TEST_STITCH_FAIL_FILE', 'BUFFRX_WEB_ROOT', 'BUFFRX_WEBVIEW_DEBUG_PORT') { Remove-Item "Env:$v" -ErrorAction SilentlyContinue } }

function Scenario-Basic([string]$name, [hashtable]$config, $screens, [scriptblock]$verify) {
  "=== $name"
  $lines = $screens | ForEach-Object { '{0} 0 {1} {2}' -f $_.X, $_.W, $_.H }
  $e = Start-Engine $name $config $lines
  if (-not $e) { return }
  try {
    $null = Ask 'buffer.start'
    Check (Wait-Ready) "$name the stitched capture delivers frames"
    $log = Log-Text
    Check ($log -match 'combined display scene: (\d+) displays') "$name the nested scene was built ($($Matches[0]))"
    Check ($log -notmatch 'could not be captured') "$name no screen was left out"
    $c = Last-Canvas
    "  canvas $($c.W)x$($c.H)"
    $s = Status
    Check ($s.capture.target -eq 'All displays' -and [string]::IsNullOrEmpty($s.capture.display) -and -not $s.capture.display_fallback) "$name status names the capture All displays (target '$($s.capture.target)', display '$($s.capture.display)')"
    & $verify $c
    Start-Sleep -Seconds 4   # a few seconds of footage for the clip
    $clip = Save-Clip
    Check ($null -ne $clip) "$name a clip was saved"
    if ($clip) {
      $info = $null
      for ($try = 0; $try -lt 30 -and -not ($info -and $info.ok); $try++) {
        if ($try -gt 0) { Start-Sleep -Milliseconds 500 }
        $latest = Get-ChildItem "$data\clips" -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue |
          Where-Object { $_.Name -notmatch '\.part\.' } | Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($latest) { $clip = $latest }
        $info = Clip-Info $clip
      }
      Check ($info -and $info.ok) "$name the clip reads ($($clip.Length) bytes)"
      if ($info -and $c) {
        Check (($info.width -eq $c.W) -and ($info.height -eq $c.H)) ("$name the clip is {0}x{1}, the canvas {2}x{3}" -f $info.width, $info.height, $c.W, $c.H)
        "  clip: $($info.video_codec) $($info.width)x$($info.height) depth=$($info.video_color.bit_depth) transfer=$($info.video_color.transfer) class=$($info.video_color.classification)"
        $script:lastInfo = $info
        Check-Thumbnail $clip $screens $c $name
      }
    }
    Check ((Log-Text) -notmatch '\[error\]') "$name the log has no error line"
  } finally { Stop-Engine $e.Id; Reset-Env }
}

foreach ($name in $Scenarios) {
  try {
  switch ($name) {
    'layout' {
      # Three unlike screens, one of them portrait: tiles of equal height, side by side, fitted into the canvas.
      $screens = @(@{ X = 0; W = 1920; H = 1080 }, @{ X = 1920; W = 2560; H = 1440 }, @{ X = 4480; W = 1080; H = 1920 })
      Scenario-Basic 'layout' @{ codec = 'hevc'; encoder = 'auto' } $screens {
        param($c)
        Check ($c.W -le 7680 -and $c.H -le 4320) "layout the canvas is inside the 8K limit"
        Check-Colours $screens 'layout'
      }
    }
    'h264-cap' {
      $screens = @(@{ X = 0; W = 2560; H = 1440 }, @{ X = 2560; W = 2560; H = 1440 })
      Scenario-Basic 'h264-cap' @{ codec = 'h264'; encoder = 'auto' } $screens {
        param($c)
        Check ($c.W -le 4096 -and ($c.W * $c.H) -le (4096 * 2304)) ("h264-cap hardware H.264 is held to 4096 wide and the level 5.2 area ({0}x{1})" -f $c.W, $c.H)
        Check-Colours $screens 'h264-cap'
      }
    }
    'x264' {
      $screens = @(@{ X = 0; W = 2560; H = 1440 }, @{ X = 2560; W = 2560; H = 1440 })
      Scenario-Basic 'x264' @{ codec = 'h264'; encoder = 'software' } $screens {
        param($c)
        Check ($c.W -eq 5120 -and $c.H -eq 1440) ("x264 keeps both 1440p screens whole ({0}x{1})" -f $c.W, $c.H)
        Check-Colours $screens 'x264'
      }
    }
    'panel' {
      # Opt-in (it opens the engine's own panel window for a moment): a clip in the panel, drawn and saved by the interface itself.
      # 'wide' is the 32:9 pair of 1440p screens; 'ordinary' is a 16:9 stitched clip, the control for what the page can play at all.
      foreach ($case in @(@{ Name = 'wide'; W = 2560; H = 1440 }, @{ Name = 'ordinary'; W = 960; H = 1080 })) {
        $label = 'panel-' + $case.Name
        "=== $label"
        $e = Start-Engine $label @{ codec = 'h264'; encoder = 'software' } @("0 0 $($case.W) $($case.H)", "$($case.W) 0 $($case.W) $($case.H)")
        if ($e) {
          try {
            $null = Ask 'buffer.start'
            Check (Wait-Ready) "$label the stitched capture delivers frames"
            Start-Sleep -Seconds 4
            $clip = Save-Clip
            Check ($null -ne $clip) "$label a clip was saved"
            $null = Ask 'clips.thumbnail' (@{ file = $clip.FullName } | ConvertTo-Json -Compress)
            Start-Sleep -Seconds 2
            $dir = Join-Path $run "$label"
            foreach ($view in 'main', 'compact') {
              $png = (Join-Path $dir "$view.png") -replace '\\', '/'
              $null = Ask 'ui.capture' (@{ view = $view; file = $png } | ConvertTo-Json -Compress)   # the first call warms the window
              Start-Sleep -Seconds 1
              $r = Ask 'ui.capture' (@{ view = $view; file = $png } | ConvertTo-Json -Compress)
              Check (($r -match '"ok":true') -and (Test-Path $png)) "$label the $view view was drawn to $png"
            }
            # The card opens the clip in the panel's own player: a WebView2 page.
            $null = Ask 'ui.capture' (@{ view = 'main'; file = ((Join-Path $dir 'again.png') -replace '\\', '/') } | ConvertTo-Json -Compress)
            $null = Ask 'ui.input' (@{ window = 'main'; move = @(618, 330) } | ConvertTo-Json -Compress)
            Start-Sleep -Milliseconds 400
            $null = Ask 'ui.input' (@{ window = 'main'; click = @(618, 330); stay = $true } | ConvertTo-Json -Compress)
            Start-Sleep -Seconds 6   # the page starts with the first clip
            $png = (Join-Path $dir 'player.png') -replace '\\', '/'
            $r = Ask 'ui.capture' (@{ view = 'current'; file = $png } | ConvertTo-Json -Compress)
            Check (($r -match '"ok":true') -and (Test-Path $png)) "$label the open clip was drawn to $png"
            # What the page itself reports about the picture: the browser decoded the stitched clip at its own size.
            $v = Cdp-Eval 9341 "(() => { const v = document.querySelector('video'); return v ? JSON.stringify({ w: v.videoWidth, h: v.videoHeight, ready: v.readyState, t: v.currentTime, error: v.error ? v.error.code : 0 }) : 'no video' })()"
            "  page video: $v"
            $pv = try { $v | ConvertFrom-Json } catch { $null }
            Check ($pv -and $pv.w -eq $case.W * 2 -and $pv.h -eq $case.H -and $pv.ready -ge 2 -and $pv.error -eq 0) "$label the page decodes the clip at its full size ($($case.W * 2)x$($case.H))"
            Check ((Log-Text) -notmatch '\[error\]') "$label the log has no error line"
          } finally { Stop-Engine $e.Id; Reset-Env }
        }
      }
    }
    'hdr' {
      $screens = @(@{ X = 0; W = 1920; H = 1080 }, @{ X = 1920; W = 1920; H = 1080 })
      $script:lastInfo = $null
      Scenario-Basic 'hdr' @{ codec = 'hevc'; encoder = 'auto'; dynamic_range = 'hdr' } $screens {
        param($c)
        $log = Log-Text
        Check ($log -match 'native HDR|HDR output|hdr_native|P010|10-bit' -or $log -notmatch 'HDR.*(failed|refused)') "hdr the engine did not refuse HDR for the stitched scene"
      }
      if ($script:lastInfo) {
        Check ($script:lastInfo.video_color.bit_depth -eq 10) "hdr the clip is 10-bit ($($script:lastInfo.video_color.bit_depth))"
        Check ($script:lastInfo.video_color.transfer -match 'pq|2084|hlg') "hdr the clip carries an HDR transfer ($($script:lastInfo.video_color.transfer))"
      }
    }
    'idle' {
      "=== idle"
      $two = @('0 0 1920 1080', '1920 0 1920 1080')
      $e = Start-Engine 'idle' @{ codec = 'hevc'; encoder = 'auto' } $two
      if ($e) {
        try {
          $null = Ask 'buffer.start'
          Check (Wait-Ready) 'idle the stitched capture delivers frames'
          for ($cycle = 1; $cycle -le 3; $cycle++) {
            $null = Ask 'buffer.stop'
            $sw = [Diagnostics.Stopwatch]::StartNew(); $released = $false
            while ($sw.Elapsed.TotalSeconds -lt 40 -and -not $released) { Start-Sleep -Seconds 1; $s = Status; $released = $s -and -not $s.capture_ready }
            Check $released ("idle cycle $cycle the sources are released {0:n0} s after the buffer stopped" -f $sw.Elapsed.TotalSeconds)
            $null = Ask 'buffer.start'
            Check (Wait-Ready 25) "idle cycle $cycle the stitched capture is built again and delivers"
            if ($cycle -eq 1) { $mb0 = [int]((Get-Process -Id $e.Id).PrivateMemorySize64 / 1MB) }
          }
          # the first cycle warms the pools; a scene or source left behind per cycle (17 MB each) shows after it
          $mb1 = [int]((Get-Process -Id $e.Id).PrivateMemorySize64 / 1MB)
          Check (($mb1 - $mb0) -lt 25) ("idle two more stop/start cycles leave private memory at {0} MB (was {1} MB after the first)" -f $mb1, $mb0)
          Check-Colours @(@{ W = 1920; H = 1080 }, @{ W = 1920; H = 1080 }) 'idle after three cycles'
          Check ((Log-Text) -notmatch '\[error\]') 'idle the log has no error line'
        } finally { Stop-Engine $e.Id; Reset-Env }
      }
    }
    'single' {
      "=== single"
      $two = @('0 0 1920 1080', '1920 0 1920 1080')
      $e = Start-Engine 'single' @{ codec = 'hevc'; encoder = 'auto' } $two
      if ($e) {
        try {
          $null = Ask 'buffer.start'
          Check (Wait-Ready) 'single two screens deliver frames'
          $s = Status; Check ($s.capture.target -eq 'All displays') 'single two screens are one stitched picture'
          # One screen left: the plain display source takes over (it captures the real screen, in memory only).
          Set-Content $displaysFile @('0 0 1920 1080') -Encoding ASCII
          $sw = [Diagnostics.Stopwatch]::StartNew(); $plain = $false
          while ($sw.Elapsed.TotalSeconds -lt 30 -and -not $plain) { Start-Sleep -Milliseconds 700; $s = Status; $plain = $s -and $s.capture.target -ne 'All displays' -and $s.capture_ready }
          $s = Status
          Check $plain ("single one screen falls back to the plain display source in {0:n0} s (target '{1}', display '{2}')" -f $sw.Elapsed.TotalSeconds, $s.capture.target, $s.capture.display)
          $canvas1 = [regex]::Matches((Log-Text), 'canvas plan|video initialised').Count
          # The second screen is back: the stitch returns.
          Set-Content $displaysFile $two -Encoding ASCII
          $sw.Restart(); $again = $false
          while ($sw.Elapsed.TotalSeconds -lt 30 -and -not $again) { Start-Sleep -Milliseconds 700; $s = Status; $again = $s -and $s.capture.target -eq 'All displays' -and $s.capture_ready }
          Check $again ("single the second screen is back: stitched again in {0:n0} s" -f $sw.Elapsed.TotalSeconds)
          # No rebuild loop: after it settles, the log gains no more scene builds for 12 s.
          Start-Sleep -Seconds 4
          $n1 = ([regex]::Matches((Log-Text), 'combined display scene')).Count
          Start-Sleep -Seconds 12
          $n2 = ([regex]::Matches((Log-Text), 'combined display scene')).Count
          Check ($n1 -eq $n2) "single the stitch settles: no rebuild in 12 s ($n1 builds)"
          Check ((Log-Text) -notmatch '\[error\]') 'single the log has no error line'
        } finally { Stop-Engine $e.Id; Reset-Env }
      }
    }
    'hotplug' {
      "=== hotplug"
      $two = @('0 0 1920 1080', '1920 0 1920 1080')
      $e = Start-Engine 'hotplug' @{ codec = 'hevc'; encoder = 'auto' } $two
      if ($e) {
        try {
          $null = Ask 'buffer.start'
          Check (Wait-Ready) 'hotplug two screens deliver frames'
          $c = Last-Canvas; "  canvas $($c.W)x$($c.H)"
          Check ($c.W -eq 3840 -and $c.H -eq 1080) 'hotplug two 1080p screens make a 3840x1080 canvas'
          # A third screen is plugged in: the check runs every 2 s, so the canvas must change within ~15 s.
          Set-Content $displaysFile @($two + '3840 0 1920 1080') -Encoding ASCII
          $sw = [Diagnostics.Stopwatch]::StartNew(); $c3 = $null
          while ($sw.Elapsed.TotalSeconds -lt 25 -and -not ($c3 -and $c3.W -eq 5760)) { Start-Sleep -Milliseconds 700; $c3 = Last-Canvas }
          Check ($c3 -and $c3.W -eq 5760) ("hotplug a third screen rebuilds the canvas to 5760x1080 in {0:n0} s ({1}x{2})" -f $sw.Elapsed.TotalSeconds, $c3.W, $c3.H)
          Check (Wait-Ready 15) 'hotplug frames flow after the third screen'
          Check-Colours @(@{ W = 1920; H = 1080 }, @{ W = 1920; H = 1080 }, @{ W = 1920; H = 1080 }) 'hotplug 3-screen'
          # A screen is unplugged again.
          Set-Content $displaysFile $two -Encoding ASCII
          $sw.Restart(); $c2 = $null
          while ($sw.Elapsed.TotalSeconds -lt 25 -and -not ($c2 -and $c2.W -eq 3840 -and $c2.Count -gt $c3.Count)) { Start-Sleep -Milliseconds 700; $c2 = Last-Canvas }
          Check ($c2 -and $c2.W -eq 3840 -and $c2.Count -gt $c3.Count) ("hotplug unplugging it returns to 3840x1080 in {0:n0} s" -f $sw.Elapsed.TotalSeconds)
          # The second screen cannot be captured: the capture still runs with the other, and the screen rejoins within the retry wait.
          Set-Content $failFile 'FAKE2' -Encoding ASCII
          Set-Content $displaysFile @($two + '3840 0 1920 1080') -Encoding ASCII
          $sw.Restart(); $left = $false
          while ($sw.Elapsed.TotalSeconds -lt 30 -and -not $left) { Start-Sleep -Milliseconds 700; $left = (Log-Text) -match 'display FAKE2 could not be captured' }
          Check $left 'hotplug a screen that cannot be captured is left out and the rest are used'
          Check (Wait-Ready 15) 'hotplug the capture still delivers frames without it'
          Set-Content $failFile '' -Encoding ASCII   # it works again
          $before = ([regex]::Matches((Log-Text), 'combined display scene: 3 displays')).Count
          $sw.Restart(); $back = $false
          while ($sw.Elapsed.TotalSeconds -lt 50 -and -not $back) { Start-Sleep -Seconds 2; $back = ([regex]::Matches((Log-Text), 'combined display scene: 3 displays')).Count -gt $before }
          Check $back ("hotplug the left-out screen rejoins by itself after {0:n0} s (the retry wait is 30 s)" -f $sw.Elapsed.TotalSeconds)
          Check (Wait-Ready 15) 'hotplug frames flow with all screens back'
          Check ((Log-Text) -notmatch '\[error\]') 'hotplug the log has no error line'
        } finally { Stop-Engine $e.Id; Reset-Env }
      }
    }
  }
  } catch { Check $false ("$name stopped with an exception: " + $_.Exception.Message + " at line " + $_.InvocationInfo.ScriptLineNumber); Reset-Env }
}
"failures: $script:failures"
if ($script:failures -eq 0) { 'ALL OK' } else { 'FAILED' }
exit $(if ($script:failures -eq 0) { 0 } else { 1 })
