# Generates the editor's golden media suite: synthetic sources, one export job per feature, and the
# results and comparison data of two engine builds.
#
#   powershell -File tools\editor-golden.ps1 -Mode generate -GoldenDir work\editor-golden
#   powershell -File tools\editor-golden.ps1 -Mode run -GoldenDir work\editor-golden -EngineDir build-hdr
#   powershell -File tools\editor-golden.ps1 -Mode compare -GoldenDir work\editor-golden -Against other\results
#
# -Cases is a comma-separated list of names or wildcards (for example "plain,hdr-*").
# Jobs use {SRC} for the sources folder and {OUT} for the case's result file; run replaces both.
# Preview colours use a tolerance of 6 code values; compare uses duration 0.05 s, audio 0.5 dB and pixels 3.

param(
  [string]$EngineDir = 'build-hdr',
  [Parameter(Mandatory = $true)][string]$GoldenDir,
  [Parameter(Mandatory = $true)][ValidateSet('generate', 'run', 'compare')][string]$Mode,
  [string]$Against = '',
  [string]$Cases = '',
  [string]$FfmpegExe = ''
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$script:GoldenRoot = [System.IO.Path]::GetFullPath($GoldenDir)
$script:CasePatterns = @($Cases -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
$Invariant = [System.Globalization.CultureInfo]::InvariantCulture

if (-not $FfmpegExe) {
  if (-not $env:BUFFRX_FFMPEG_DIR) { throw 'no ffmpeg: set BUFFRX_FFMPEG_DIR or pass -FfmpegExe' }
  $FfmpegExe = Join-Path $env:BUFFRX_FFMPEG_DIR 'ffmpeg.exe'
}
if (-not (Test-Path -LiteralPath $FfmpegExe -PathType Leaf)) { throw "no ffmpeg at $FfmpegExe; set BUFFRX_FFMPEG_DIR or pass -FfmpegExe" }
$FfmpegExe = (Resolve-Path -LiteralPath $FfmpegExe).Path

$script:PatchColors = @(
  @(204, 51, 51),
  @(51, 179, 77),
  @(51, 77, 204),
  @(230, 180, 90),
  @(128, 128, 128),
  @(235, 235, 235)
)
$script:PatchesFilter = 'drawbox=x=40:y=560:w=200:h=130:color=0xCC3333:t=fill,drawbox=x=240:y=560:w=200:h=130:color=0x33B34D:t=fill,drawbox=x=440:y=560:w=200:h=130:color=0x334DCC:t=fill,drawbox=x=640:y=560:w=200:h=130:color=0xE6B45A:t=fill,drawbox=x=840:y=560:w=200:h=130:color=0x808080:t=fill,drawbox=x=1040:y=560:w=200:h=130:color=0xEBEBEB:t=fill'

function Test-CaseSelected([string]$name) {
  if ($script:CasePatterns.Count -eq 0) { return $true }
  foreach ($pattern in $script:CasePatterns) {
    if ($name -like $pattern) { return $true }
  }
  return $false
}

function Write-Utf8File([string]$path, [string]$text) {
  [System.IO.File]::WriteAllText($path, $text, (New-Object System.Text.UTF8Encoding($false)))
}

function ConvertTo-Base64Url([byte[]]$bytes) {
  return [Convert]::ToBase64String($bytes).Replace('+', '-').Replace('/', '_').TrimEnd('=')
}

function ConvertTo-JsonStringContent([string]$text) {
  $quoted = ConvertTo-Json -InputObject $text -Compress
  return $quoted.Substring(1, $quoted.Length - 2)
}

function Quote-NativeArgument([string]$arg) {
  if ($null -eq $arg -or $arg.Length -eq 0) { return '""' }
  if ($arg -notmatch '[\s"]') { return $arg }
  $escaped = [regex]::Replace($arg, '(\\*)"', '$1$1\"')
  $escaped = [regex]::Replace($escaped, '(\\+)$', '$1$1')
  return '"' + $escaped + '"'
}

function Invoke-Process {
  param(
    [Parameter(Mandatory = $true)][string]$FilePath,
    [string[]]$Arguments = @(),
    [string]$WorkingDirectory = '',
    [hashtable]$Environment = @{},
    [int]$TimeoutSeconds = 300
  )
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $FilePath
  $psi.Arguments = ((@($Arguments) | ForEach-Object { Quote-NativeArgument ([string]$_) }) -join ' ')
  $psi.UseShellExecute = $false
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $psi.CreateNoWindow = $true
  if ($WorkingDirectory) { $psi.WorkingDirectory = $WorkingDirectory }
  foreach ($key in $Environment.Keys) { $psi.EnvironmentVariables[[string]$key] = [string]$Environment[$key] }

  $proc = New-Object System.Diagnostics.Process
  $proc.StartInfo = $psi
  [void]$proc.Start()
  $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
  $stderrTask = $proc.StandardError.ReadToEndAsync()
  $exited = $proc.WaitForExit($TimeoutSeconds * 1000)
  $timedOut = $false
  if (-not $exited) {
    $timedOut = $true
    $killExe = Join-Path $env:SystemRoot 'System32\taskkill.exe'
    if (Test-Path -LiteralPath $killExe) {
      try { & $killExe /PID $proc.Id /T /F 2>$null | Out-Null } catch {}
    }
    try { if (-not $proc.HasExited) { $proc.Kill() } } catch {}
    try { [void]$proc.WaitForExit(5000) } catch {}
  }
  $stdout = ''
  $stderr = ''
  try { if ($stdoutTask.Wait(5000)) { $stdout = [string]$stdoutTask.Result } } catch {}
  try { if ($stderrTask.Wait(5000)) { $stderr = [string]$stderrTask.Result } } catch {}
  $exit = -1
  try { if ($proc.HasExited) { $exit = $proc.ExitCode } } catch {}
  $proc.Dispose()
  return [pscustomobject]@{ ExitCode = $exit; StdOut = $stdout; StdErr = $stderr; TimedOut = $timedOut }
}

function Invoke-Ffmpeg {
  param([string[]]$Arguments, [int]$TimeoutSeconds = 120)
  $r = Invoke-Process -FilePath $FfmpegExe -Arguments $Arguments -TimeoutSeconds $TimeoutSeconds
  if ($r.TimedOut) { throw "ffmpeg timed out: $($Arguments -join ' ')" }
  if ($r.ExitCode -ne 0) { throw "ffmpeg failed (exit $($r.ExitCode)): $($r.StdErr.Trim())" }
  return $r
}

function Invoke-Engine {
  param([string[]]$Arguments, [int]$TimeoutSeconds = 300)
  if (-not $script:EngineEnv -or -not $script:EngineEnv.ContainsKey('BUFFRX_DATA_ROOT') -or -not $script:EngineEnv['BUFFRX_DATA_ROOT']) {
    throw 'refusing to run the engine without BUFFRX_DATA_ROOT'
  }
  return Invoke-Process -FilePath $script:EngineExe -Arguments $Arguments -WorkingDirectory $script:RuntimeBinDir -Environment $script:EngineEnv -TimeoutSeconds $TimeoutSeconds
}

function Get-LastLine([string]$text) {
  if (-not $text) { return '' }
  $lines = @($text -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ })
  if ($lines.Count -eq 0) { return '' }
  return $lines[$lines.Count - 1]
}

function Resolve-EngineDir([string]$dir) {
  if ([System.IO.Path]::IsPathRooted($dir)) { return [System.IO.Path]::GetFullPath($dir) }
  $fromCwd = Join-Path (Get-Location).Path $dir
  if (Test-Path -LiteralPath $fromCwd -PathType Container) { return [System.IO.Path]::GetFullPath($fromCwd) }
  return [System.IO.Path]::GetFullPath((Join-Path $root $dir))
}

$script:LookKeys = @('exp', 'con', 'hi', 'sh', 'temp', 'tint', 'vib', 'sat', 'blur', 'sharp', 'vig', 'fin', 'fout')
function New-Look([hashtable]$values) {
  $look = [ordered]@{}
  foreach ($key in $script:LookKeys) {
    if ($values.ContainsKey($key)) { $look[$key] = [double]$values[$key] } else { $look[$key] = 0.0 }
  }
  return $look
}

function Add-LookFields($job, $entry) {
  $look = $entry.look
  if ([bool]$entry.hasColor -and [string]$entry.lut) { $job['lut'] = [string]$entry.lut }
  if ([double]$look.sharp -gt 0) { $job['sharpen'] = [double]$look.sharp }
  if ([double]$look.vig -gt 0) { $job['vignette'] = [double]$look.vig }
  if ([double]$look.blur -gt 0) { $job['blur'] = [double]$look.blur }
  $fadeIn = ([double]$look.fin / 100.0) * 2.0
  if ($fadeIn -gt 0) { $job['fade_in'] = $fadeIn; $job['fade_in_white'] = $false }
  $fadeOut = ([double]$look.fout / 100.0) * 2.0
  if ($fadeOut -gt 0) { $job['fade_out'] = $fadeOut; $job['fade_out_white'] = $false }
}

function Invoke-LutTool($Looks, [string]$DataDir) {
  $node = Get-Command node -ErrorAction SilentlyContinue
  if (-not $node) { throw 'node was not found on PATH; the editor LUT helper needs it' }
  $scriptPath = Join-Path $PSScriptRoot 'editor-golden-lut.mjs'
  if (-not (Test-Path -LiteralPath $scriptPath -PathType Leaf)) { throw "missing $scriptPath" }
  New-Item -ItemType Directory -Force -Path $DataDir | Out-Null
  $requestPath = Join-Path $DataDir 'golden-lut-request.json'
  $outputPath = Join-Path $DataDir 'golden-lut-output.json'
  $request = [ordered]@{ patches = $script:PatchColors; looks = $Looks }
  Write-Utf8File $requestPath ($request | ConvertTo-Json -Depth 10)
  if (Test-Path -LiteralPath $outputPath) { Remove-Item -LiteralPath $outputPath -Force }
  $r = Invoke-Process -FilePath $node.Source -Arguments @('--experimental-strip-types', $scriptPath, $requestPath, $outputPath) -WorkingDirectory $root -TimeoutSeconds 120
  if ($r.TimedOut) { throw 'the editor LUT helper timed out' }
  if ($r.ExitCode -ne 0) { throw "the editor LUT helper failed (exit $($r.ExitCode)): $($r.StdErr.Trim())" }
  if (-not (Test-Path -LiteralPath $outputPath -PathType Leaf)) { throw 'the editor LUT helper wrote no output' }
  return (Get-Content -Raw -LiteralPath $outputPath | ConvertFrom-Json)
}

function New-TitleBase64([int]$width, [int]$height) {
  Add-Type -AssemblyName System.Drawing
  $bitmap = [System.Drawing.Bitmap]::new($width, $height, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $graphics = [System.Drawing.Graphics]::FromImage($bitmap)
  $graphics.Clear([System.Drawing.Color]::Transparent)
  $graphics.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
  $graphics.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAlias
  $font = [System.Drawing.Font]::new('Arial', [single]64, [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel)
  $format = [System.Drawing.StringFormat]::new()
  $format.Alignment = [System.Drawing.StringAlignment]::Center
  $format.LineAlignment = [System.Drawing.StringAlignment]::Center
  $rect = [System.Drawing.RectangleF]::new(0, [single]($height * 0.8), [single]$width, [single]($height * 0.14))
  $shadowRect = [System.Drawing.RectangleF]::new(3, [single]($height * 0.8 + 3), [single]$width, [single]($height * 0.14))
  $shadow = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::FromArgb(220, 0, 0, 0))
  $white = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::White)
  $graphics.DrawString('GOLDEN TITLE', $font, $shadow, $shadowRect, $format)
  $graphics.DrawString('GOLDEN TITLE', $font, $white, $rect, $format)
  $stream = [System.IO.MemoryStream]::new()
  $bitmap.Save($stream, [System.Drawing.Imaging.ImageFormat]::Png)
  $bytes = $stream.ToArray()
  $stream.Dispose(); $white.Dispose(); $shadow.Dispose(); $format.Dispose(); $font.Dispose(); $graphics.Dispose(); $bitmap.Dispose()
  return ConvertTo-Base64Url $bytes
}

function Get-SourceHashes([string]$dir) {
  $map = [ordered]@{}
  if (Test-Path -LiteralPath $dir) {
    foreach ($file in @(Get-ChildItem -LiteralPath $dir -File | Sort-Object Name)) {
      $map[$file.Name] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
    }
  }
  return $map
}

function Test-HashMapsEqual($left, $right) {
  $leftKeys = @($left.Keys | Sort-Object)
  $rightKeys = @($right.Keys | Sort-Object)
  if ($leftKeys.Count -ne $rightKeys.Count) { return $false }
  foreach ($key in $leftKeys) {
    if (-not $right.Contains($key) -or [string]$left[$key] -ne [string]$right[$key]) { return $false }
  }
  return $true
}

function Get-AudioCount($info) {
  if ($null -eq $info) { return 0 }
  $prop = $info.PSObject.Properties['audio']
  if (-not $prop -or $null -eq $prop.Value) { return 0 }
  return @($prop.Value).Count
}

function Get-MediaInfo([string]$file) {
  $r = Invoke-Engine -Arguments @('--media-info', $file) -TimeoutSeconds 120
  $line = @(($r.StdOut -split "`r?`n") | Where-Object { $_.TrimStart().StartsWith('{') } | Select-Object -Last 1)
  if (-not $line) { return $null }
  try { return ($line | ConvertFrom-Json) } catch { return $null }
}

function Get-FrameCount([string]$file) {
  $r = Invoke-Ffmpeg -Arguments @('-hide_banner', '-loglevel', 'error', '-progress', 'pipe:1', '-nostats', '-i', $file, '-map', '0:v:0', '-an', '-sn', '-dn', '-f', 'null', '-') -TimeoutSeconds 120
  $last = $null
  foreach ($line in ($r.StdOut -split "`r?`n")) {
    $trimmed = $line.Trim()
    if ($trimmed -match '^frame=(\d+)$') { $last = [int]$Matches[1] }
  }
  if ($null -eq $last) { throw "ffmpeg reported no frame count for $file" }
  return $last
}

function Get-AudioRms([string]$file, [int]$tracks) {
  $out = @()
  for ($i = 0; $i -lt $tracks; $i++) {
    $r = Invoke-Ffmpeg -Arguments @('-hide_banner', '-nostats', '-i', $file, '-vn', '-sn', '-dn', '-map', "0:a:$i", '-af', 'astats=metadata=0', '-f', 'null', '-') -TimeoutSeconds 120
    $text = $r.StdErr + "`n" + $r.StdOut
    $rmsMatches = [regex]::Matches($text, 'RMS level dB:\s*(-?(?:\d+(?:\.\d+)?|inf))')
    if ($rmsMatches.Count -eq 0) { $out += $null; continue }
    $raw = $rmsMatches[$rmsMatches.Count - 1].Groups[1].Value
    if ($raw -match 'inf') { $out += $null }
    else { $out += [Math]::Round([double]::Parse($raw, $Invariant), 3) }
  }
  return $out
}

function Get-SamplePoints([int]$width, [int]$height) {
  $points = @()
  for ($i = 0; $i -lt 6; $i++) {
    $u = (140 + 200 * $i) / 1280.0
    $v = 625.0 / 720.0
    $x = [int][Math]::Floor($u * $width)
    $y = [int][Math]::Floor($v * $height)
    if ($x -lt 0) { $x = 0 }
    if ($x -ge $width) { $x = $width - 1 }
    if ($y -lt 0) { $y = 0 }
    if ($y -ge $height) { $y = $height - 1 }
    $points += [ordered]@{ name = "patch$i"; x = $x; y = $y }
  }
  $grid = @(0.15, 0.5, 0.85)
  $row = 0
  foreach ($v in $grid) {
    $col = 0
    foreach ($u in $grid) {
      $x = [int][Math]::Floor($u * $width)
      $y = [int][Math]::Floor($v * $height)
      if ($x -ge $width) { $x = $width - 1 }
      if ($y -ge $height) { $y = $height - 1 }
      $points += [ordered]@{ name = "grid-$row-$col"; x = $x; y = $y }
      $col++
    }
    $row++
  }
  return $points
}

function Read-RgbSamples([string]$RawPath, [int]$Width, [int]$Height) {
  $bytes = [System.IO.File]::ReadAllBytes($RawPath)
  $need = [int64]$Width * $Height * 3
  if ($bytes.Length -lt $need) { throw "rgb24 frame too short: $($bytes.Length) bytes for ${Width}x${Height}" }
  $samples = @()
  foreach ($p in @(Get-SamplePoints $Width $Height)) {
    $offset = ([int64]$p.y * $Width + $p.x) * 3
    $samples += [ordered]@{ name = $p.name; x = $p.x; y = $p.y; rgb = @([int]$bytes[$offset], [int]$bytes[$offset + 1], [int]$bytes[$offset + 2]) }
  }
  return $samples
}

function Measure-Output([string]$File, [string]$CaseName, [string]$ResultsDir) {
  $info = Get-MediaInfo $File
  if ($null -eq $info -or -not $info.ok) { throw "media info did not read $File" }
  $width = [int]$info.width
  $height = [int]$info.height
  $duration = [double]$info.duration
  $frames = Get-FrameCount $File
  $png = Join-Path $ResultsDir ($CaseName + '.png')
  $raw = Join-Path $ResultsDir ($CaseName + '.rgb24')
  $mid = [Math]::Max(0.0, [Math]::Min($duration - 0.05, $duration / 2.0))
  if ($duration -le 0.2) { $mid = 0.0 }
  $midText = $mid.ToString('0.######', $Invariant)
  Invoke-Ffmpeg -Arguments @('-y', '-hide_banner', '-loglevel', 'error', '-ss', $midText, '-i', $File, '-frames:v', '1', $png) -TimeoutSeconds 120 | Out-Null
  $pixels = @()
  try {
    Invoke-Ffmpeg -Arguments @('-y', '-hide_banner', '-loglevel', 'error', '-ss', $midText, '-i', $File, '-frames:v', '1', '-f', 'rawvideo', '-pix_fmt', 'rgb24', $raw) -TimeoutSeconds 120 | Out-Null
    $pixels = @(Read-RgbSamples -RawPath $raw -Width $width -Height $height)
  } finally {
    if (Test-Path -LiteralPath $raw) { Remove-Item -LiteralPath $raw -Force -ErrorAction SilentlyContinue }
  }
  $audioCount = Get-AudioCount $info
  $rms = @(Get-AudioRms -File $File -Tracks $audioCount)
  $tracks = @()
  if ($audioCount -gt 0) {
    foreach ($track in @($info.audio)) {
      $tracks += [ordered]@{ channels = [int]$track.channels; sample_rate = [int]$track.sample_rate }
    }
  }
  $streams = [ordered]@{ video = 1; audio = $audioCount; video_codec = [string]$info.video_codec; width = $width; height = $height; audio_tracks = @($tracks) }
  return [ordered]@{
    info = $info
    streams = $streams
    duration = $duration
    frames = $frames
    pixels = $pixels
    audio_rms_db = $rms
  }
}

function Get-RmsList($result) {
  $prop = $result.PSObject.Properties['audio_rms_db']
  if (-not $prop -or $null -eq $prop.Value) { return @() }
  return @($prop.Value)
}

function Get-PixelsList($result) {
  $prop = $result.PSObject.Properties['pixels']
  if (-not $prop -or $null -eq $prop.Value) { return @() }
  return @($prop.Value)
}

function Get-StreamsSignature($result) {
  if ($null -eq $result.streams) { return '' }
  $s = $result.streams
  $tracks = @()
  if ($null -ne $s.audio_tracks) {
    foreach ($t in @($s.audio_tracks)) { $tracks += ("{0}:{1}" -f $t.channels, $t.sample_rate) }
  }
  return ("v={0};a={1};codec={2};w={3};h={4};tracks={5}" -f $s.video, $s.audio, $s.video_codec, $s.width, $s.height, ($tracks -join ','))
}

function Test-PixelsClose($a, $b, [int]$tolerance) {
  $ap = @(Get-PixelsList $a)
  $bp = @(Get-PixelsList $b)
  if ($ap.Count -ne $bp.Count) { return $false }
  $byName = @{}
  foreach ($p in $bp) { $byName[[string]$p.name] = $p }
  foreach ($pa in $ap) {
    $name = [string]$pa.name
    if (-not $byName.ContainsKey($name)) { return $false }
    $pb = $byName[$name]
    $ra = @($pa.rgb)
    $rb = @($pb.rgb)
    if ($ra.Count -lt 3 -or $rb.Count -lt 3) { return $false }
    for ($c = 0; $c -lt 3; $c++) {
      if ([Math]::Abs([int]$ra[$c] - [int]$rb[$c]) -gt $tolerance) { return $false }
    }
  }
  return $true
}

function Invoke-Generate {
  $sourcesDir = Join-Path $script:GoldenRoot 'sources'
  $jobsDir = Join-Path $script:GoldenRoot 'jobs'
  $resultsDir = Join-Path $script:GoldenRoot 'results'
  $dataDir = Join-Path $script:GoldenRoot 'data'
  foreach ($dir in @($script:GoldenRoot, $sourcesDir, $jobsDir, $resultsDir, $dataDir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
  foreach ($dir in @($sourcesDir, $jobsDir)) {
    foreach ($old in @(Get-ChildItem -LiteralPath $dir -File -Force -ErrorAction SilentlyContinue)) {
      Remove-Item -LiteralPath $old.FullName -Force -ErrorAction SilentlyContinue
    }
  }
  $script:SourcesDir = $sourcesDir
  $script:JobsDir = $jobsDir

  $bars = Join-Path $sourcesDir 'bars.mp4'
  Invoke-Ffmpeg -TimeoutSeconds 300 -Arguments @(
    '-y', '-hide_banner', '-loglevel', 'error',
    '-f', 'lavfi', '-i', 'smptebars=size=1280x720:rate=60:duration=4',
    '-f', 'lavfi', '-i', 'sine=frequency=440:sample_rate=48000:duration=4',
    '-filter_complex', "[0:v]$($script:PatchesFilter),format=yuv420p[v]",
    '-map', '[v]', '-map', '1:a', '-ac', '2',
    '-c:v', 'libx264', '-preset', 'veryfast', '-b:v', '8M', '-minrate', '8M', '-maxrate', '8M', '-bufsize', '16M', '-x264-params', 'nal-hrd=cbr', '-pix_fmt', 'yuv420p',
    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'tv',
    '-c:a', 'aac', '-b:a', '192k', '-movflags', '+faststart', $bars
  ) | Out-Null

  $freqs = @(220, 330, 440, 550, 660, 880)
  $multiArgs = @(
    '-y', '-hide_banner', '-loglevel', 'error',
    '-f', 'lavfi', '-i', 'smptebars=size=1280x720:rate=30:duration=4'
  )
  foreach ($freq in $freqs) { $multiArgs += @('-f', 'lavfi', '-i', "sine=frequency=${freq}:sample_rate=48000:duration=4") }
  $multiArgs += @('-filter_complex', "[0:v]$($script:PatchesFilter),format=yuv420p[v]", '-map', '[v]')
  for ($i = 1; $i -le $freqs.Count; $i++) { $multiArgs += @('-map', "${i}:a") }
  $multiArgs += @(
    '-ac', '2', '-c:a', 'aac', '-b:a', '192k',
    '-c:v', 'libx264', '-preset', 'veryfast', '-b:v', '6M', '-minrate', '6M', '-maxrate', '6M', '-bufsize', '12M', '-x264-params', 'nal-hrd=cbr', '-pix_fmt', 'yuv420p',
    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'tv',
    '-movflags', '+faststart', (Join-Path $sourcesDir 'multitrack.mp4')
  )
  Invoke-Ffmpeg -TimeoutSeconds 300 -Arguments $multiArgs | Out-Null

  Invoke-Ffmpeg -TimeoutSeconds 300 -Arguments @(
    '-y', '-hide_banner', '-loglevel', 'error',
    '-f', 'lavfi', '-i', 'smptebars=size=720x1280:rate=25:duration=4',
    '-f', 'lavfi', '-i', 'sine=frequency=550:sample_rate=48000:duration=4',
    '-vf', 'format=yuv420p', '-map', '0:v', '-map', '1:a', '-ac', '2',
    '-c:v', 'libx264', '-preset', 'veryfast', '-b:v', '6M', '-minrate', '6M', '-maxrate', '6M', '-bufsize', '12M', '-x264-params', 'nal-hrd=cbr', '-pix_fmt', 'yuv420p',
    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'tv',
    '-c:a', 'aac', '-b:a', '192k', '-movflags', '+faststart', (Join-Path $sourcesDir 'portrait.mp4')
  ) | Out-Null

  Invoke-Ffmpeg -TimeoutSeconds 300 -Arguments @(
    '-y', '-hide_banner', '-loglevel', 'error',
    '-f', 'lavfi', '-i', 'smptebars=size=1920x1080:rate=30:duration=4',
    '-f', 'lavfi', '-i', 'sine=frequency=660:sample_rate=48000:duration=4',
    '-vf', 'format=yuv420p', '-map', '0:v', '-map', '1:a', '-ac', '2',
    '-c:v', 'libx264', '-preset', 'veryfast', '-b:v', '12M', '-minrate', '12M', '-maxrate', '12M', '-bufsize', '24M', '-x264-params', 'nal-hrd=cbr', '-pix_fmt', 'yuv420p',
    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'tv',
    '-c:a', 'aac', '-b:a', '192k', '-movflags', '+faststart', (Join-Path $sourcesDir 'wide.mp4')
  ) | Out-Null

  Invoke-Ffmpeg -TimeoutSeconds 300 -Arguments @(
    '-y', '-hide_banner', '-loglevel', 'error',
    '-f', 'lavfi', '-i', 'smptebars=size=1280x720:rate=30:duration=4',
    '-filter_complex', "[0:v]$($script:PatchesFilter),format=yuv420p[v]",
    '-map', '[v]',
    '-c:v', 'libx264', '-preset', 'veryfast', '-b:v', '6M', '-minrate', '6M', '-maxrate', '6M', '-bufsize', '12M', '-x264-params', 'nal-hrd=cbr', '-pix_fmt', 'yuv420p',
    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'tv',
    '-movflags', '+faststart', (Join-Path $sourcesDir 'silent.mp4')
  ) | Out-Null

  Invoke-Ffmpeg -TimeoutSeconds 120 -Arguments @(
    '-y', '-hide_banner', '-loglevel', 'error',
    '-f', 'lavfi', '-i', 'smptebars=size=1280x720:rate=30',
    '-frames:v', '1',
    '-c:v', 'libx264', '-preset', 'veryfast', '-crf', '10', '-pix_fmt', 'yuv420p',
    '-color_primaries', 'bt709', '-color_trc', 'bt709', '-colorspace', 'bt709', '-color_range', 'tv',
    (Join-Path $sourcesDir 'one-frame.mp4')
  ) | Out-Null

  Invoke-Ffmpeg -TimeoutSeconds 120 -Arguments @(
    '-y', '-hide_banner', '-loglevel', 'error',
    '-f', 'lavfi', '-i', 'sine=frequency=523.25:sample_rate=48000:duration=4',
    '-ac', '2', '-c:a', 'pcm_s16le', (Join-Path $sourcesDir 'music.wav')
  ) | Out-Null

  $hdrPath = Join-Path $sourcesDir 'hdr.mp4'
  $encoders = Invoke-Ffmpeg -Arguments @('-hide_banner', '-encoders') -TimeoutSeconds 60
  $hasX265 = (($encoders.StdOut + "`n" + $encoders.StdErr) -match '(?m)^\s*V\S*\s+libx265\b')
  if ($hasX265) {
    Invoke-Ffmpeg -TimeoutSeconds 300 -Arguments @(
      '-y', '-hide_banner', '-loglevel', 'error',
      '-f', 'lavfi', '-i', 'smptebars=size=1280x720:rate=30:duration=2',
      '-f', 'lavfi', '-i', 'sine=frequency=700:sample_rate=48000:duration=2',
      '-vf', 'format=yuv420p10le', '-map', '0:v', '-map', '1:a', '-ac', '2',
      '-c:v', 'libx265', '-preset', 'veryfast', '-b:v', '8M', '-minrate', '8M', '-maxrate', '8M', '-bufsize', '16M', '-pix_fmt', 'yuv420p10le', '-profile:v', 'main10',
      '-color_primaries', 'bt2020', '-color_trc', 'smpte2084', '-colorspace', 'bt2020nc', '-color_range', 'tv',
      '-c:a', 'aac', '-b:a', '192k', '-movflags', '+faststart', $hdrPath
    ) | Out-Null
    Write-Host 'source hdr.mp4'
  } else {
    if (Test-Path -LiteralPath $hdrPath) { Remove-Item -LiteralPath $hdrPath -Force }
    Write-Host 'source hdr.mp4 skipped (libx265 not built into ffmpeg)'
  }

  $featureLooks = [ordered]@{
    exposure = (New-Look @{ exp = 35 })
    contrast = (New-Look @{ con = 40 })
    highlights = (New-Look @{ hi = 45 })
    shadows = (New-Look @{ sh = 45 })
    warmth = (New-Look @{ temp = 40 })
    tint = (New-Look @{ tint = 40 })
    vibrance = (New-Look @{ vib = 45 })
    saturation = (New-Look @{ sat = 45 })
    'hdr-look' = (New-Look @{ exp = 18; temp = 20; con = 10 })
  }
  $lutData = Invoke-LutTool -Looks $featureLooks -DataDir $dataDir
  $titleBase64 = New-TitleBase64 1280 720
  $src = '{SRC}'
  $barInput = "$src/bars.mp4"

  function Write-GoldenJob([string]$name, $job) {
    if (-not (Test-CaseSelected $name)) { return }
    Write-Utf8File (Join-Path $script:JobsDir ($name + '.json')) ($job | ConvertTo-Json -Depth 12)
  }

  Write-GoldenJob 'plain' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0 })

  foreach ($name in @('exposure', 'contrast', 'highlights', 'shadows', 'warmth', 'tint', 'vibrance', 'saturation')) {
    $entry = $lutData.looks.PSObject.Properties[$name].Value
    $job = [ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0 }
    Add-LookFields $job $entry
    Write-GoldenJob $name $job
  }

  Write-GoldenJob 'motion-blur' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; blur = 70.0 })
  Write-GoldenJob 'sharpen' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; sharpen = 60.0 })
  Write-GoldenJob 'vignette' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; vignette = 45.0 })
  Write-GoldenJob 'fade-in' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; fade_in = 0.5 })
  Write-GoldenJob 'fade-out-black' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; fade_out = 0.5; fade_out_white = $false })
  Write-GoldenJob 'fade-out-white' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; fade_out = 0.5; fade_out_white = $true })
  Write-GoldenJob 'title' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; title = $titleBase64; title_seconds = 3.0 })
  Write-GoldenJob 'zooms' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; zooms = @(,[double[]]@(0.5, 3.0)) })
  Write-GoldenJob 'fill-blur' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; out_width = 360; out_height = 640; fit_pad = $true; fill_blur = $true })
  Write-GoldenJob 'music-low' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; music = "$src/music.wav"; music_volume = 0.5 })
  Write-GoldenJob 'music-high' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; music = "$src/music.wav"; music_volume = 1.5 })
  Write-GoldenJob 'speed' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; speed = 2.0 })
  Write-GoldenJob 'crop' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; crop_x = 160; crop_y = 90; crop_width = 640; crop_height = 360 })
  Write-GoldenJob 'trim' ([ordered]@{ input = $barInput; output = '{OUT}'; quality = 0.0; segments = @(,[double[]]@(0.5, 2.5)) })
  Write-GoldenJob 'mute-gain-six-track' ([ordered]@{ input = "$src/multitrack.mp4"; output = '{OUT}'; quality = 0.0; volumes = @(1.0, 0.0, 0.5, 1.0, 0.0, 1.5) })

  $oneInput = [ordered]@{ input = $barInput; segments = @(,[double[]]@(0.25, 1.25)); speed = 1.0; volumes = @(1.0) }
  Write-GoldenJob 'sequence-one' ([ordered]@{ output = '{OUT}'; inputs = @($oneInput); quality = 0.0; fit_pad = $true })

  $tenInputs = @()
  for ($i = 0; $i -lt 10; $i++) {
    $start = [Math]::Round($i * 0.3, 3)
    $end = [Math]::Round($start + 1.0, 3)
    $tenInputs += [ordered]@{ input = $barInput; segments = @(,[double[]]@($start, $end)); speed = 1.0; volumes = @(1.0) }
  }
  Write-GoldenJob 'sequence-ten' ([ordered]@{ output = '{OUT}'; inputs = $tenInputs; quality = 0.0; fit_pad = $true })

  $mixedInputs = @(
    [ordered]@{ input = $barInput; segments = @(,[double[]]@(0.25, 1.25)); speed = 1.0; volumes = @(1.0) },
    [ordered]@{ input = "$src/portrait.mp4"; segments = @(,[double[]]@(0.25, 1.25)); speed = 1.0; volumes = @(1.0) },
    [ordered]@{ input = "$src/wide.mp4"; segments = @(,[double[]]@(0.25, 1.25)); speed = 1.0; volumes = @(1.0) }
  )
  Write-GoldenJob 'sequence-mixed' ([ordered]@{ output = '{OUT}'; inputs = $mixedInputs; quality = 0.0; fit_pad = $true })

  $silentBetween = @(
    [ordered]@{ input = $barInput; segments = @(,[double[]]@(0.0, 1.0)); speed = 1.0; volumes = @(1.0) },
    [ordered]@{ input = "$src/silent.mp4"; segments = @(,[double[]]@(0.0, 1.0)); speed = 1.0 },
    [ordered]@{ input = $barInput; segments = @(,[double[]]@(1.0, 2.0)); speed = 1.0; volumes = @(1.0) }
  )
  Write-GoldenJob 'sequence-silent-gap' ([ordered]@{ output = '{OUT}'; inputs = $silentBetween; quality = 0.0; fit_pad = $true })

  if (Test-Path -LiteralPath $hdrPath -PathType Leaf) {
    $hdrInput = "$src/hdr.mp4"
    Write-GoldenJob 'hdr-keep' ([ordered]@{ input = $hdrInput; output = '{OUT}'; quality = 0.0; dynamic_range = 'keep' })
    Write-GoldenJob 'hdr-sdr' ([ordered]@{ input = $hdrInput; output = '{OUT}'; quality = 0.0; dynamic_range = 'sdr' })
    $hdrLookJob = [ordered]@{ input = $hdrInput; output = '{OUT}'; quality = 0.0; dynamic_range = 'sdr' }
    Add-LookFields $hdrLookJob $lutData.looks.PSObject.Properties['hdr-look'].Value
    Write-GoldenJob 'hdr-sdr-look' $hdrLookJob
  }

  Write-Host "GENERATED sources=$sourcesDir jobs=$jobsDir"
}

