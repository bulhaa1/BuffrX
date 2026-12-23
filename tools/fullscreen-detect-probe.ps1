# Live check of exclusive-fullscreen detection at non-native resolutions. The "game" is our own build\buffrx-present-loop.exe
# (real DXGI exclusive fullscreen with a real display-mode switch: --exclusive 1 --mode-width W --mode-height H). A private engine
# on its own data root and pipe, with game detection on (only our own window is ever a fullscreen game here), reads what it sees in the foreground (`game.state` observed.fullscreen
# and observed.exclusive). Each case takes the screen for about 10 s; the desktop mode is restored when the loop ends.
#   powershell -File tools\fullscreen-detect-probe.ps1 [-Modes 1920x1080,1280x720,1024x768]
param([string[]]$Modes = @('1920x1080', '1680x1050', '1280x720', '1024x768'), [int]$SettleSeconds = 6)

$repo = Split-Path -Parent $PSScriptRoot
$run = Join-Path $repo ('work\fullscreen-probe\run-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
$bin = Join-Path $run 'bin'; $data = Join-Path $run 'data'
New-Item -ItemType Directory -Force -Path $bin, "$data\logs", "$data\clips", "$data\screenshots" | Out-Null
Copy-Item (Join-Path $repo 'build\buffrx-engine.exe') $bin -Force
Get-ChildItem (Join-Path $repo 'runtime\bin\64bit\*.dll') | Copy-Item -Destination $bin -Force
Copy-Item (Join-Path $repo 'build\buffrx-present-loop.exe') $bin -Force
$cfg = @{ config_version = 7; start_buffering = $false; auto_game_capture = $true; game_only = $false; timeline_minutes = 0; capture_mode = 'display'
          clips_dir = ("$data\clips" -replace '\\', '/'); screenshots_dir = ("$data\screenshots" -replace '\\', '/') }
$cfg | ConvertTo-Json -Compress | Set-Content (Join-Path $data 'config.json') -Encoding UTF8 -NoNewline
$failures = 0; $started = New-Object System.Collections.Generic.List[int]
function Say([string]$t, [bool]$ok = $true) { if (-not $ok) { $script:failures++ }; $t }

$busy = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -match 'Discovery|FPSAim|cs2|Marvel|ROB RUN|Easy|BattlEye|vgc' })
if ($busy.Count) { Say ("FAIL a real game is running ({0}); not taking the screen" -f $busy[0].ProcessName) $false; "0 case(s) run"; return }

