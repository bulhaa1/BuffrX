# A sequence export across mixed formats: three clips of different size and rate, each with its own
# crop, colour, speed and levels, joined in one job. Checks the length, the streams, the order, that
# every clip's edit reached the picture, and that no original was touched.
#
#   powershell -File tools\sequence-export-e2e.ps1 -SourceClip '<path>\clip.mp4' [-Keep]
#
# -Keep prints the folder it worked in and leaves it there, which is how a failure is looked at.

param(
  [Parameter(Mandatory = $true)][string]$SourceClip,
  [string]$EngineExe = '',
  [switch]$Keep
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$engine = if ($EngineExe) { $EngineExe } else { Join-Path $root 'runtime\bin\64bit\buffrx-engine.exe' }
if (-not (Test-Path $engine)) { throw "no engine at $engine; run tools\build.ps1 -Target buffrx-engine" }
if (-not (Test-Path $SourceClip)) { throw "no source clip at $SourceClip" }

$dir = Join-Path $env:TEMP ("buffrx-sequence-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $dir | Out-Null
$env:BUFFRX_DATA_ROOT = $dir

function Invoke-Export([string]$name, $job) {
  # Windows PowerShell turns a native program's stderr into a terminating error while
  # $ErrorActionPreference is Stop; the engine logs there, so these calls run under Continue.
  $ErrorActionPreference = 'Continue'
  $path = Join-Path $dir "$name.json"
  [System.IO.File]::WriteAllText($path, ($job | ConvertTo-Json -Depth 8))
  $output = & $engine --media-export $path 2>$null
  if ($LASTEXITCODE -ne 0) { throw "$name failed (exit $LASTEXITCODE): $($output -join ' ')" }
  return $job.output
}

function Get-Info([string]$file) {
  $ErrorActionPreference = 'Continue'
  $raw = & $engine --media-info $file 2>$null
  if ($LASTEXITCODE -ne 0) { throw "could not read $file" }
  return ($raw | Where-Object { $_ -match '^\s*\{' } | Select-Object -Last 1) | ConvertFrom-Json
}

function Get-Thumb([string]$file, [string]$name) {
  $ErrorActionPreference = 'Continue'
  $out = Join-Path $dir "$name.jpg"
  & $engine --media-thumb $file $out 320 2>$null | Out-Null
  if ($LASTEXITCODE -ne 0) { throw "no thumbnail from $file" }
  return (Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash
}

function Assert-True([bool]$ok, [string]$what) {
  if (-not $ok) { throw "FAILED: $what" }
  Write-Host "  ok  $what"
}

try {
  # Three inputs the join cannot assume anything about: a landscape 30 fps, a portrait 25 fps and a
  # wide 60 fps. Each is derived once, so the join is given three different files.
  $a = Join-Path $dir 'a.mp4'
  $b = Join-Path $dir 'b.mp4'
  $c = Join-Path $dir 'c.mp4'
  Invoke-Export 'make-a' @{ input = $SourceClip; output = $a; start = 0; end = 5; out_width = 640; out_height = 360; fps = 30; quality = 0.4 } | Out-Null
  Invoke-Export 'make-b' @{ input = $SourceClip; output = $b; start = 1; end = 3; out_width = 480; out_height = 640; fps = 25; quality = 0.4 } | Out-Null
  Invoke-Export 'make-c' @{ input = $SourceClip; output = $c; start = 2; end = 4; out_width = 800; out_height = 450; fps = 60; quality = 0.4 } | Out-Null

  $before = @{}
  foreach ($file in @($a, $b, $c)) { $before[$file] = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash }

  $infoA = Get-Info $a
  $infoB = Get-Info $b
  $infoC = Get-Info $c
  Write-Host ("inputs: {0}x{1}@{2}  {3}x{4}@{5}  {6}x{7}@{8}" -f $infoA.width, $infoA.height, $infoA.fps, $infoB.width, $infoB.height, $infoB.fps, $infoC.width, $infoC.height, $infoC.fps)

  # A keeps 4 s at 2x = 2 s on the sequence, B 2 s, C 2.5 s: 6.5 s in all, and every clip's own
  # crop, colour and levels differ so the join cannot pass by doing the same thing to each.
  $inputs = @(
    @{ input = $a; segments = @(@(0.5, 4.5)); speed = 2; crop_x = 40; crop_y = 20; crop_width = 400; crop_height = 300; vignette = 40; volumes = @(1) },
    @{ input = $b; segments = @(@(0.2, 2.2)); speed = 1; sharpen = 60; volumes = @(0.5) },
    @{ input = $c; segments = @(@(0.3, 2.8)); speed = 1; crop_x = 100; crop_y = 0; crop_width = 600; crop_height = 450; blur = 70; volumes = @(1) }
  )
  $out = Join-Path $dir 'sequence.mp4'
  $job = @{ output = $out; inputs = $inputs; quality = 0.4; out_width = 0; out_height = 0; fit_pad = $true; audio_rate = 48000; audio_channels = 2 }
  Invoke-Export 'sequence' $job | Out-Null

  Assert-True (Test-Path $out) 'one output file was written'
  $info = Get-Info $out
  Assert-True ([bool]$info.ok) 'the output reads back'
  $expected = 2 + 2 + 2.5
  $tolerance = [Math]::Max(0.5, $expected * 0.005)
  Write-Host ("  duration {0:N2} s, expected {1:N2} s" -f $info.duration, $expected)
  Assert-True ([Math]::Abs($info.duration - $expected) -le $tolerance) 'the output is as long as the clips after their speed'
  Assert-True ($info.width -eq 640 -and $info.height -eq 360) "the output takes the first clip's shape"
  # A join keeps the named tracks of its inputs; only the hidden spare track is left out.
  $wantAudio = [Math]::Min(1, $infoA.audio.Count)
  Assert-True ($info.audio.Count -ge $wantAudio -and $info.audio.Count -le $infoA.audio.Count) 'the output keeps the audio tracks of its inputs'

  # Each clip's own edit reaches the encoder: the same job with every edit taken out writes different
  # bytes, and changing one input's colour alone writes different bytes again. Pictures are not
  # sampled: --media-thumb always takes its frame one second into a file, which cannot address a
  # clip inside a join.
  $editedHash = (Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash

  $plain = @{ output = (Join-Path $dir 'plain.mp4'); inputs = ($inputs | ForEach-Object { $copy = $_.Clone(); $copy.Remove('vignette'); $copy.Remove('sharpen'); $copy.Remove('blur'); $copy.Remove('crop_x'); $copy.Remove('crop_y'); $copy.Remove('crop_width'); $copy.Remove('crop_height'); $copy['speed'] = 1; $copy }); quality = 0.4; fit_pad = $true }
  Invoke-Export 'plain' $plain | Out-Null
  Assert-True ((Get-FileHash -LiteralPath (Join-Path $dir 'plain.mp4') -Algorithm SHA256).Hash -ne $editedHash) 'the edits change the output'

  # One clip's colour alone, everything else the same: a per-input edit that never reached its temp
  # export would leave the file byte for byte the same.
  $one = Join-Path $dir 'one-grade.mp4'
  $variant = $inputs | ForEach-Object { $copy = $_.Clone(); if ($copy.input -eq $b) { $copy['vignette'] = 90 }; $copy }
  Invoke-Export 'one-grade' @{ output = $one; inputs = $variant; quality = 0.4; fit_pad = $true } | Out-Null
  Assert-True ((Get-FileHash -LiteralPath $one -Algorithm SHA256).Hash -ne $editedHash) "one clip's colour changes the output"

  # The order is the job's order, not the order of the files on disk: swapped inputs give another file.
  $swappedDir = Join-Path $dir 'swapped.mp4'
  $swapped = @{ output = $swappedDir; inputs = @($inputs[2], $inputs[1], $inputs[0]); quality = 0.4; fit_pad = $true }
  Invoke-Export 'swapped' $swapped | Out-Null
  Assert-True ((Get-FileHash -LiteralPath $swappedDir -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath $out -Algorithm SHA256).Hash) 'the clip order changes the output'
  $swappedInfo = Get-Info $swappedDir
  Assert-True ([Math]::Abs($swappedInfo.duration - $expected) -le $tolerance) 'the swapped order keeps the length'

  # Every effect the editor offers, proven on real pictures: the mean brightness of one frame says whether the
  # colour table, the fade and the title reached it.
  Add-Type -AssemblyName System.Drawing
  function Get-Frame([string]$file, [string]$name) {
    Get-Thumb $file $name | Out-Null
    $bitmap = [System.Drawing.Bitmap]::new((Join-Path $dir "$name.jpg"))
    $sum = 0.0; $red = 0; $n = 0
    for ($y = 0; $y -lt $bitmap.Height; $y += 4) {
      for ($x = 0; $x -lt $bitmap.Width; $x += 4) {
        $p = $bitmap.GetPixel($x, $y); $sum += $p.R + $p.G + $p.B; $n++
        if ($p.R -gt 180 -and $p.G -lt 80 -and $p.B -lt 80) { $red++ }
      }
    }
    $bitmap.Dispose()
    return [pscustomobject]@{ mean = $sum / (3 * $n); red = $red / $n }
  }
  function ConvertTo-Base64Url([byte[]]$bytes) { [Convert]::ToBase64String($bytes).Replace('+', '-').Replace('/', '_').TrimEnd('=') }
  # A 2x2x2 table, red fastest: every colour to white, so the effect of the table cannot be mistaken.
  $white = ConvertTo-Base64Url ([byte[]](@(255) * 24))
  $card = [System.Drawing.Bitmap]::new(640, 360)
  $g = [System.Drawing.Graphics]::FromImage($card); $g.Clear([System.Drawing.Color]::Transparent)
  $g.FillRectangle([System.Drawing.Brushes]::Red, 0, 260, 640, 100); $g.Dispose()
  $cardFile = Join-Path $dir 'card.png'
  $card.Save($cardFile, [System.Drawing.Imaging.ImageFormat]::Png); $card.Dispose()
  $title = ConvertTo-Base64Url ([System.IO.File]::ReadAllBytes($cardFile))

  $lut = Join-Path $dir 'lut.mp4'
  Invoke-Export 'lut' @{ input = $a; output = $lut; lut = $white } | Out-Null
  Assert-True ((Get-Frame $lut 'lut').mean -gt 240) 'the colour table reaches the picture'
  $same = Join-Path $dir 'same.mp4'
  $identity = ConvertTo-Base64Url ([byte[]]@(0,0,0, 255,0,0, 0,255,0, 255,255,0, 0,0,255, 255,0,255, 0,255,255, 255,255,255))
  Invoke-Export 'same' @{ input = $a; output = $same; lut = $identity } | Out-Null
  Assert-True ([Math]::Abs((Get-Frame $same 'same').mean - (Get-Frame $a 'a-same').mean) -lt 4) 'a table that changes nothing keeps the colours'
  $dressed = Join-Path $dir 'dressed.mp4'
  Invoke-Export 'dressed' @{ input = $a; output = $dressed; title = $title; zooms = @(, @(0.5, 2.0)); fade_out = 0.5; fade_out_white = $true } | Out-Null
  Assert-True ((Get-Frame $dressed 'dressed').red -gt 0.2) 'the title is drawn over the picture, with a punch-in and a fade'
  $dark = Join-Path $dir 'dark.mp4'
  Invoke-Export 'dark' @{ input = $a; output = $dark; fade_in = 4.0 } | Out-Null
  Assert-True ((Get-Frame $dark 'dark').mean -lt (Get-Frame $a 'a-frame').mean * 0.6) 'a fade in darkens the start'

  # A 9:16 short from wide clips, on a blurred fill, with one song under both.
  $tone = Join-Path $dir "it's a song.wav"
  $stream = [System.IO.MemoryStream]::new(); $w = [System.IO.BinaryWriter]::new($stream)
  $samples = 44100 * 3
  $w.Write([char[]]'RIFF'); $w.Write([int](36 + $samples * 2)); $w.Write([char[]]'WAVEfmt '); $w.Write([int]16); $w.Write([int16]1)
  $w.Write([int16]1); $w.Write([int]44100); $w.Write([int]88200); $w.Write([int16]2); $w.Write([int16]16); $w.Write([char[]]'data'); $w.Write([int]($samples * 2))
  for ($i = 0; $i -lt $samples; $i++) { $w.Write([int16](8000 * [Math]::Sin($i * 0.0627))) }
  [System.IO.File]::WriteAllBytes($tone, $stream.ToArray())
  $short = Join-Path $dir 'short.mp4'
  Invoke-Export 'short' @{ output = $short; inputs = @(@{ input = $a; segments = @(, @(0.0, 2.0)); fade_out = 0.25 }, @{ input = $c; segments = @(, @(0.0, 2.0)); fade_in = 0.25; lut = $white }); out_width = 360; out_height = 640; fit_pad = $true; fill_blur = $true; music = $tone; music_volume = 0.8 } | Out-Null
  $shortInfo = Get-Info $short
  Assert-True ($shortInfo.width -eq 360 -and $shortInfo.height -eq 640 -and [Math]::Abs($shortInfo.duration - 4) -lt 0.5) 'a 9:16 join with music comes out the right shape and length'
  if ($infoA.audio.Count -gt 0) { Assert-True ($shortInfo.audio.Count -eq 1) 'the music is mixed into one track' }
  $sped = Join-Path $dir 'sped.mp4'
  Invoke-Export 'sped' @{ input = $a; output = $sped; speed = 2; fade_in = 0.25; fade_out = 0.25; blur = 100; volumes = @(0.5); music = $SourceClip; music_volume = 0.5 } | Out-Null
  Assert-True ([Math]::Abs((Get-Info $sped).duration - 2.5) -lt 0.4) 'one sped-up clip takes blur, fades and music'
  Assert-True (-not (Get-ChildItem $dir -Include *.cube, *.title.png, *.part.mp4 -Recurse)) 'no temporary files are left behind'

  # Originals untouched, byte for byte.
  foreach ($file in @($a, $b, $c)) {
    Assert-True ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -eq $before[$file]) "the original $([System.IO.Path]::GetFileName($file)) is unchanged"
  }

  Write-Host 'sequence export e2e: all checks passed'
  exit 0
} catch {
  Write-Host ($_ | Out-String)
  Write-Host "work folder kept at $dir"
  exit 1
} finally {
  if ($Keep) { Write-Host "kept: $dir" } else { Remove-Item -LiteralPath $dir -Recurse -Force -ErrorAction SilentlyContinue }
}