function Invoke-Run {
  $sourcesDir = Join-Path $script:GoldenRoot 'sources'
  $jobsDir = Join-Path $script:GoldenRoot 'jobs'
  $resultsDir = Join-Path $script:GoldenRoot 'results'
  $dataDir = Join-Path $script:GoldenRoot 'data'
  $binDir = Join-Path $script:GoldenRoot 'bin'
  if (-not (Test-Path -LiteralPath $jobsDir -PathType Container)) { throw "no jobs at $jobsDir; run -Mode generate first" }
  if (-not (Test-Path -LiteralPath $sourcesDir -PathType Container)) { throw "no sources at $sourcesDir; run -Mode generate first" }
  $engineDir = Resolve-EngineDir $EngineDir
  if (-not (Test-Path -LiteralPath (Join-Path $engineDir 'buffrx-engine.exe') -PathType Leaf)) { throw "no buffrx-engine.exe in $engineDir" }
  $runtimeBin = Join-Path $root 'runtime\bin\64bit'
  $runtimeRoot = Join-Path $root 'runtime'
  $muxer = Join-Path $runtimeBin 'obs-ffmpeg-mux.exe'
  if (-not (Test-Path -LiteralPath $muxer -PathType Leaf)) { throw "missing $muxer" }
  foreach ($dir in @($resultsDir, $dataDir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
  if (Test-Path -LiteralPath $binDir) { Remove-Item -LiteralPath $binDir -Recurse -Force }
  New-Item -ItemType Directory -Force -Path $binDir | Out-Null
  foreach ($file in @(Get-ChildItem -LiteralPath $engineDir -File | Where-Object { $_.Extension -ieq '.exe' -or $_.Extension -ieq '.dll' })) {
    Copy-Item -LiteralPath $file.FullName -Destination (Join-Path $binDir $file.Name) -Force
  }
  Copy-Item -LiteralPath $muxer -Destination (Join-Path $binDir 'obs-ffmpeg-mux.exe') -Force
  $script:EngineExe = Join-Path $binDir 'buffrx-engine.exe'
  if (-not (Test-Path -LiteralPath $script:EngineExe -PathType Leaf)) { throw "engine copy missing at $($script:EngineExe)" }
  $script:RuntimeBinDir = $runtimeBin
  $script:EngineEnv = @{
    BUFFRX_DATA_ROOT = $dataDir
    BUFFRX_RUNTIME_ROOT = $runtimeRoot
    BUFFRX_PIPE = ("buffrx-golden-" + $PID)
  }

  $jobs = @(Get-ChildItem -LiteralPath $jobsDir -Filter '*.json' -File | Sort-Object Name)
  $selectedJobs = @($jobs | Where-Object { Test-CaseSelected $_.BaseName })

  $summaryCases = @()
  $failedCases = 0
  foreach ($jobFile in $selectedJobs) {
    $case = $jobFile.BaseName
    $outPath = Join-Path $resultsDir ($case + '.mp4')
    $pngPath = Join-Path $resultsDir ($case + '.png')
    $resultPath = Join-Path $resultsDir ($case + '.json')
    $exitCode = -1
    $lastLine = ''
    $timedOut = $false
    $sourcesBefore = @{}
    $sourcesAfter = @{}
    $sourcesUnchanged = $false
    $info = $null
    $streams = $null
    $duration = 0.0
    $frames = 0
    $pixels = @()
    $rms = @()
    $errorText = ''
    $exportOk = $false

    try {
      foreach ($old in @($outPath, "$outPath.part", "$outPath.part.mp4", $pngPath)) {
        if (Test-Path -LiteralPath $old) { Remove-Item -LiteralPath $old -Force -ErrorAction SilentlyContinue }
      }
      $sourcesBefore = Get-SourceHashes $sourcesDir
      $rawJob = [System.IO.File]::ReadAllText($jobFile.FullName)
      $resolved = $rawJob.Replace('{SRC}', (ConvertTo-JsonStringContent $sourcesDir)).Replace('{OUT}', (ConvertTo-JsonStringContent $outPath))
      $resolvedJob = Join-Path $dataDir ($case + '.job.json')
      Write-Utf8File $resolvedJob $resolved
      $run = Invoke-Engine -Arguments @('--media-export', $resolvedJob) -TimeoutSeconds 300
      $exitCode = $run.ExitCode
      $timedOut = $run.TimedOut
      $lastLine = Get-LastLine $run.StdOut
      if (-not $lastLine) { $lastLine = Get-LastLine $run.StdErr }
      $sourcesAfter = Get-SourceHashes $sourcesDir
      $sourcesUnchanged = Test-HashMapsEqual $sourcesBefore $sourcesAfter
      $exportOk = (-not $timedOut) -and ($exitCode -eq 0) -and $sourcesUnchanged -and (Test-Path -LiteralPath $outPath -PathType Leaf) -and ($lastLine -like 'EXPORT_OK*')
      if (-not $exportOk) {
        $errorText = "export failed (exit $exitCode): $lastLine"
      } else {
        $measured = Measure-Output -File $outPath -CaseName $case -ResultsDir $resultsDir
        $info = $measured.info
        $streams = $measured.streams
        $duration = $measured.duration
        $frames = $measured.frames
        $pixels = @($measured.pixels)
        $rms = @($measured.audio_rms_db)
      }
    } catch {
      $errorText = $_.Exception.Message
      $exportOk = $false
      if ($sourcesBefore.Count -gt 0) {
        try {
          $sourcesAfter = Get-SourceHashes $sourcesDir
          $sourcesUnchanged = Test-HashMapsEqual $sourcesBefore $sourcesAfter
        } catch {}
      }
    }

    $pass = $exportOk
    if (-not $pass -and -not $errorText) { $errorText = 'case did not pass' }
    $statusText = 'FAIL'
    if ($pass) { $statusText = 'PASS'; $errorText = '' }
    $streamCount = 0
    if ($null -ne $streams) { $streamCount = [int]$streams.video + [int]$streams.audio }
    $framePng = $null
    if ($null -ne $info) { $framePng = $case + '.png' }
    $result = [ordered]@{
      case = $case
      ok = [bool]$pass
      exit = $exitCode
      last_line = $lastLine
      timed_out = [bool]$timedOut
      sources_unchanged = [bool]$sourcesUnchanged
      source_sha256_before = $sourcesBefore
      source_sha256_after = $sourcesAfter
      info = $info
      streams = $streams
      duration = $duration
      frames = $frames
      frame_png = $framePng
      pixels = @($pixels)
      audio_rms_db = @($rms)
      error = $errorText
    }
    Write-Utf8File $resultPath ($result | ConvertTo-Json -Depth 12)
    $durText = ([double]$duration).ToString('0.000', $Invariant)
    Write-Host ("GOLDEN {0} {1} exit={2} frames={3} dur={4} streams={5}" -f $case, $statusText, $exitCode, $frames, $durText, $streamCount)
    $summaryCases += [ordered]@{
      case = $case
      pass = [bool]$pass
      exit = $exitCode
      last_line = $lastLine
      frames = $frames
      duration = $duration
      streams = $streamCount
      sources_unchanged = [bool]$sourcesUnchanged
    }
    if (-not $pass) { $failedCases++ }
  }
  $summary = [ordered]@{ passed = ($summaryCases.Count - $failedCases); failed = $failedCases; cases = @($summaryCases) }
  Write-Utf8File (Join-Path $resultsDir 'summary.json') ($summary | ConvertTo-Json -Depth 12)
  if ($failedCases -gt 0) { exit 1 } else { exit 0 }
}

function Invoke-Compare {
  if (-not $Against) { throw '-Against <other results dir> is required in compare mode' }
  $goldenResults = Join-Path $script:GoldenRoot 'results'
  if (-not (Test-Path -LiteralPath $goldenResults -PathType Container)) { throw "no results at $goldenResults; run -Mode run first" }
  $againstResults = [System.IO.Path]::GetFullPath($Against)
  if (-not (Test-Path -LiteralPath $againstResults -PathType Container)) { throw "no results at $againstResults" }
  $cases = @()
  $jobsDir = Join-Path $script:GoldenRoot 'jobs'
  if (Test-Path -LiteralPath $jobsDir -PathType Container) {
    foreach ($file in @(Get-ChildItem -LiteralPath $jobsDir -Filter '*.json' -File | Sort-Object Name)) {
      if (Test-CaseSelected $file.BaseName) { $cases += $file.BaseName }
    }
  } else {
    foreach ($file in @(Get-ChildItem -LiteralPath $goldenResults -Filter '*.json' -File | Where-Object { $_.Name -ne 'summary.json' } | Sort-Object Name)) {
      if (Test-CaseSelected $file.BaseName) { $cases += $file.BaseName }
    }
  }
  $cases = @($cases | Sort-Object -Unique)
  $anyDiff = $false
  foreach ($case in $cases) {
    $aPath = Join-Path $goldenResults ($case + '.json')
    $bPath = Join-Path $againstResults ($case + '.json')
    if (-not (Test-Path -LiteralPath $aPath -PathType Leaf) -or -not (Test-Path -LiteralPath $bPath -PathType Leaf)) {
      Write-Host ("DIFF {0} missing" -f $case)
      $anyDiff = $true
      continue
    }
    try {
      $a = Get-Content -Raw -LiteralPath $aPath | ConvertFrom-Json
      $b = Get-Content -Raw -LiteralPath $bPath | ConvertFrom-Json
    } catch {
      Write-Host ("DIFF {0} unreadable" -f $case)
      $anyDiff = $true
      continue
    }
    $diffs = @()
    if ([bool]$a.ok -ne [bool]$b.ok) {
      $diffs += 'status'
    } elseif (-not [bool]$a.ok) {
      if ([int]$a.exit -ne [int]$b.exit) { $diffs += 'exit' }
    } else {
      if ((Get-StreamsSignature $a) -ne (Get-StreamsSignature $b)) { $diffs += 'streams' }
      if ([Math]::Abs([double]$a.duration - [double]$b.duration) -gt 0.05) { $diffs += 'duration' }
      if ([int]$a.frames -ne [int]$b.frames) { $diffs += 'frames' }
      $aRms = @(Get-RmsList $a)
      $bRms = @(Get-RmsList $b)
      $audioDiff = $false
      if ($aRms.Count -ne $bRms.Count) { $audioDiff = $true }
      else {
        for ($i = 0; $i -lt $aRms.Count; $i++) {
          $x = $aRms[$i]
          $y = $bRms[$i]
          if (($null -eq $x) -and ($null -eq $y)) { continue }
          if (($null -eq $x) -or ($null -eq $y)) { $audioDiff = $true; break }
          if ([Math]::Abs([double]$x - [double]$y) -gt 0.5) { $audioDiff = $true; break }
        }
      }
      if ($audioDiff) { $diffs += 'audio' }
      if (-not (Test-PixelsClose $a $b 3)) { $diffs += 'pixels' }
    }
    if ($diffs.Count -eq 0) {
      Write-Host ("SAME {0}" -f $case)
    } else {
      Write-Host ("DIFF {0} {1}" -f $case, ($diffs -join ','))
      $anyDiff = $true
    }
  }
  if ($anyDiff) { exit 1 } else { exit 0 }
}

switch ($Mode) {
  'generate' { Invoke-Generate }
  'run' { Invoke-Run }
  'compare' { Invoke-Compare }
}