$pipe = 'buffrx-fsprobe-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$env:BUFFRX_DATA_ROOT = $data; $env:BUFFRX_PIPE = $pipe; $env:BUFFRX_RUNTIME_ROOT = Join-Path $repo 'runtime'
$engine = Start-Process -FilePath (Join-Path $bin 'buffrx-engine.exe') -WorkingDirectory $bin -PassThru -WindowStyle Minimized
$started.Add($engine.Id)
function Ask([string]$cmd) { & (Join-Path $repo 'tools\engine-ask.ps1') $cmd '{}' 2>&1 | Out-String }
function Observed() { try { ((Ask 'game.state') | ConvertFrom-Json).data.observed } catch { $null } }
Add-Type -MemberDefinition '[StructLayout(LayoutKind.Sequential, CharSet=CharSet.Ansi)] public struct DM { [MarshalAs(UnmanagedType.ByValTStr, SizeConst=32)] public string n; public short sv, dv, ds, de; public int f; public int px, py, o, dfo; public short c, dc, ym, tt, col; [MarshalAs(UnmanagedType.ByValTStr, SizeConst=32)] public string fn; public short lp; public int bpp, w, h, df, freq; public int p1, p2, p3, p4, p5, p6, p7, p8; } [DllImport("user32.dll", CharSet=CharSet.Ansi)] public static extern bool EnumDisplaySettings(string d, int m, ref DM dm);' -Name D -Namespace Fs -ErrorAction SilentlyContinue
function Mode() { 'n/a' }  # the verdict is what is checked; the mode itself is shown in the loop output
function Run-Case([string]$name, [string[]]$loopArgs, [bool]$wantFull, [bool]$wantExcl) {
  $out = Join-Path $run ("$name.txt")
  $p = Start-Process -FilePath (Join-Path $bin 'buffrx-present-loop.exe') -WorkingDirectory $bin -ArgumentList $loopArgs -PassThru -RedirectStandardOutput $out
  $started.Add($p.Id)
  Start-Sleep -Seconds $SettleSeconds
  $mode = Mode; $o = Observed
  $loopText = if (Test-Path $out) { (Get-Content $out -Raw) } else { '' }
  $excActive = $loopText -match 'PRESENT_LOOP_EXCLUSIVE active=1'
  $line = "{0,-22} display mode now {1,-10} exe={2} fullscreen={3} exclusive={4}" -f $name, $mode, $o.exe, $o.fullscreen, $o.exclusive
  if ($loopArgs -contains '--exclusive' -and -not $excActive) { Say "NOT RUN $name (the loop could not enter exclusive mode: $($loopText.Trim()))"; Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue; Start-Sleep -Seconds 3; return }
  $ok = ($o.fullscreen -eq $wantFull) -and ($o.exclusive -eq $wantExcl) -and ($o.exe -like '*present-loop*' -or -not $wantFull)
  Say ("{0} {1}  (wanted fullscreen={2} exclusive={3})" -f $(if ($ok) { 'ok  ' } else { 'FAIL' }), $line, $wantFull, $wantExcl) $ok
  Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue; Start-Sleep -Seconds 4
}
# Negative control for the "plain borderless window at the monitor origin" rule: an ordinary borderless Windows Forms window of a
# game-like size, anchored at the origin and in front, on the desktop's own mode with no exclusive Direct3D. It must NOT be a game.
function Run-FormCase([int]$w, [int]$h) {
  $script = Join-Path $run "form-$w.ps1"
  Set-Content $script -Encoding UTF8 -Value @"
Add-Type -AssemblyName System.Windows.Forms
`$f = New-Object Windows.Forms.Form
`$f.FormBorderStyle = 'None'; `$f.StartPosition = 'Manual'; `$f.Location = New-Object Drawing.Point(0, 0)
`$f.Size = New-Object Drawing.Size($w, $h); `$f.TopMost = `$true; `$f.BackColor = 'DarkSlateBlue'
`$f.Add_Shown({ `$f.Activate() })
`$t = New-Object Windows.Forms.Timer; `$t.Interval = 40000; `$t.Add_Tick({ `$f.Close() }); `$t.Start()
[Windows.Forms.Application]::Run(`$f)
"@
  $p = Start-Process powershell -ArgumentList '-NoProfile', '-STA', '-File', $script -PassThru -WindowStyle Hidden
  $started.Add($p.Id)
  Start-Sleep -Seconds $SettleSeconds
  $o = Observed
  $ok = ($o.fullscreen -eq $false) -and ($o.exclusive -eq $false)
  Say ("{0} {1,-22} foreground exe={2} fullscreen={3} exclusive={4}  (wanted fullscreen=False exclusive=False: a plain window is not a game)" -f $(if ($ok) { 'ok  ' } else { 'FAIL' }), "borderless-form-${w}x${h}", $o.exe, $o.fullscreen, $o.exclusive) $ok
  Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue; Start-Sleep -Seconds 2
}
try {
  $ready = $false; for ($i = 0; $i -lt 40 -and -not $ready; $i++) { Start-Sleep -Milliseconds 500; $ready = (Ask 'hello') -match '"ok":true' }
  if (-not $ready) { Say 'FAIL private engine did not answer' $false } else {
    "desktop mode before: $(Mode)"
    Run-Case 'windowed-1280x720' @('--seconds', '40', '--width', '1280', '--height', '720', '--cap', '60') $false $false
    Run-FormCase 800 600
    Run-FormCase 1280 720
    Run-Case 'borderless-native' @('--seconds', '40', '--fullscreen', '1', '--cap', '60') $true $false
    Run-Case 'exclusive-native' @('--seconds', '40', '--exclusive', '1', '--cap', '60') $true $true
    foreach ($m in $Modes) { $w, $h = $m -split 'x'; Run-Case "exclusive-$m" @('--seconds', '40', '--exclusive', '1', '--mode-width', $w, '--mode-height', $h, '--cap', '60') $true $true }
    "desktop mode after: $(Mode)"
  }
} finally {
  foreach ($id in $started) { Stop-Process -Id $id -Force -ErrorAction SilentlyContinue }
  Remove-Item Env:BUFFRX_DATA_ROOT, Env:BUFFRX_PIPE, Env:BUFFRX_RUNTIME_ROOT -ErrorAction SilentlyContinue
  $alive = @($started | Where-Object { Get-Process -Id $_ -ErrorAction SilentlyContinue })
  "PIDs started: $($started -join ', '); still alive: $($alive.Count)"
}
"$failures failure(s). Run folder: work\fullscreen-probe\$(Split-Path -Leaf $run)"
