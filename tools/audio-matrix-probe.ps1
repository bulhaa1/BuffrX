# Audio routing matrix probe: measures what BuffrX actually writes to every audio track.
#
#   powershell -File tools\audio-matrix-probe.ps1 -EngineDir build-hdr -Cases all
#
# A private copy of the engine runs against its own data root and pipe. The only audio endpoint it
# records is VB-CABLE (a friendly name containing CABLE); the fixture renders its tone to that endpoint
# with device=CABLE. The microphone is only BUFFRX_TEST_MIC_FILE=<generated wav>, never a real device.
# The group-layout backup slot is limited to the fixture PID with BUFFRX_TEST_SPARE_PID.
param(
  [string]$EngineDir = 'build-hdr',
  [string]$FixtureDir = '',
  [string]$OutDir = '',
  [string[]]$Cases = @('all'),
  [string]$FfmpegExe = ''
)

$ErrorActionPreference = 'Stop'
$script:Repo = Split-Path -Parent $PSScriptRoot
$script:RuntimeRoot = Join-Path $script:Repo 'runtime'
$script:RuntimeBin = Join-Path $script:RuntimeRoot 'bin\64bit'
$script:Utf8 = New-Object System.Text.UTF8Encoding($false)
$script:Failures = 0
$script:PipeSeq = 0
$script:EngineProcesses = @()
$script:FixtureProcesses = @()
$script:StoppedFixtureIds = @{}
$script:ToolProcess = $null
$script:PresentLoop = $null
$script:CableOutputId = ''
$script:CableInputId = ''
$script:FixtureAmplitude = 0.05
$script:ExpectedToneDb = 20.0 * [Math]::Log10($script:FixtureAmplitude / [Math]::Sqrt(2.0))

function Fail-Startup([string]$why) {
  Write-Host ('audio matrix probe: FAIL ' + $why)
  exit 1
}

if (-not $OutDir) {
  $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
  $OutDir = Join-Path $env:TEMP ('buffrx-audio-matrix-' + $stamp)
}
if (-not [IO.Path]::IsPathRooted($OutDir)) { $OutDir = Join-Path (Get-Location).Path $OutDir }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$script:OutDir = (Resolve-Path -LiteralPath $OutDir).Path
$script:MeasureDir = Join-Path $script:OutDir 'measure'
$script:ResultsPath = Join-Path $script:OutDir 'results.txt'
New-Item -ItemType Directory -Force -Path $script:MeasureDir | Out-Null
[IO.File]::WriteAllText($script:ResultsPath, '', $script:Utf8)

if (-not $EngineDir) { $EngineDir = 'build-hdr' }
if (-not [IO.Path]::IsPathRooted($EngineDir)) { $EngineDir = Join-Path $script:Repo $EngineDir }
if (-not (Test-Path -LiteralPath $EngineDir -PathType Container)) { Fail-Startup ('EngineDir not found: ' + $EngineDir) }
$script:EngineDir = (Resolve-Path -LiteralPath $EngineDir).Path

if (-not $FixtureDir) { $FixtureDir = $script:EngineDir }
if (-not [IO.Path]::IsPathRooted($FixtureDir)) { $FixtureDir = Join-Path $script:Repo $FixtureDir }
if (-not (Test-Path -LiteralPath $FixtureDir -PathType Container)) { Fail-Startup ('FixtureDir not found: ' + $FixtureDir) }
$script:FixtureDir = (Resolve-Path -LiteralPath $FixtureDir).Path

$srcEngine = Join-Path $script:EngineDir 'buffrx-engine.exe'
$fixtureExePath = Join-Path $script:FixtureDir 'buffrx-audio-fixture.exe'
$loopExePath = Join-Path $script:FixtureDir 'buffrx-present-loop.exe'
$muxerPath = Join-Path $script:RuntimeBin 'obs-ffmpeg-mux.exe'
if (-not (Test-Path -LiteralPath $srcEngine)) { Fail-Startup ('buffrx-engine.exe not found in EngineDir: ' + $script:EngineDir) }
if (-not (Test-Path -LiteralPath $fixtureExePath)) { Fail-Startup ('buffrx-audio-fixture.exe not found in FixtureDir: ' + $script:FixtureDir) }
if (-not (Test-Path -LiteralPath $loopExePath)) { Fail-Startup ('buffrx-present-loop.exe not found in FixtureDir: ' + $script:FixtureDir) }
if (-not (Test-Path -LiteralPath $muxerPath)) { Fail-Startup ('obs-ffmpeg-mux.exe not found in runtime\bin\64bit') }

if (-not $FfmpegExe) {
  if ($env:BUFFRX_FFMPEG_DIR) { $FfmpegExe = Join-Path $env:BUFFRX_FFMPEG_DIR 'ffmpeg.exe' }
}
if (-not $FfmpegExe) {
  Fail-Startup 'FfmpegExe is required: set BUFFRX_FFMPEG_DIR to the folder holding ffmpeg.exe or pass -FfmpegExe <path>.'
}
if (-not (Test-Path -LiteralPath $FfmpegExe)) { Fail-Startup ('ffmpeg.exe not found: ' + $FfmpegExe) }
$script:FfmpegExe = (Resolve-Path -LiteralPath $FfmpegExe).Path

$binDir = Join-Path $script:OutDir 'bin'
New-Item -ItemType Directory -Force -Path $binDir | Out-Null
Get-ChildItem -LiteralPath $script:EngineDir -File | Where-Object { $_.Extension -ieq '.exe' -or $_.Extension -ieq '.dll' } |
  ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $binDir $_.Name) -Force }
Copy-Item -LiteralPath $muxerPath -Destination (Join-Path $binDir 'obs-ffmpeg-mux.exe') -Force
$script:EngineExe = Join-Path $binDir 'buffrx-engine.exe'
if (-not (Test-Path -LiteralPath $script:EngineExe)) { Fail-Startup ('copied engine missing: ' + $script:EngineExe) }
$script:FixturePrefix = 'mxprobe' + [Guid]::NewGuid().ToString('N').Substring(0, 8)
$script:MatrixAppExe = Join-Path $binDir ($script:FixturePrefix + '-app.exe')
$script:MatrixApp2Exe = Join-Path $binDir ($script:FixturePrefix + '-app2.exe')
$script:Matrix880Exe = Join-Path $binDir ($script:FixturePrefix + '-880.exe')
$script:MatrixHoldExe = Join-Path $binDir ($script:FixturePrefix + '-hold.exe')
foreach ($copy in @($script:MatrixAppExe, $script:MatrixApp2Exe, $script:Matrix880Exe, $script:MatrixHoldExe)) {
  Copy-Item -LiteralPath $fixtureExePath -Destination $copy -Force
}
$script:MatrixAppName = [IO.Path]::GetFileName($script:MatrixAppExe).ToLowerInvariant()
$script:MatrixApp2Name = [IO.Path]::GetFileName($script:MatrixApp2Exe).ToLowerInvariant()
$script:Matrix880Name = [IO.Path]::GetFileName($script:Matrix880Exe).ToLowerInvariant()

if (-not ('MatrixProbeNative' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading.Tasks;
public static class MatrixProbeNative {
  public delegate bool EnumProc(IntPtr hwnd, IntPtr lparam);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr lparam);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
  [DllImport("user32.dll")] static extern IntPtr SendMessageTimeout(IntPtr hwnd, uint msg, IntPtr wp, IntPtr lp, uint flags, uint timeout, out IntPtr result);
  public static void EndSession(uint target) {
    EnumWindows(delegate(IntPtr h, IntPtr l) {
      uint p; GetWindowThreadProcessId(h, out p);
      if (p == target) { IntPtr r; SendMessageTimeout(h, 0x0016, (IntPtr)1, IntPtr.Zero, 2, 3000, out r); }
      return true;
    }, IntPtr.Zero);
  }
  static void Write(Stream s, string payload) {
    byte[] body = Encoding.UTF8.GetBytes(payload);
    s.Write(BitConverter.GetBytes((uint)body.Length), 0, 4);
    s.Write(body, 0, body.Length);
    s.Flush();
  }
  static string Read(Stream s) {
    while (true) {
      byte[] head = new byte[4]; int n = 0;
      while (n < 4) { int r = s.Read(head, n, 4 - n); if (r <= 0) throw new IOException("the engine closed the pipe"); n += r; }
      uint length = BitConverter.ToUInt32(head, 0);
      byte[] body = new byte[length]; n = 0;
      while (n < length) { int r = s.Read(body, n, (int)length - n); if (r <= 0) throw new IOException("the engine closed the pipe"); n += r; }
      string text = Encoding.UTF8.GetString(body);
      if (text.Contains("\"event\"")) continue;
      return text;
    }
  }
  static string Escape(string text) {
    StringBuilder b = new StringBuilder("\"");
    foreach (char c in text) {
      if (c == '"' || c == '\\') b.Append('\\').Append(c);
      else if (c == '\n') b.Append("\\n");
      else if (c == '\r') b.Append("\\r");
      else b.Append(c);
    }
    b.Append('"');
    return b.ToString();
  }
  public static string Ask(string pipeName, string payload, int ms) {
    try {
      using (NamedPipeClientStream pipe = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous)) {
        pipe.Connect(3000);
        Write(pipe, payload);
        Task<string> reply = Task.Run(() => Read(pipe));
        if (!reply.Wait(ms)) return "{\"ok\":false,\"error\":\"no reply in time\"}";
        return reply.Result;
      }
    } catch (Exception ex) {
      return "{\"ok\":false,\"error\":" + Escape(ex.Message) + "}";
    }
  }
}
'@
}
if (-not ('MatrixProbeDsp' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
public static class MatrixProbeDsp {
  public static double[] PcmStats(byte[] pcm, int sampleRate) {
    int n = pcm.Length / 4;
    if (n > sampleRate) n = sampleRate;
    if (n <= 0) return new double[] { -200.0, -200.0, 0.0 };
    double sum = 0.0, peak = 0.0;
    for (int i = 0; i < n; i++) {
      double v = BitConverter.ToSingle(pcm, i * 4);
      if (double.IsNaN(v) || double.IsInfinity(v)) v = 0.0;
      sum += v * v;
      double a = Math.Abs(v);
      if (a > peak) peak = a;
    }
    double rms = Math.Sqrt(sum / n);
    double rmsDb = rms > 0.0 ? 20.0 * Math.Log10(rms) : -200.0;
    double peakDb = peak > 0.0 ? 20.0 * Math.Log10(peak) : -200.0;
    if (double.IsNaN(rmsDb) || double.IsInfinity(rmsDb)) rmsDb = -200.0;
    if (double.IsNaN(peakDb) || double.IsInfinity(peakDb)) peakDb = -200.0;
    return new double[] { rmsDb, peakDb, (double)n };
  }
  public static double[] ToneDb(byte[] pcm, double[] freqs, int sampleRate) {
    int n = pcm.Length / 4;
    if (n > sampleRate) n = sampleRate;
    double[] result = new double[freqs.Length];
    for (int f = 0; f < freqs.Length; f++) {
      if (n <= 0) { result[f] = -200.0; continue; }
      double w = 2.0 * Math.PI * freqs[f] / sampleRate;
      double coeff = 2.0 * Math.Cos(w);
      double s1 = 0.0, s2 = 0.0;
      for (int i = 0; i < n; i++) {
        double v = BitConverter.ToSingle(pcm, i * 4);
        if (double.IsNaN(v) || double.IsInfinity(v)) v = 0.0;
        double s0 = v + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
      }
      double mag2 = s1 * s1 + s2 * s2 - coeff * s1 * s2;
      if (mag2 < 0.0) mag2 = 0.0;
      double mag = Math.Sqrt(mag2);
      double rms = Math.Sqrt(2.0) * mag / n;
      double db = rms > 0.0 ? 20.0 * Math.Log10(rms) : -200.0;
      if (double.IsNaN(db) || double.IsInfinity(db) || db < -200.0) db = -200.0;
      result[f] = db;
    }
    return result;
  }
}
'@
}

function Quote-Arg([string]$value) {
  if ($null -eq $value) { return '""' }
  if ($value -match '[\s"]') { return '"' + ($value -replace '"', '\"') + '"' }
  return $value
}

function Invoke-ProcessFile([string]$Exe, [string[]]$Arguments, [string]$WorkingDirectory, [int]$TimeoutSec, [hashtable]$EnvVars = @{}) {
  $tag = [Guid]::NewGuid().ToString('N').Substring(0, 10)
  $outFile = Join-Path $script:MeasureDir ('p-' + $tag + '.out')
  $errFile = Join-Path $script:MeasureDir ('p-' + $tag + '.err')
  $saved = @{}
  foreach ($key in @($EnvVars.Keys)) {
    $saved[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
    [Environment]::SetEnvironmentVariable($key, [string]$EnvVars[$key], 'Process')
  }
  $argLine = ((@($Arguments) | ForEach-Object { Quote-Arg ([string]$_) }) -join ' ')
  $proc = $null
  try {
    $proc = Start-Process -FilePath $Exe -ArgumentList $argLine -WorkingDirectory $WorkingDirectory -PassThru -WindowStyle Hidden `
      -RedirectStandardOutput $outFile -RedirectStandardError $errFile
  } catch {
    foreach ($key in @($EnvVars.Keys)) {
      if ($null -eq $saved[$key]) { [Environment]::SetEnvironmentVariable($key, $null, 'Process') }
      else { [Environment]::SetEnvironmentVariable($key, [string]$saved[$key], 'Process') }
    }
    return [pscustomobject]@{ ExitCode = -1; TimedOut = $false; Text = ('start failed: ' + $_.Exception.Message) }
  }
  $exited = $false
  try { $exited = $proc.WaitForExit($TimeoutSec * 1000) } catch { $exited = $false }
  if (-not $exited) {
    try { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } catch { }
    try { $proc.WaitForExit(5000) | Out-Null } catch { }
  }
  $text = (Get-Content -LiteralPath $outFile -Raw -ErrorAction SilentlyContinue)
  if ($null -eq $text) { $text = '' }
  $errText = (Get-Content -LiteralPath $errFile -Raw -ErrorAction SilentlyContinue)
  if ($null -ne $errText) { $text = $text + "`n" + $errText }
  $code = -1
  if ($proc) { try { if ($proc.HasExited) { $code = $proc.ExitCode } } catch { $code = -1 } }
  Remove-Item -LiteralPath $outFile, $errFile -Force -ErrorAction SilentlyContinue
  foreach ($key in @($EnvVars.Keys)) {
    if ($null -eq $saved[$key]) { [Environment]::SetEnvironmentVariable($key, $null, 'Process') }
    else { [Environment]::SetEnvironmentVariable($key, [string]$saved[$key], 'Process') }
  }
  return [pscustomobject]@{ ExitCode = [int]$code; TimedOut = (-not $exited); Text = $text }
}

function Invoke-Ffmpeg([string[]]$Arguments, [int]$TimeoutSec = 120) {
  return (Invoke-ProcessFile $script:FfmpegExe $Arguments $script:OutDir $TimeoutSec @{})
}

function Invoke-FfmpegPcm([string]$File, [int]$StreamIndex, [double]$StartSec, [double]$LengthSec, [string]$AudioFilter = '') {
  $tag = [Guid]::NewGuid().ToString('N').Substring(0, 10)
  $pcmFile = Join-Path $script:MeasureDir ('pcm-' + $tag + '.f32')
  $ffArgs = @('-y', '-hide_banner', '-nostats', '-v', 'error')
  if ($StartSec -gt 0.0) { $ffArgs += @('-ss', $StartSec.ToString('0.######', [Globalization.CultureInfo]::InvariantCulture)) }
  if ($LengthSec -gt 0.0) { $ffArgs += @('-t', $LengthSec.ToString('0.######', [Globalization.CultureInfo]::InvariantCulture)) }
  $ffArgs += @('-i', $File, '-map', ('0:a:' + $StreamIndex))
  if ($AudioFilter) { $ffArgs += @('-af', $AudioFilter) }
  $ffArgs += @('-ac', '1', '-ar', '48000', '-f', 'f32le', $pcmFile)
  $r = Invoke-Ffmpeg $ffArgs 180
  $bytes = [byte[]]@()
  if ($r.ExitCode -eq 0 -and (Test-Path -LiteralPath $pcmFile)) {
    try { $bytes = [IO.File]::ReadAllBytes($pcmFile) } catch { $bytes = [byte[]]@() }
  }
  Remove-Item -LiteralPath $pcmFile -Force -ErrorAction SilentlyContinue
  return $bytes
}

function Invoke-EngineTool([string]$DataRoot, [string[]]$Arguments, [int]$TimeoutSec = 120) {
  $envs = @{ BUFFRX_DATA_ROOT = $DataRoot; BUFFRX_RUNTIME_ROOT = $script:RuntimeRoot }
  return (Invoke-ProcessFile $script:EngineExe $Arguments $script:RuntimeBin $TimeoutSec $envs)
}

function Ask-Engine([string]$PipeName, [string]$Command, $Arguments = @{}, [int]$TimeoutMs = 60000) {
  $json = ''
  if ($Arguments -is [string]) { $json = $Arguments }
  else { $json = ($Arguments | ConvertTo-Json -Depth 16 -Compress) }
  if (-not $json) { $json = '{}' }
  $payload = '{"id":1,"cmd":"' + $Command + '","args":' + $json + '}'
  $raw = [MatrixProbeNative]::Ask($PipeName, $payload, $TimeoutMs)
  try { return ($raw | ConvertFrom-Json) }
  catch { return [pscustomobject]@{ ok = $false; error = ('bad reply: ' + $raw) } }
}

function Wait-Until([scriptblock]$Condition, [int]$TimeoutSec, [int]$PollMs = 250) {
  $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSec)
  while ([DateTime]::UtcNow -lt $deadline) {
    try { if (& $Condition) { return $true } } catch { }
    Start-Sleep -Milliseconds $PollMs
  }
  return $false
}

function Stop-EngineProcess($Engine) {
  if ($null -eq $Engine) { return }
  if ($Engine.Stopped) { return }
  $Engine.Stopped = $true
  $proc = $Engine.Process
  if ($null -eq $proc) { return }
  try {
    if (-not $proc.HasExited) {
      try { [MatrixProbeNative]::EndSession([uint32]$proc.Id) } catch { }
      try { $proc.WaitForExit(15000) | Out-Null } catch { }
    }
    if (-not $proc.HasExited) {
      try { Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue } catch { }
      try { $proc.WaitForExit(5000) | Out-Null } catch { }
    }
  } catch { }
}

function Stop-FixtureProcess($Proc) {
  if ($null -eq $Proc) { return }
  $fixtureKey = [string]$Proc.Id
  if ($script:StoppedFixtureIds.ContainsKey($fixtureKey)) { return }
  $script:StoppedFixtureIds[$fixtureKey] = $true
  try {
    if (-not $Proc.HasExited) {
      try { $Proc.StandardInput.WriteLine('quit'); $Proc.StandardInput.Flush() } catch { }
      try { $Proc.WaitForExit(2000) | Out-Null } catch { }
    }
    if (-not $Proc.HasExited) {
      try { Stop-Process -Id $Proc.Id -Force -ErrorAction SilentlyContinue } catch { }
      try { $Proc.WaitForExit(3000) | Out-Null } catch { }
    }
  } catch { }
}

function Start-FixtureProcess([string]$ExePath, [string]$Mode, [double]$Frequency, [string]$Device = 'CABLE') {
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $ExePath
  $psi.Arguments = ($Mode + ' ' + $Frequency.ToString([Globalization.CultureInfo]::InvariantCulture) + ' device=' + $Device)
  $psi.WorkingDirectory = Split-Path -Parent $ExePath
  $psi.UseShellExecute = $false
  $psi.CreateNoWindow = $true
  $psi.RedirectStandardInput = $true
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  $psi.EnvironmentVariables['BUFFRX_FIXTURE_AMPLITUDE'] = '0.05'
  $proc = [System.Diagnostics.Process]::Start($psi)
  Start-Sleep -Milliseconds 700
  if ($proc.HasExited) {
    $err = ''
    try { $err = $proc.StandardError.ReadToEnd() } catch { }
    throw ('audio fixture could not start (' + $ExePath + '): ' + $err.Trim())
  }
  $script:FixtureProcesses += $proc
  return $proc
}

function Start-PrivateEngine([string]$Name, [string]$DataRoot, [hashtable]$Config, [hashtable]$ExtraEnv = @{}) {
  New-Item -ItemType Directory -Force -Path $DataRoot, (Join-Path $DataRoot 'clips'), (Join-Path $DataRoot 'screenshots'), (Join-Path $DataRoot 'clips\Screenshots') | Out-Null
  $configFile = Join-Path $DataRoot 'config.json'
  # Safety gate: never start an engine that could record the owner's microphone or sound.
  $micOn = [bool]$Config.mic_enabled -or @($Config.audio_sources | Where-Object { $_.kind -eq 'input' -and $_.enabled }).Count -gt 0
  if ($micOn -and -not $ExtraEnv.ContainsKey('BUFFRX_TEST_MIC_FILE')) { throw "unsafe config ($Name): microphone without BUFFRX_TEST_MIC_FILE" }
  $device = [string]$Config.desktop_device
  $defaultDevice = ($device -eq '' -or $device -eq 'default')
  $groupOn = [bool]$Config.mixer_enabled -and @($Config.audio_sources | Where-Object { $_.kind -eq 'desktop' -and $_.enabled }).Count -gt 0
  $oldFile = -not $Config.mixer_enabled -and $null -ne $Config.config_version -and [int]$Config.config_version -lt 14
  $widens = $groupOn -or ($oldFile -and ([string]$Config.audio_capture_mode -ne 'desktop' -or ($Config.desktop_enabled -and $defaultDevice)))
  if ($widens -and -not ($ExtraEnv.ContainsKey('BUFFRX_TEST_AUTO_ONLY') -and $ExtraEnv.ContainsKey('BUFFRX_TEST_SPARE_PID'))) {
    throw "unsafe config ($Name): PC sound without BUFFRX_TEST_AUTO_ONLY and BUFFRX_TEST_SPARE_PID"
  }
  if (-not $widens -and $Config.desktop_enabled -and $defaultDevice -and -not $Config.mixer_enabled) { throw "unsafe config ($Name): default output loopback" }
  if ([string]$Config.audio_capture_mode -eq 'auto') { throw "unsafe config ($Name): auto mode" }
  [IO.File]::WriteAllText($configFile, ($Config | ConvertTo-Json -Depth 14), $script:Utf8)
  $script:PipeSeq++
  $pipe = 'buffrx-audio-matrix-' + $PID + '-' + $script:PipeSeq + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 6)
  $envs = @{
    BUFFRX_DATA_ROOT = $DataRoot
    BUFFRX_PIPE = $pipe
    BUFFRX_RUNTIME_ROOT = $script:RuntimeRoot
  }
  foreach ($key in @($ExtraEnv.Keys)) { $envs[$key] = $ExtraEnv[$key] }
  $saved = @{}
  foreach ($key in @($envs.Keys)) {
    $saved[$key] = [Environment]::GetEnvironmentVariable($key, 'Process')
    [Environment]::SetEnvironmentVariable($key, [string]$envs[$key], 'Process')
  }
  # Never inherit a test microphone or backup restriction from the caller unless this run asked for it.
  foreach ($clear in @('BUFFRX_TEST_MIC_FILE', 'BUFFRX_TEST_SPARE_PID', 'BUFFRX_TEST_AUTO_ONLY')) {
    if (-not $envs.ContainsKey($clear)) {
      if (-not $saved.ContainsKey($clear)) { $saved[$clear] = [Environment]::GetEnvironmentVariable($clear, 'Process') }
      [Environment]::SetEnvironmentVariable($clear, $null, 'Process')
    }
  }
  $stdout = Join-Path $DataRoot 'stdout.log'
  $stderr = Join-Path $DataRoot 'stderr.log'
  $proc = $null
  try {
    $proc = Start-Process -FilePath $script:EngineExe -WorkingDirectory $script:RuntimeBin -PassThru -WindowStyle Hidden `
      -RedirectStandardOutput $stdout -RedirectStandardError $stderr
  } finally {
    foreach ($key in @($saved.Keys)) {
      if ($null -eq $saved[$key]) { [Environment]::SetEnvironmentVariable($key, $null, 'Process') }
      else { [Environment]::SetEnvironmentVariable($key, [string]$saved[$key], 'Process') }
    }
  }
  $engine = [pscustomobject]@{ Name = $Name; DataRoot = $DataRoot; Pipe = $pipe; Process = $proc; Stopped = $false; Stdout = $stdout; Stderr = $stderr }
  $script:EngineProcesses += $engine
  $ready = Wait-Until {
    if ($proc -and $proc.HasExited) { return $false }
    $reply = Ask-Engine $pipe 'hello' @{} 2000
    return [bool]$reply.ok
  } 45 250
  if (-not $ready) {
    $log = Get-Content -LiteralPath $stderr -Raw -ErrorAction SilentlyContinue
    Stop-EngineProcess $engine
    throw ('private engine did not answer on its pipe: ' + [string]$log)
  }
  return $engine
}

$HotkeyKeys = @(
  'hotkey_save', 'hotkey_quick', 'hotkey_screenshot', 'hotkey_record', 'hotkey_toggle_ui',
  'hotkey_view_clip', 'hotkey_marker', 'hotkey_save_pad', 'hotkey_quick_pad',
  'hotkey_screenshot_pad', 'hotkey_record_pad', 'hotkey_toggle_ui_pad',
  'hotkey_view_clip_pad', 'hotkey_marker_pad'
)

function New-BaseConfig([string]$ClipsDir, [string]$ShotsDir, [int]$BufferSeconds = 30) {
  $c = [ordered]@{}
  $c.config_version = 15
  $c.start_buffering = $false
  $c.auto_game_capture = $false
  $c.game_only = $false
  $c.launch_on_startup = $false
  $c.run_as_admin = $false
  $c.pause_on_lock = $false
  $c.pause_on_battery = $false
  $c.crash_recovery = $false
  $c.notifications = $false
  $c.notification_sound = $false
  $c.notify_sound_while_recording = $false
  $c.hide_notification_cards = $true
  $c.notify_over_fullscreen = $false
  $c.performance_when = 'off'
  $c.capture_mode = 'window'
  $c.window_id = 'BuffrX present loop:BuffrX.PresentLoop:buffrx-present-loop.exe'
  $c.window_name = 'BuffrX present loop'
  $c.capture_cursor = $false
  $c.capture_fps = 30
  $c.output_width = 640
  $c.output_height = 360
  $c.codec = 'h264'
  $c.encoder = 'software'
  $c.quality = 'standard'
  $c.encoder_mode = 'fast'
  $c.container = 'mp4'
  $c.keyframe_seconds = 1
  $c.buffer_seconds = $BufferSeconds
  $c.quick_clip_seconds = [Math]::Min(20, $BufferSeconds)
  $c.timeline_minutes = 30
  $c.timeline_everywhere = $true
  $c.timeline_windowed_games = $false
  $c.timeline_keep_hours = 24
  $c.chunk_seconds = 5
  $c.min_free_gb = 0
  $c.recordings_budget_gb = 0
  $c.share_limit_mib = 5
  $c.clips_dir = ($ClipsDir -replace '\\', '/')
  $c.screenshots_dir = ($ShotsDir -replace '\\', '/')
  $c.recordings_dir = ''
  $c.mixer_enabled = $false
  $c.audio_sources = @()
  $c.audio_capture_mode = 'desktop'
  $c.audio_capture_legacy_mode = ''
  $c.audio_apps = @()
  $c.audio_apps_chosen = $false
  $c.audio_app_prefs = @{}
  $c.audio_other_volume = 1.0
  $c.audio_other_muted = $false
  $c.desktop_enabled = $false
  $c.desktop_volume = 1.0
  $c.desktop_muted = $false
  $c.desktop_device = 'default'
  $c.mic_enabled = $false
  $c.mic_volume = 1.0
  $c.mic_gain_db = 0
  $c.mic_muted = $false
  $c.mic_device = 'default'
  $c.mic_noise_suppress = $false
  $c.mic_noise_gate = $false
  $c.mic_mono = $false
  $c.mic_limiter = $false
  $c.separate_tracks = $false
  $c.audio_tracks = 1
  $c.audio_bitrate_kbps = 192
  foreach ($key in $HotkeyKeys) { $c[$key] = '' }
  return $c
}

function New-DeviceSources([bool]$OutputMuted = $false, [double]$OutputVolume = 1.0, [int]$OutputDeviceTrack = 4,
                            [bool]$InputMuted = $false, [double]$InputVolume = 1.0, [int]$InputDeviceTrack = 5) {
  $micId = $script:CableInputId
  if (-not $micId) { $micId = 'default' }
  $list = @(
    [ordered]@{
      id = 'desktop-1'; kind = 'desktop'; device_id = ''; exe = ''; window = ''; name = 'Desktop';
      enabled = $false; muted = $false; volume = 1.0; threshold_db = -60; track = -1
    },
    [ordered]@{
      id = 'out-cable'; kind = 'output'; device_id = $script:CableOutputId; exe = ''; window = ''; name = 'VB-CABLE';
      enabled = $true; muted = $OutputMuted; volume = $OutputVolume; threshold_db = -60; track = -1; device_track = $OutputDeviceTrack
    },
    [ordered]@{
      id = 'in-mic'; kind = 'input'; device_id = $micId; exe = ''; window = ''; name = 'Mic Test';
      enabled = $true; muted = $InputMuted; volume = $InputVolume; threshold_db = -60; track = -1; device_track = $InputDeviceTrack
    }
  )
  return $list
}

function New-GroupSources([bool]$DesktopEnabled = $true, [bool]$InputEnabled = $true) {
  $micId = $script:CableInputId
  if (-not $micId) { $micId = 'default' }
  return @(
    [ordered]@{
      id = 'desktop-1'; kind = 'desktop'; device_id = ''; exe = ''; window = ''; name = 'Desktop';
      enabled = $DesktopEnabled; muted = $false; volume = 1.0; threshold_db = -60; track = -1
    },
    [ordered]@{
      id = 'input-1'; kind = 'input'; device_id = $micId; exe = ''; window = ''; name = 'Microphone';
      enabled = $InputEnabled; muted = $false; volume = 1.0; threshold_db = -60; track = -1
    }
  )
}

function New-ModeConfig([string]$ModeName, [string]$ClipsDir, [string]$ShotsDir, [hashtable]$Overrides = @{}) {
  $c = New-BaseConfig $ClipsDir $ShotsDir
  if ($ModeName -eq 'default') {
    $c.mixer_enabled = $true
    $c.audio_sources = @(New-GroupSources $true $true)
    $c.audio_capture_mode = 'desktop'
    $c.desktop_enabled = $true
    $c.mic_enabled = $true
    $c.mic_device = $(if ($script:CableInputId) { $script:CableInputId } else { 'default' })
    $c.mic_volume = 1.0
    $c.mic_gain_db = 0
    $c.mic_muted = $false
    $c.mic_mono = $false
    $c.separate_tracks = $true
    $c.audio_tracks = 6
  } elseif ($ModeName -eq 'apps') {
    $c.mixer_enabled = $true
    $c.audio_sources = @(New-GroupSources $true $true)
    $c.audio_capture_mode = 'desktop'
    $c.desktop_enabled = $true
    $c.mic_enabled = $true
    $c.mic_device = $(if ($script:CableInputId) { $script:CableInputId } else { 'default' })
    $c.mic_volume = 1.0
    $c.mic_mono = $false
    $c.audio_apps = @()
    $c.audio_apps_chosen = $false
    $c.audio_app_prefs = @{ $script:MatrixAppName = @{ volume = 1.0; muted = $false; excluded = $false; place = 'own'; pinned = $true } }
    $c.separate_tracks = $true
    $c.audio_tracks = 6
  } elseif ($ModeName -eq 'devices') {
    $c.mixer_enabled = $true
    $c.audio_sources = @(New-DeviceSources)
    $c.separate_tracks = $true
    $c.audio_tracks = 6
  } else {
    throw ('unknown mode: ' + $ModeName)
  }
  foreach ($key in @($Overrides.Keys)) { $c[$key] = $Overrides[$key] }
  return $c
}

function New-ToneExpectation([double]$GainDb = 0.0, [string]$Channels = 'source') {
  return @{ GainDb = [double]$GainDb; Channels = [string]$Channels }
}

function New-TrackExpectation([string]$Title, [hashtable]$Tones = @{}, [bool]$Isolated = $false) {
  return [pscustomobject]@{ Title = $Title; Expect = $Tones; Isolated = $Isolated }
}

function Get-ModeExpectations([string]$ModeName) {
  $list = @()
  if ($ModeName -eq 'default') {
    $list += New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0; '880' = New-ToneExpectation 0.0 }
    $list += New-TrackExpectation 'BuffrX Microphone' @{ '440' = New-ToneExpectation 0.0 }
    $list += New-TrackExpectation 'BuffrX Desktop' @{ '880' = New-ToneExpectation 0.0 }
    $list += New-TrackExpectation 'BuffrX Track 4' @{}
    $list += New-TrackExpectation 'BuffrX Track 5' @{}
  } elseif ($ModeName -eq 'apps') {
    $list += New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0; '660' = New-ToneExpectation 0.0 }
    $list += New-TrackExpectation 'BuffrX Microphone' @{ '440' = New-ToneExpectation 0.0 }
    $list += New-TrackExpectation 'BuffrX Desktop' @{}
    $list += New-TrackExpectation 'BuffrX Track 4' @{}
    $list += New-TrackExpectation 'BuffrX app' @{ '660' = New-ToneExpectation 0.0 }
  } elseif ($ModeName -eq 'devices') {
    $list += New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0; '880' = New-ToneExpectation 0.0 }
    $list += New-TrackExpectation 'BuffrX Track 2' @{}
    $list += New-TrackExpectation 'BuffrX Track 3' @{}
    $list += New-TrackExpectation 'BuffrX VB-CABLE' @{ '880' = New-ToneExpectation 0.0 }
    $list += New-TrackExpectation 'BuffrX Mic Test' @{ '440' = New-ToneExpectation 0.0 }
  }
  return $list
}

function Clone-Expect([hashtable]$Expect) {
  $out = @{}
  foreach ($key in @($Expect.Keys)) {
    $e = $Expect[$key]
    $out[$key] = @{ GainDb = [double]$e.GainDb; Channels = [string]$e.Channels }
  }
  return $out
}

function Clone-Tracks($Tracks) {
  $out = @()
  foreach ($track in $Tracks) {
    $out += New-TrackExpectation $track.Title (Clone-Expect $track.Expect) ([bool]$track.Isolated)
  }
  return $out
}

function Get-VolumeGainDb([double]$Volume) {
  if ($Volume -le 0.0) { return $null }
  return 20.0 * [Math]::Log10($Volume)
}

function Build-ExportExpectations($Baseline, [double[]]$Volumes) {
  $out = @()
  $v0 = 1.0
  if ($Volumes.Length -gt 0) { $v0 = [double]$Volumes[0] }
  $mix = @{}
  if ($v0 -gt 0.0) {
    for ($i = 1; $i -lt $Baseline.Count; $i++) {
      if ($Baseline[$i].Isolated) { continue }
      $vi = 1.0
      if ($i -lt $Volumes.Length) { $vi = [double]$Volumes[$i] }
      if ($vi -le 0.0) { continue }
      $gain = 20.0 * [Math]::Log10($v0 * $vi)
      foreach ($freq in @($Baseline[$i].Expect.Keys)) {
        $e = $Baseline[$i].Expect[$freq]
        $mix[$freq] = @{ GainDb = [double]$e.GainDb + $gain; Channels = [string]$e.Channels }
      }
    }
  }
  $out += New-TrackExpectation $Baseline[0].Title $mix ([bool]$Baseline[0].Isolated)
  for ($i = 1; $i -lt $Baseline.Count; $i++) {
    $vi = 1.0
    if ($i -lt $Volumes.Length) { $vi = [double]$Volumes[$i] }
    $tones = @{}
    if ($vi -gt 0.0) {
      $gain = 20.0 * [Math]::Log10($vi)
      foreach ($freq in @($Baseline[$i].Expect.Keys)) {
        $e = $Baseline[$i].Expect[$freq]
        $tones[$freq] = @{ GainDb = [double]$e.GainDb + $gain; Channels = [string]$e.Channels }
      }
    }
    $out += New-TrackExpectation $Baseline[$i].Title $tones ([bool]$Baseline[$i].Isolated)
  }
  return $out
}

function Get-ExportVolumes([string]$ModeName, [int]$TrackCount) {
  if ($ModeName -eq 'devices') {
    $v = @(1.0, 1.0, 1.0, 0.5, 0.0, 1.0)
    return $v
  }
  if ($ModeName -eq 'default' -or $ModeName -eq 'apps' -or $TrackCount -ge 6) { return @(1.0, 0.5, 0.0, 1.0, 0.0, 1.0) }
  return @(1.0, 0.5, 0.0)
}

function Get-ExpectedForOutput([string]$ModeName, [string]$OutputName, $Baseline) {
  if ($OutputName -eq 'export') {
    $vols = [double[]](Get-ExportVolumes $ModeName $Baseline.Count)
    return (Build-ExportExpectations $Baseline $vols)
  }
  if ($OutputName -eq 'discord') {
    $one = @()
    $one += New-TrackExpectation $Baseline[0].Title (Clone-Expect $Baseline[0].Expect) ([bool]$Baseline[0].Isolated)
    return $one
  }
  return (Clone-Tracks $Baseline)
}

function Format-DbValue([double]$Value) {
  if ($Value -le -150.0) { return '-inf' }
  return ([Math]::Round($Value, 1)).ToString('0.0', [Globalization.CultureInfo]::InvariantCulture)
}

function Format-Expected($Expect) {
  if ($Expect -is [string]) { return $Expect }
  if ($null -eq $Expect -or $Expect.Count -eq 0) { return 'none' }
  $parts = @()
  foreach ($freq in @('440', '660', '880')) {
    if ($Expect.ContainsKey($freq)) {
      $e = $Expect[$freq]
      $piece = $freq + '@' + ([double]$e.GainDb).ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB'
      if ($e.Channels -and $e.Channels -ne 'source') { $piece += '[' + $e.Channels + ']' }
      $parts += $piece
    }
  }
  if ($parts.Count -eq 0) { return 'none' }
  return ($parts -join '+')
}

function Add-ResultLine([string]$CaseId, [string]$OutputName, [int]$TrackNumber, [string]$TrackName, [string]$Status,
                        $Tones, $Expected, [string]$Reason = '') {
  if ($null -eq $TrackName) { $TrackName = '' }
  $TrackName = ($TrackName -replace '[\r\n\]]', ' ').Trim()
  $t440 = 'na'; $t660 = 'na'; $t880 = 'na'
  if ($Status -ne 'NOTRUN' -and $null -ne $Tones) {
    if ($Tones.ContainsKey('440')) { $t440 = Format-DbValue $Tones['440'].Rms }
    if ($Tones.ContainsKey('660')) { $t660 = Format-DbValue $Tones['660'].Rms }
    if ($Tones.ContainsKey('880')) { $t880 = Format-DbValue $Tones['880'].Rms }
  }
  $line = 'CASE ' + $CaseId + ' ' + $OutputName + ' track' + $TrackNumber + '[' + $TrackName + '] ' + $Status +
          ' tones=440:' + $t440 + ',660:' + $t660 + ',880:' + $t880 + ' expected=' + (Format-Expected $Expected)
  if ($Reason) { $line += ' reason=' + ($Reason -replace '[\r\n]', ' ') }
  Write-Host $line
  [IO.File]::AppendAllText($script:ResultsPath, $line + "`r`n", $script:Utf8)
  if ($Status -eq 'FAIL') { $script:Failures++ }
}

function New-SineWav([string]$Path, [double]$Frequency, [double]$Seconds, [bool]$LeftOnly = $false) {
  $filt = 'volume=0.4'
  if ($LeftOnly) { $filt += ',pan=stereo|c0=c0|c1=0*c0' } else { $filt += ',pan=stereo|c0=c0|c1=c0' }
  $freqText = $Frequency.ToString([Globalization.CultureInfo]::InvariantCulture)
  $secText = $Seconds.ToString([Globalization.CultureInfo]::InvariantCulture)
  $ffArgs = @('-y', '-hide_banner', '-loglevel', 'error', '-f', 'lavfi',
            '-i', ('sine=frequency=' + $freqText + ':sample_rate=48000:duration=' + $secText),
            '-af', $filt, '-ac', '2', '-ar', '48000', '-c:a', 'pcm_s16le', $Path)
  $r = Invoke-Ffmpeg $ffArgs 120
  if ($r.ExitCode -ne 0 -or -not (Test-Path -LiteralPath $Path)) {
    throw ('could not generate tone wav: ' + $Path + ' ' + $r.Text)
  }
}

function Parse-Db([string]$Text) {
  $s = $Text.Trim().ToLowerInvariant()
  if ($s -match 'inf' -or $s -eq 'nan') { return -200.0 }
  try { return [double]::Parse($s, [Globalization.CultureInfo]::InvariantCulture) }
  catch { return -200.0 }
}

function Parse-Astats([string]$Text) {
  $overallRms = -200.0
  $overallPeak = -200.0
  $channels = @{}
  $current = ''
  foreach ($raw in @($Text -split "`r?`n")) {
    $line = $raw
    $idx = $line.IndexOf('] ')
    if ($idx -ge 0) { $line = $line.Substring($idx + 2) }
    $line = $line.Trim()
    if (-not $line) { continue }
    $m = [regex]::Match($line, '^Channel:\s*(\d+)')
    if ($m.Success) {
      $current = $m.Groups[1].Value
      $channels[$current] = @{ Rms = -200.0; Peak = -200.0 }
      continue
    }
    if ($line -eq 'Overall') { $current = 'overall'; continue }
    $m = [regex]::Match($line, '^RMS level dB:\s*(.+)$')
    if ($m.Success) {
      $v = Parse-Db $m.Groups[1].Value
      if ($current -eq 'overall') { $overallRms = $v }
      elseif ($current -and $channels.ContainsKey($current)) { $channels[$current].Rms = $v }
      continue
    }
    $m = [regex]::Match($line, '^Peak level dB:\s*(.+)$')
    if ($m.Success) {
      $v = Parse-Db $m.Groups[1].Value
      if ($current -eq 'overall') { $overallPeak = $v }
      elseif ($current -and $channels.ContainsKey($current)) { $channels[$current].Peak = $v }
      continue
    }
  }
  if ($overallRms -le -199.0 -and $channels.Count -gt 0) {
    $sum = 0.0
    foreach ($key in @($channels.Keys)) {
      $r = [double]$channels[$key].Rms
      if ($r -gt -199.0) { $sum += [Math]::Pow(10.0, $r / 10.0) }
    }
    if ($sum -gt 0.0) { $overallRms = 10.0 * [Math]::Log10($sum / $channels.Count) }
  }
  if ($overallPeak -le -199.0 -and $channels.Count -gt 0) {
    foreach ($key in @($channels.Keys)) {
      if ([double]$channels[$key].Peak -gt $overallPeak) { $overallPeak = [double]$channels[$key].Peak }
    }
  }
  return @{ OverallRms = $overallRms; OverallPeak = $overallPeak; Channels = $channels }
}

function Get-TrimFilter([double]$StartSec, [double]$EndSec) {
  if ($EndSec -gt $StartSec) {
    return ('atrim=start=' + $StartSec.ToString([Globalization.CultureInfo]::InvariantCulture) +
            ':end=' + $EndSec.ToString([Globalization.CultureInfo]::InvariantCulture) + ',asetpts=PTS-STARTPTS,')
  }
  return ''
}

function Measure-AudioStats([string]$File, [int]$StreamIndex, [double]$StartSec = 0.0, [double]$EndSec = 0.0, [double]$KnownDuration = 0.0) {
  $sliceStart = 0.0
  $sliceLen = 0.0
  if ($EndSec -gt $StartSec) {
    $sliceStart = $StartSec
    $sliceLen = $EndSec - $StartSec
  } else {
    if ($KnownDuration -gt 0.0) { $sliceLen = $KnownDuration }
    else { $sliceLen = Get-FileDurationFfmpeg $File }
  }
  if ($sliceLen -le 0.0) {
    $emptyStats = @{ Overall = @{ Rms = -200.0; Peak = -200.0 }; Tones = @{} }
    foreach ($freq in @('440', '660', '880')) {
      $emptyStats.Tones[$freq] = @{ Rms = -200.0; Peak = -200.0; Channels = @{ '1' = @{ Rms = -200.0; Peak = -200.0 }; '2' = @{ Rms = -200.0; Peak = -200.0 } } }
    }
    return $emptyStats
  }
  $winLen = [Math]::Min(1.0, $sliceLen)
  $winStart = $sliceStart + [Math]::Max(0.0, ($sliceLen - $winLen) / 2.0)
  $decodeLen = [Math]::Min([Math]::Max($sliceLen - ($winStart - $sliceStart), $winLen), 1.25)
  $freqs = [double[]]@(440.0, 660.0, 880.0)
  $mono = Invoke-FfmpegPcm $File $StreamIndex $winStart $decodeLen 'pan=mono|c0=0.5*c0+0.5*c1'
  $monoStats = [MatrixProbeDsp]::PcmStats($mono, 48000)
  $monoTones = [MatrixProbeDsp]::ToneDb($mono, $freqs, 48000)
  $left = Invoke-FfmpegPcm $File $StreamIndex $winStart $decodeLen 'pan=mono|c0=c0'
  $right = Invoke-FfmpegPcm $File $StreamIndex $winStart $decodeLen 'pan=mono|c0=c1'
  $leftStats = [MatrixProbeDsp]::PcmStats($left, 48000)
  $rightStats = [MatrixProbeDsp]::PcmStats($right, 48000)
  $leftTones = [MatrixProbeDsp]::ToneDb($left, $freqs, 48000)
  $rightTones = [MatrixProbeDsp]::ToneDb($right, $freqs, 48000)
  $rms = [Math]::Max([double]$monoStats[0], [Math]::Max([double]$leftStats[0], [double]$rightStats[0]))
  $peak = [Math]::Max([double]$monoStats[1], [Math]::Max([double]$leftStats[1], [double]$rightStats[1]))
  $overall = @{ Rms = $rms; Peak = $peak }
  $tones = @{}
  $names = @('440', '660', '880')
  for ($i = 0; $i -lt 3; $i++) {
    $tones[$names[$i]] = @{
      Rms = [double]$monoTones[$i]
      Peak = [double]$monoStats[1]
      Channels = @{
        '1' = @{ Rms = [double]$leftTones[$i]; Peak = [double]$leftStats[1] }
        '2' = @{ Rms = [double]$rightTones[$i]; Peak = [double]$rightStats[1] }
      }
    }
  }
  return @{ Overall = $overall; Tones = $tones }
}

function Get-FileDurationFfmpeg([string]$File) {
  $r = Invoke-Ffmpeg @('-hide_banner', '-i', $File) 30
  $m = [regex]::Match($r.Text, 'Duration:\s*(\d+):(\d+):(\d+(?:\.\d+)?)')
  if (-not $m.Success) { return 0.0 }
  return ([double]$m.Groups[1].Value * 3600.0 + [double]$m.Groups[2].Value * 60.0 +
          [double]::Parse($m.Groups[3].Value, [Globalization.CultureInfo]::InvariantCulture))
}

function Measure-Track([string]$File, [int]$StreamIndex, [double]$StartSec = 0.0, [double]$EndSec = 0.0, [double]$KnownDuration = 0.0) {
  $duration = 0.0
  if ($EndSec -gt $StartSec) { $duration = $EndSec - $StartSec }
  elseif ($KnownDuration -gt 0.0) { $duration = $KnownDuration }
  else { $duration = Get-FileDurationFfmpeg $File }
  $stats = Measure-AudioStats $File $StreamIndex $StartSec $EndSec $duration
  return @{
    File = $File; Index = $StreamIndex; StartSec = $StartSec; EndSec = $EndSec; Duration = $duration;
    Overall = $stats.Overall; Tones = $stats.Tones
  }
}

function Find-BandGaps([string]$File, [int]$StreamIndex, [string]$Freq, [double]$StartSec, [double]$EndSec, [double]$Duration) {
  $gaps = @()
  if ($Duration -lt 1.0) { return $gaps }
  $trim = Get-TrimFilter $StartSec $EndSec
  $filt = $trim + 'silencedetect=noise=-50dB:d=0.2'
  $ffArgs = @('-hide_banner', '-nostats', '-i', $File, '-map', ('0:a:' + $StreamIndex), '-af', $filt, '-f', 'null', '-')
  $r = Invoke-Ffmpeg $ffArgs 180
  if ($r.TimedOut) { return $gaps }
  $margin = [Math]::Min(0.5, $Duration * 0.15)
  $starts = @([regex]::Matches($r.Text, 'silence_start:\s*(-?[\d\.]+)') | ForEach-Object { [double]::Parse($_.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture) })
  $ends = @([regex]::Matches($r.Text, 'silence_end:\s*(-?[\d\.]+)') | ForEach-Object { [double]::Parse($_.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture) })
  $count = [Math]::Min($starts.Count, $ends.Count)
  for ($i = 0; $i -lt $count; $i++) {
    $from = [Math]::Max($starts[$i], $margin)
    $to = [Math]::Min($ends[$i], $Duration - $margin)
    if ($to -gt $from -and ($to - $from) -ge 0.2) {
      $gaps += ($Freq + 'Hz gap ' + $starts[$i].ToString('0.00') + '-' + $ends[$i].ToString('0.00') + 's')
    }
  }
  return $gaps
}

function Get-ChannelStat($Tone, [int]$Channel) {
  $key = [string]$Channel
  if ($Tone.Channels.ContainsKey($key)) { return $Tone.Channels[$key] }
  return @{ Rms = -200.0; Peak = -200.0 }
}

function Test-TrackMeasure($Measure, $Expectation, $Refs) {
  $issues = @()
  $expectedToneCount = 0
  $absentFloor = -60.0
  foreach ($freq in @('440', '660', '880')) {
    $tone = $Measure.Tones[$freq]
    if ($null -eq $tone) {
      $issues += ($freq + 'Hz measurement missing')
      continue
    }
    if ($Expectation.ContainsKey($freq)) {
      $expectedToneCount++
      $exp = $Expectation[$freq]
      $gain = [double]$exp.GainDb
      $channelsMode = [string]$exp.Channels
      $expectedPresentDb = $script:ExpectedToneDb + $gain
      $monoExpectedDb = $expectedPresentDb
      if ($channelsMode -eq 'fold' -or $channelsMode -eq 'left' -or $channelsMode -eq 'right') {
        $monoExpectedDb = $expectedPresentDb - 6.0206
      }
      if ($tone.Rms -le $absentFloor) {
        $issues += ($freq + 'Hz absent/silent')
      } elseif ([Math]::Abs($tone.Rms - $monoExpectedDb) -gt 1.0) {
        $diff = $tone.Rms - $monoExpectedDb
        if ($diff -ge 4.0) { $issues += ($freq + 'Hz +' + $diff.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB (doubled?)') }
        else { $issues += ($freq + 'Hz level ' + $tone.Rms.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB expected ' + $monoExpectedDb.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB') }
      }
      if ($channelsMode -eq 'fold') {
        $expectedChDb = $expectedPresentDb - 6.0206
        for ($ch = 1; $ch -le 2; $ch++) {
          $mch = Get-ChannelStat $tone $ch
          if ([double]$mch.Rms -le $absentFloor) {
            $issues += ($freq + 'Hz channel ' + $ch + ' absent')
          } elseif ([Math]::Abs([double]$mch.Rms - $expectedChDb) -gt 1.2) {
            $issues += ($freq + 'Hz channel ' + $ch + ' level ' + ([double]$mch.Rms).ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB expected ' + $expectedChDb.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB')
          }
        }
      } elseif ($channelsMode -eq 'left' -or $channelsMode -eq 'right') {
        $active = 1
        $silent = 2
        if ($channelsMode -eq 'right') { $active = 2; $silent = 1 }
        $activeStat = Get-ChannelStat $tone $active
        if ([double]$activeStat.Rms -le $absentFloor) {
          $issues += ($freq + 'Hz channel ' + $active + ' absent')
        } elseif ([Math]::Abs([double]$activeStat.Rms - $expectedPresentDb) -gt 1.2) {
          $issues += ($freq + 'Hz channel ' + $active + ' level ' + ([double]$activeStat.Rms).ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB expected ' + $expectedPresentDb.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB (wrong channel content)')
        }
        $silentStat = Get-ChannelStat $tone $silent
        if ([double]$silentStat.Rms -gt $absentFloor) {
          $issues += ($freq + 'Hz unwanted channel ' + $silent)
        }
      } else {
        for ($ch = 1; $ch -le 2; $ch++) {
          $mCh = Get-ChannelStat $tone $ch
          if ([double]$mCh.Rms -le $absentFloor) {
            $issues += ($freq + 'Hz channel ' + $ch + ' absent')
          } elseif ([Math]::Abs([double]$mCh.Rms - $expectedPresentDb) -gt 1.2) {
            $issues += ($freq + 'Hz channel ' + $ch + ' level ' + ([double]$mCh.Rms).ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB expected ' + $expectedPresentDb.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB (wrong channel content)')
          }
        }
      }
      $gaps = Find-BandGaps $Measure.File $Measure.Index $freq $Measure.StartSec $Measure.EndSec $Measure.Duration
      foreach ($gap in $gaps) { $issues += $gap }
    } else {
      if ($tone.Rms -gt $absentFloor) {
        $issues += ($freq + 'Hz unexpected ' + $tone.Rms.ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB')
      }
    }
  }
  if ($expectedToneCount -gt 0 -and ($Measure.Overall.Rms -le $absentFloor -or $Measure.Overall.Peak -le $absentFloor)) {
    $issues += 'silent track'
  }
  if ([double]$Measure.Overall.Peak -ge -0.1) {
    $issues += ('clipping peak ' + ([double]$Measure.Overall.Peak).ToString('0.0', [Globalization.CultureInfo]::InvariantCulture) + 'dB')
  }
  return [pscustomobject]@{ Pass = ($issues.Count -eq 0); Issues = $issues }
}

function Get-MediaInfoJson([string]$File, [string]$DataRoot) {
  $r = Invoke-EngineTool $DataRoot @('--media-info', $File) 60
  $lines = @($r.Text -split "`r?`n" | Where-Object { $_.TrimStart().StartsWith('{') })
  if ($lines.Count -eq 0) { return $null }
  try { return ($lines[-1] | ConvertFrom-Json) } catch { return $null }
}

function Get-TrackInfo([string]$File, [string]$DataRoot) {
  $items = @()
  $sc = $null
  $sidecar = $File + '.buffrx-audio.json'
  if (Test-Path -LiteralPath $sidecar) {
    try { $sc = Get-Content -LiteralPath $sidecar -Raw | ConvertFrom-Json } catch { $sc = $null }
  }
  $sideTracks = @()
  if ($sc) { $sideTracks = @($sc.tracks) }
  $info = Get-MediaInfoJson $File $DataRoot
  if ($info -and [bool]$info.ok -and $null -ne $info.audio -and @($info.audio).Count -gt 0) {
    $i = 0
    foreach ($a in @($info.audio)) {
      $title = [string]$a.title
      $role = [string]$a.role
      $sources = @($a.sources)
      if ($i -lt $sideTracks.Count) {
        if (-not $title) { $title = [string]$sideTracks[$i].title }
        if (-not $role) { $role = [string]$sideTracks[$i].role }
        if ($sources.Count -eq 0) { $sources = @($sideTracks[$i].sources) }
      }
      $items += [pscustomobject]@{ Index = $i; Title = $title; Role = $role; Sources = $sources; Channels = [int]$a.channels }
      $i++
    }
  }
  if ($items.Count -eq 0) {
    $r = Invoke-Ffmpeg @('-hide_banner', '-i', $File) 30
    $count = [regex]::Matches($r.Text, 'Stream #0:\d+[^\r\n]*: Audio:').Count
    for ($i = 0; $i -lt $count; $i++) {
      $title = 'Track ' + ($i + 1)
      if ($i -lt $sideTracks.Count -and $sideTracks[$i].title) { $title = [string]$sideTracks[$i].title }
      $items += [pscustomobject]@{ Index = $i; Title = $title; Role = ''; Sources = @(); Channels = 0 }
    }
  }
  return $items
}

function Emit-Unmeasured([string]$CaseId, [string]$OutputName, $ExpectedTracks, [string]$Status, [string]$Reason) {
  $i = 0
  foreach ($track in $ExpectedTracks) {
    Add-ResultLine $CaseId $OutputName ($i + 1) $track.Title $Status $null $track.Expect $Reason
    $i++
  }
}

function Measure-Output([string]$CaseId, [string]$OutputName, [string]$File, $ExpectedTracks, $Refs,
                        [string]$DataRoot, [double]$StartSec = 0.0, [double]$EndSec = 0.0, [string]$ForceReason = '') {
  $results = @()
  if ($ForceReason -or -not $File -or -not (Test-Path -LiteralPath $File)) {
    $why = $ForceReason
    if (-not $why) { $why = 'output file missing' }
    Emit-Unmeasured $CaseId $OutputName $ExpectedTracks 'FAIL' $why
    return $results
  }
  $actual = @(Get-TrackInfo $File $DataRoot)
  if ($actual.Count -eq 0) {
    Emit-Unmeasured $CaseId $OutputName $ExpectedTracks 'FAIL' 'no audio tracks in output'
    return $results
  }
  $duration = 0.0
  $info = Get-MediaInfoJson $File $DataRoot
  if ($info -and [bool]$info.ok -and $info.duration) { $duration = [double]$info.duration }
  if ($EndSec -gt $StartSec) { $duration = $EndSec - $StartSec }
  if ($duration -le 0.0) { $duration = Get-FileDurationFfmpeg $File }
  $total = [Math]::Max($actual.Count, $ExpectedTracks.Count)
  for ($i = 0; $i -lt $total; $i++) {
    $expected = $null
    if ($i -lt $ExpectedTracks.Count) { $expected = $ExpectedTracks[$i] }
    $title = ''
    if ($i -lt $actual.Count) { $title = [string]$actual[$i].Title }
    if (-not $title) {
      if ($null -ne $expected) { $title = [string]$expected.Title }
      else { $title = 'Track ' + ($i + 1) }
    }
    $expectMap = @{}
    if ($null -ne $expected) { $expectMap = $expected.Expect }
    if ($i -ge $actual.Count) {
      Add-ResultLine $CaseId $OutputName ($i + 1) $title 'FAIL' $null $expectMap 'missing audio track'
      continue
    }
    try {
      $m = Measure-Track $File $i $StartSec $EndSec $duration
      $verdict = Test-TrackMeasure $m $expectMap $Refs
      $reason = ''
      if (-not $verdict.Pass) { $reason = ($verdict.Issues -join '; ') }
      if ($i -ge $ExpectedTracks.Count) {
        $verdict = [pscustomobject]@{ Pass = $false; Issues = @('unexpected audio track') }
        $reason = 'unexpected audio track'
      }
      if ($verdict.Pass) { $status = 'PASS' } else { $status = 'FAIL' }
      Add-ResultLine $CaseId $OutputName ($i + 1) $title $status $m.Tones $expectMap $reason
      $results += [pscustomobject]@{ Index = $i + 1; Title = $title; Status = $status; Measure = $m; Issues = $verdict.Issues; Expected = $expectMap }
    } catch {
      Add-ResultLine $CaseId $OutputName ($i + 1) $title 'FAIL' $null $expectMap ('measurement failed: ' + $_.Exception.Message)
    }
  }
  return $results
}

function Get-Mp4FullPaths([string]$ClipsDir) {
  $paths = @()
  if (-not (Test-Path -LiteralPath $ClipsDir)) { return $paths }
  Get-ChildItem -LiteralPath $ClipsDir -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -notmatch '\.part' -and $_.FullName -notmatch '\\Timeline\\' } |
    ForEach-Object { $paths += $_.FullName }
  return $paths
}

function Wait-ClipReady([string]$File, [int]$TimeoutSec = 60) {
  $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSec)
  $lastLen = -1
  while ([DateTime]::UtcNow -lt $deadline) {
    if (Test-Path -LiteralPath $File) {
      $len = (Get-Item -LiteralPath $File).Length
      if ($len -gt 0 -and $len -eq $lastLen) {
        $sidecar = $File + '.buffrx-audio.json'
        $sideOk = $false
        if (Test-Path -LiteralPath $sidecar) {
          $info = Get-MediaInfoJson $File (Join-Path $script:OutDir 'data')
          if ($info -and [bool]$info.ok -and [bool]$info.audio_buffrx) { $sideOk = $true }
        } elseif ((Get-TrackInfo $File (Join-Path $script:OutDir 'data')).Count -le 1) {
          $sideOk = $true
        }
        if ($sideOk) { return $true }
      } else {
        $lastLen = $len
      }
    }
    Start-Sleep -Milliseconds 400
  }
  return $false
}

function Wait-NewClip([string]$ClipsDir, $BeforePaths, [int]$TimeoutSec = 90) {
  $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSec)
  while ([DateTime]::UtcNow -lt $deadline) {
    $candidates = @()
    if (Test-Path -LiteralPath $ClipsDir) {
      $candidates = @(Get-ChildItem -LiteralPath $ClipsDir -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -notmatch '\.part' -and $_.FullName -notmatch '\\Timeline\\' -and $BeforePaths -notcontains $_.FullName })
    }
    if ($candidates.Count -gt 0) {
      $newest = $candidates | Sort-Object LastWriteTime -Descending | Select-Object -First 1
      if (Wait-ClipReady $newest.FullName 8) { return $newest.FullName }
    }
    Start-Sleep -Milliseconds 350
  }
  return $null
}

function Start-BufferReady($Engine) {
  $r = Ask-Engine $Engine.Pipe 'buffer.start' @{} 30000
  if (-not [bool]$r.ok) { throw ('buffer.start failed: ' + [string]$r.error) }
  $ok = Wait-Until {
    $st = (Ask-Engine $Engine.Pipe 'status.get' @{} 5000).data
    return ([bool]$st.buffering -and [bool]$st.capture_ready)
  } 45 300
  if (-not $ok) { throw 'buffer did not become ready' }
}

function Wait-TimelineRange($Engine, [int]$MinSpanMs = 6000, [int]$TimeoutSec = 60) {
  $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSec)
  while ([DateTime]::UtcNow -lt $deadline) {
    $r = Ask-Engine $Engine.Pipe 'timeline.get' @{} 10000
    if ([bool]$r.ok -and $r.data) {
      $d = $r.data
      $session = [string]$d.current_session
      $start = [double]$d.available_start_ms
      $end = [double]$d.available_end_ms
      if ($session -and ($end - $start) -ge $MinSpanMs) {
        $endMs = [int64][Math]::Floor($end) - 1000
        $startMs = $endMs - 4000
        if ($startMs -lt [int64][Math]::Floor($start)) { $startMs = [int64][Math]::Floor($start) }
        if ($endMs -gt $startMs) { return [pscustomobject]@{ Session = $session; StartMs = $startMs; EndMs = $endMs } }
      }
    }
    Start-Sleep -Milliseconds 500
  }
  return $null
}

function Invoke-ExportJob([string]$DataRoot, [string]$WorkDir, [string]$Name, $Job, [int]$TimeoutSec = 240) {
  $jobFile = Join-Path $WorkDir ($Name + '.json')
  [IO.File]::WriteAllText($jobFile, ($Job | ConvertTo-Json -Depth 14), $script:Utf8)
  $r = Invoke-EngineTool $DataRoot @('--media-export', $jobFile) $TimeoutSec
  $ok = ($r.Text -match 'EXPORT_OK')
  $errorText = ''
  if (-not $ok) {
    $failLine = @($r.Text -split "`r?`n" | Where-Object { $_ -match '^EXPORT_FAIL' } | Select-Object -Last 1)
    if ($failLine.Count -gt 0) { $errorText = [string]$failLine[0] }
    elseif ($r.TimedOut) { $errorText = 'export timed out' }
    else { $errorText = ('export failed, exit ' + $r.ExitCode) }
  }
  return [pscustomobject]@{ ok = $ok; error = $errorText; text = $r.Text }
}

function Get-StreamStartPts([string]$File, [string]$Map, [string]$FilterKind) {
  $ffArgs = @('-hide_banner', '-nostats', '-i', $File, '-map', $Map)
  if ($FilterKind -eq 'video') { $ffArgs += @('-vf', 'showinfo', '-frames:v', '1') }
  else { $ffArgs += @('-af', 'ashowinfo', '-frames:a', '1') }
  $ffArgs += @('-f', 'null', '-')
  $r = Invoke-Ffmpeg $ffArgs 60
  $m = [regex]::Match($r.Text, 'pts_time:([-0-9\.]+)')
  if (-not $m.Success) { return $null }
  return [double]::Parse($m.Groups[1].Value, [Globalization.CultureInfo]::InvariantCulture)
}

function Get-StreamEndSeconds([string]$File, [string]$Map) {
  $ffArgs = @('-hide_banner', '-nostats', '-v', 'error', '-i', $File, '-map', $Map, '-f', 'null', '-', '-progress', 'pipe:1')
  $r = Invoke-Ffmpeg $ffArgs 240
  if ($r.TimedOut) { return $null }
  $matches = @([regex]::Matches($r.Text, 'out_time_us=(-?\d+)'))
  if ($matches.Count -eq 0) { $matches = @([regex]::Matches($r.Text, 'out_time_ms=(-?\d+)')) }
  if ($matches.Count -eq 0) { return $null }
  $last = $matches[$matches.Count - 1].Groups[1].Value
  return ([double]::Parse($last, [Globalization.CultureInfo]::InvariantCulture) / 1000000.0)
}

function Invoke-ModeSuite([string]$CaseId, [string]$ModeName, [string[]]$OutputNames) {
  $caseDir = Join-Path $script:OutDir ('cases\' + $CaseId + '-' + $ModeName)
  $dataBase = Join-Path $script:OutDir ('data\' + $CaseId + '-' + $ModeName)
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $config = New-ModeConfig $ModeName $clips $shots
  $baseline = Get-ModeExpectations $ModeName
  $eng = $null
  $deviceFixture = $null
  $appFixture = $null
  $handled = @{}
  $paths = @{}
  try {
    if ($ModeName -eq 'default' -or $ModeName -eq 'devices') {
      $deviceFixture = Start-FixtureProcess $script:Matrix880Exe 'tone' 880 'CABLE'
    }
    if ($ModeName -eq 'apps') {
      $appFixture = Start-FixtureProcess $script:MatrixAppExe 'tone' 660 'CABLE'
    }
    $envs = @{}
    if ($ModeName -eq 'default' -or $ModeName -eq 'apps' -or $ModeName -eq 'devices') {
      $envs['BUFFRX_TEST_MIC_FILE'] = $script:MicWav
      $envs['BUFFRX_TEST_AUTO_ONLY'] = $script:FixturePrefix
    }
    if ($ModeName -eq 'default' -or $ModeName -eq 'devices') {
      $envs['BUFFRX_TEST_SPARE_PID'] = [string]$deviceFixture.Id
    }
    if ($ModeName -eq 'apps') {
      $envs['BUFFRX_TEST_SPARE_PID'] = [string]$appFixture.Id
    }
    $eng = Start-PrivateEngine ($CaseId + '-' + $ModeName) $dataBase $config $envs
    $bufferStarted = $false
    $needBuffer = ($OutputNames -contains 'replay') -or ($OutputNames -contains 'timeline')
    if ($needBuffer) {
      Start-BufferReady $eng
      $bufferStarted = $true
    }
    foreach ($outName in @('replay', 'recording', 'timeline')) {
      if ($OutputNames -notcontains $outName) { continue }
      try {
        if ($outName -eq 'replay') {
          if (-not $bufferStarted) { Start-BufferReady $eng; $bufferStarted = $true }
          Start-Sleep -Milliseconds 3500
          $before = @(Get-Mp4FullPaths $clips)
          $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 4 } 30000
          if (-not [bool]$save.ok) { throw ('buffer.save failed: ' + [string]$save.error) }
          $clip = Wait-NewClip $clips $before 90
          if (-not $clip) { throw 'replay save wrote no clip' }
          $paths['replay'] = $clip
        } elseif ($outName -eq 'recording') {
          $before = @(Get-Mp4FullPaths $clips)
          $start = Ask-Engine $eng.Pipe 'recording.start' @{} 30000
          if (-not [bool]$start.ok) { throw ('recording.start failed: ' + [string]$start.error) }
          $started = Wait-Until {
            $st = (Ask-Engine $eng.Pipe 'status.get' @{} 5000).data
            return [bool]$st.recording
          } 25 300
          if (-not $started) { throw 'manual recording did not start' }
          Start-Sleep -Milliseconds 4000
          $stop = Ask-Engine $eng.Pipe 'recording.stop' @{} 30000
          if (-not [bool]$stop.ok) { throw ('recording.stop failed: ' + [string]$stop.error) }
          $clip = Wait-NewClip $clips $before 120
          if (-not $clip) { throw 'manual recording wrote no clip' }
          $paths['recording'] = $clip
        } elseif ($outName -eq 'timeline') {
          if (-not $bufferStarted) { Start-BufferReady $eng; $bufferStarted = $true }
          $lastErr = ''
          $saved = $null
          for ($attempt = 0; $attempt -lt 4 -and -not $saved; $attempt++) {
            $range = Wait-TimelineRange $eng 6500 30
            if (-not $range) { $lastErr = 'Timeline published no range'; break }
            $r = Ask-Engine $eng.Pipe 'timeline.save' @{ session = $range.Session; start_ms = $range.StartMs; end_ms = $range.EndMs } 120000
            if ([bool]$r.ok -and $r.data -and $r.data.file) {
              $f = [string]$r.data.file
              if (Wait-ClipReady $f 30) { $saved = $f }
              else { $lastErr = 'Timeline save file was not ready' }
            } else {
              $lastErr = [string]$r.error
              Start-Sleep -Milliseconds 1200
            }
          }
          if (-not $saved) { throw ('timeline.save failed: ' + $lastErr) }
          $paths['timeline'] = $saved
        }
      } catch {
        Emit-Unmeasured $CaseId $outName (Get-ExpectedForOutput $ModeName $outName $baseline) 'FAIL' $_.Exception.Message
        $handled[$outName] = $true
      }
    }
    if ($OutputNames -contains 'discord') {
      try {
        if (-not $paths.ContainsKey('replay')) { throw 'no replay clip for Discord fit' }
        $prep = Ask-Engine $eng.Pipe 'share.prepare' @{ file = $paths['replay']; limit_mib = 5; fit = $true } 60000
        if (-not [bool]$prep.ok) { throw ('share.prepare failed: ' + [string]$prep.error) }
        $id = [string]$prep.data.id
        $job = $prep.data
        $deadline = [DateTime]::UtcNow.AddSeconds(120)
        while ($job.state -eq 'fitting' -and [DateTime]::UtcNow -lt $deadline) {
          Start-Sleep -Milliseconds 500
          $g = Ask-Engine $eng.Pipe 'share.get' @{ id = $id } 30000
          if (-not [bool]$g.ok) { throw ('share.get failed: ' + [string]$g.error) }
          $job = $g.data
        }
        if ($job.state -ne 'ready' -or -not $job.path) {
          throw ('share fit did not finish: state=' + [string]$job.state + ' error=' + [string]$job.error)
        }
        $copy = Join-Path $caseDir 'discord-fit.mp4'
        Copy-Item -LiteralPath ([string]$job.path) -Destination $copy -Force
        $paths['discord'] = $copy
        Ask-Engine $eng.Pipe 'share.cancel' @{ id = $id } 30000 | Out-Null
      } catch {
        Emit-Unmeasured $CaseId 'discord' (Get-ExpectedForOutput $ModeName 'discord' $baseline) 'FAIL' $_.Exception.Message
        $handled['discord'] = $true
      }
    }
    if ($eng) {
      try { Ask-Engine $eng.Pipe 'buffer.stop' @{} 15000 | Out-Null } catch { }
      Stop-EngineProcess $eng
      $eng = $null
    }
    if ($deviceFixture) { Stop-FixtureProcess $deviceFixture; $deviceFixture = $null }
    if ($appFixture) { Stop-FixtureProcess $appFixture; $appFixture = $null }

    $replayClip = $null
    if ($paths.ContainsKey('replay')) { $replayClip = $paths['replay'] }
    if ($OutputNames -contains 'export') {
      try {
        if (-not $replayClip) { throw 'no replay clip for export' }
        $vols = [double[]](Get-ExportVolumes $ModeName $baseline.Count)
        $outFile = Join-Path $caseDir 'export-changed.mp4'
        $job = @{ input = $replayClip; output = $outFile; volumes = @($vols); quality = 70; fail_if_exists = $true }
        $res = Invoke-ExportJob $dataBase $caseDir 'export.json' $job 240
        if (-not $res.ok) { throw $res.error }
        if (-not (Wait-ClipReady $outFile 30)) { throw 'export file was not ready' }
        $paths['export'] = $outFile
      } catch {
        Emit-Unmeasured $CaseId 'export' (Get-ExpectedForOutput $ModeName 'export' $baseline) 'FAIL' $_.Exception.Message
        $handled['export'] = $true
      }
    }
    if ($OutputNames -contains 'trim') {
      try {
        if (-not $replayClip) { throw 'no replay clip for trim' }
        $info = Get-MediaInfoJson $replayClip $dataBase
        $duration = 4.0
        if ($info -and $info.duration) { $duration = [double]$info.duration }
        if ($duration -le 1.0) { throw 'clip too short to trim' }
        $start = 0.25
        $end = [Math]::Round($duration - 0.25, 3)
        if ($end -le $start) { throw 'clip too short to trim' }
        $outFile = Join-Path $caseDir 'trimmed.mp4'
        $job = @{ input = $replayClip; output = $outFile; start = $start; end = $end; quality = 70; fail_if_exists = $true }
        $res = Invoke-ExportJob $dataBase $caseDir 'trim.json' $job 240
        if (-not $res.ok) { throw $res.error }
        if (-not (Wait-ClipReady $outFile 30)) { throw 'trim file was not ready' }
        $paths['trim'] = $outFile
      } catch {
        Emit-Unmeasured $CaseId 'trim' (Get-ExpectedForOutput $ModeName 'trim' $baseline) 'FAIL' $_.Exception.Message
        $handled['trim'] = $true
      }
    }
    if ($OutputNames -contains 'join') {
      try {
        if (-not $replayClip) { throw 'no replay clip for sequence join' }
        $info = Get-MediaInfoJson $replayClip $dataBase
        $duration = 4.0
        if ($info -and $info.duration) { $duration = [double]$info.duration }
        $segEnd = [Math]::Min(2.0, [Math]::Max(0.5, $duration - 0.1))
        $outFile = Join-Path $caseDir 'joined.mp4'
        $keepVols = @()
        for ($i = 0; $i -lt $baseline.Count; $i++) { $keepVols += 1.0 }
        $segments = New-Object System.Collections.ArrayList
        [void]$segments.Add([double[]]@(0.0, $segEnd))
        $inputs = @(
          @{ input = $replayClip; segments = $segments; volumes = @($keepVols) },
          @{ input = $replayClip; segments = $segments; volumes = @($keepVols) }
        )
        $job = @{ output = $outFile; fit_pad = $true; quality = 0; fail_if_exists = $true; video_codec = 'h264'; inputs = $inputs }
        $res = Invoke-ExportJob $dataBase $caseDir 'join.json' $job 300
        if (-not $res.ok) { throw $res.error }
        if (-not (Wait-ClipReady $outFile 30)) { throw 'join file was not ready' }
        $paths['join'] = $outFile
      } catch {
        Emit-Unmeasured $CaseId 'join' (Get-ExpectedForOutput $ModeName 'join' $baseline) 'FAIL' $_.Exception.Message
        $handled['join'] = $true
      }
    }
    foreach ($outName in $OutputNames) {
      if ($handled.ContainsKey($outName)) { continue }
      $expTracks = Get-ExpectedForOutput $ModeName $outName $baseline
      if ($paths.ContainsKey($outName) -and $paths[$outName]) {
        Measure-Output $CaseId $outName $paths[$outName] $expTracks $script:Refs $dataBase | Out-Null
      } else {
        Emit-Unmeasured $CaseId $outName $expTracks 'FAIL' 'output was not produced'
      }
    }
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($deviceFixture) { Stop-FixtureProcess $deviceFixture }
    if ($appFixture) { Stop-FixtureProcess $appFixture }
  }
}

function Invoke-A1 {
  foreach ($mode in @('default', 'apps', 'devices')) {
    Invoke-ModeSuite 'A1' $mode @('replay')
  }
}

function Invoke-A2 {
  foreach ($mode in @('default', 'apps', 'devices')) {
    Invoke-ModeSuite 'A2' $mode @('replay', 'recording', 'timeline', 'export', 'trim', 'join', 'discord')
  }
}

function Invoke-A3 {
  $caseDir = Join-Path $script:OutDir 'cases\A3'
  $dataBase = Join-Path $script:OutDir 'data\A3'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  try {
    $config = New-BaseConfig $clips $shots
    $micId = $script:CableInputId
    if (-not $micId) { $micId = 'default' }
    $config.mixer_enabled = $true
    $config.audio_capture_mode = 'desktop'
    $config.desktop_enabled = $false
    $config.mic_enabled = $true
    $config.mic_device = $micId
    $config.mic_mono = $false
    $config.separate_tracks = $true
    $config.audio_tracks = 6
    $config.audio_apps = @()
    $config.audio_app_prefs = @{}
    $config.audio_sources = @(
      [ordered]@{
        id = 'desktop-1'; kind = 'desktop'; device_id = ''; exe = ''; window = ''; name = 'Desktop';
        enabled = $false; muted = $false; volume = 1.0; threshold_db = -60; track = -1
      },
      [ordered]@{
        id = 'input-1'; kind = 'input'; device_id = $micId; exe = ''; window = ''; name = 'Microphone';
        enabled = $true; muted = $false; volume = 1.0; threshold_db = -60; track = -1; device_track = 6
      }
    )
    $envs = @{
      BUFFRX_TEST_MIC_FILE = $script:LeftMicWav
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
    }
    $eng = Start-PrivateEngine 'A3' $dataBase $config $envs
    Start-BufferReady $eng
    $baseline = @(
      (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0 'left' }),
      (New-TrackExpectation 'BuffrX Track 2' @{}),
      (New-TrackExpectation 'BuffrX Track 3' @{}),
      (New-TrackExpectation 'BuffrX Track 4' @{}),
      (New-TrackExpectation 'BuffrX Track 5' @{}),
      (New-TrackExpectation 'BuffrX Microphone' @{ '440' = New-ToneExpectation 0.0 'left' })
    )
    $foldBase = @(
      (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0 'fold' }),
      (New-TrackExpectation 'BuffrX Track 2' @{}),
      (New-TrackExpectation 'BuffrX Track 3' @{}),
      (New-TrackExpectation 'BuffrX Track 4' @{}),
      (New-TrackExpectation 'BuffrX Track 5' @{}),
      (New-TrackExpectation 'BuffrX Microphone' @{ '440' = New-ToneExpectation 0.0 'fold' })
    )
    $steps = @(
      @{ Name = 'mono-off'; Mono = $false; Recreate = $false; Expect = $baseline },
      @{ Name = 'mono-on'; Mono = $true; Recreate = $false; Expect = $foldBase },
      @{ Name = 'mono-on-source-recreated'; Mono = $true; Recreate = $true; Expect = $foldBase },
      @{ Name = 'mono-off-source-recreated'; Mono = $false; Recreate = $true; Expect = $baseline }
    )
    foreach ($step in $steps) {
      $patch = @{ mic_mono = [bool]$step.Mono }
      $r = Ask-Engine $eng.Pipe 'config.set' @{ patch = $patch } 30000
      if (-not [bool]$r.ok) { throw ('config.set mic_mono failed: ' + [string]$r.error) }
      if ($step.Recreate) {
        $r = Ask-Engine $eng.Pipe 'config.set' @{ patch = @{ mic_enabled = $false } } 30000
        if (-not [bool]$r.ok) { throw ('config.set mic_enabled=false failed: ' + [string]$r.error) }
        Start-Sleep -Milliseconds 1200
        $r = Ask-Engine $eng.Pipe 'config.set' @{ patch = @{ mic_enabled = $true } } 30000
        if (-not [bool]$r.ok) { throw ('config.set mic_enabled=true failed: ' + [string]$r.error) }
      }
      Start-Sleep -Milliseconds 2500
      $before = @(Get-Mp4FullPaths $clips)
      $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 3 } 30000
      if (-not [bool]$save.ok) { throw ('buffer.save failed: ' + [string]$save.error) }
      $clip = Wait-NewClip $clips $before 90
      if (-not $clip) { throw ('no clip for ' + $step.Name) }
      Measure-Output 'A3' $step.Name $clip $step.Expect $script:LeftRefs $dataBase | Out-Null
    }
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
  }
}

function Wait-GroupAppConnected($Engine, [string]$ExeName, [bool]$WantConnected, [int]$TimeoutSec = 12) {
  $want = $ExeName.ToLowerInvariant()
  $ok = Wait-Until {
    $st = (Ask-Engine $Engine.Pipe 'status.get' @{} 5000).data
    $connected = $false
    foreach ($lane in @($st.audio.auto.lanes)) {
      foreach ($app in @($lane.apps)) {
        $key = [string]$app.key
        $exe = [string]$app.exe
        if ($key -ieq $want -or $exe -ieq $ExeName -or $key -ieq ([IO.Path]::GetFileNameWithoutExtension($ExeName).ToLowerInvariant() + '.exe')) {
          if ([string]$app.state -eq 'connected') { $connected = $true }
        }
      }
    }
    if ($WantConnected) { return $connected }
    return (-not $connected)
  } $TimeoutSec 300
  return $ok
}

function Measure-OutputNoTone([string]$CaseId, [string]$OutputName, [string]$File, [string]$Freq, [string]$DataRoot) {
  $expected = ($Freq + ':absent')
  if (-not $File -or -not (Test-Path -LiteralPath $File)) {
    Add-ResultLine $CaseId $OutputName 1 'missing' 'FAIL' $null $expected 'output file missing'
    return $true
  }
  $actual = @(Get-TrackInfo $File $DataRoot)
  if ($actual.Count -eq 0) {
    Add-ResultLine $CaseId $OutputName 1 'missing' 'FAIL' $null $expected 'no audio tracks in output'
    return $true
  }
  $duration = Get-FileDurationFfmpeg $File
  $info = Get-MediaInfoJson $File $DataRoot
  if ($info -and [bool]$info.ok -and $info.duration) { $duration = [double]$info.duration }
  $any = $false
  for ($i = 0; $i -lt $actual.Count; $i++) {
    $title = [string]$actual[$i].Title
    if (-not $title) { $title = 'Track ' + ($i + 1) }
    try {
      $m = Measure-Track $File $i 0 0 $duration
      $level = [double]$m.Tones[$Freq].Rms
      $present = ($level -gt -60.0)
      if ($present) { $any = $true }
      $status = 'PASS'
      $reason = ''
      if ($present) { $status = 'FAIL'; $reason = ($Freq + 'Hz present ' + (Format-DbValue $level) + 'dB') }
      Add-ResultLine $CaseId $OutputName ($i + 1) $title $status $m.Tones $expected $reason
    } catch {
      Add-ResultLine $CaseId $OutputName ($i + 1) $title 'FAIL' $null $expected ('measurement failed: ' + $_.Exception.Message)
      $any = $true
    }
  }
  return $any
}

function Measure-OutputInfo([string]$CaseId, [string]$OutputName, [string]$File, [string]$DataRoot, [string]$Note = '') {
  if (-not $File -or -not (Test-Path -LiteralPath $File)) {
    Add-ResultLine $CaseId $OutputName 1 'missing' 'INFO' $null 'none' ('no clip; ' + $Note).Trim('; ')
    return
  }
  $actual = @(Get-TrackInfo $File $DataRoot)
  if ($actual.Count -eq 0) {
    Add-ResultLine $CaseId $OutputName 1 'missing' 'INFO' $null 'none' ('no audio tracks; ' + $Note).Trim('; ')
    return
  }
  $duration = Get-FileDurationFfmpeg $File
  $info = Get-MediaInfoJson $File $DataRoot
  if ($info -and [bool]$info.ok -and $info.duration) { $duration = [double]$info.duration }
  for ($i = 0; $i -lt $actual.Count; $i++) {
    $title = [string]$actual[$i].Title
    if (-not $title) { $title = 'Track ' + ($i + 1) }
    try {
      $m = Measure-Track $File $i 0 0 $duration
      $present = @()
      foreach ($f in @('440', '660', '880')) {
        if ([double]$m.Tones[$f].Rms -gt -60.0) { $present += $f }
      }
      $reason = $Note
      if ($present.Count -gt 0) { $reason = ($reason + '; present=' + ($present -join ',')).Trim('; ') }
      else { $reason = ($reason + '; present=none').Trim('; ') }
      Add-ResultLine $CaseId $OutputName ($i + 1) $title 'INFO' $m.Tones 'observed' $reason
    } catch {
      Add-ResultLine $CaseId $OutputName ($i + 1) $title 'INFO' $null 'observed' ('measurement failed: ' + $_.Exception.Message)
    }
  }
}

function Invoke-LegacyAppsInfo([string]$CaseId) {
  $caseDir = Join-Path $script:OutDir ('cases\' + $CaseId + '-legacy-apps')
  $dataBase = Join-Path $script:OutDir ('data\' + $CaseId + '-legacy-apps')
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  $fx = $null
  try {
    $config = New-BaseConfig $clips $shots
    $config.mixer_enabled = $false
    $config.audio_capture_mode = 'apps'
    $config.desktop_enabled = $false
    $config.mic_enabled = $false
    $config.separate_tracks = $true
    $config.audio_tracks = 3
    $config.audio_apps = @([ordered]@{
      window = ('Matrix App:MatrixApp:' + $script:MatrixAppName); exe = $script:MatrixAppName; title = 'Matrix App';
      kind = ''; track = 3; volume = 1.0; muted = $false
    })
    $config.audio_apps_chosen = $true
    $fx = Start-FixtureProcess $script:MatrixAppExe 'tone' 660 'CABLE'
    $eng = Start-PrivateEngine ($CaseId + '-legacy-apps') $dataBase $config @{}
    Start-BufferReady $eng
    Start-Sleep -Milliseconds 2200
    $before = @(Get-Mp4FullPaths $clips)
    $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 3 } 30000
    if (-not [bool]$save.ok) { throw ('buffer.save failed: ' + [string]$save.error) }
    $clip = Wait-NewClip $clips $before 90
    Measure-OutputInfo $CaseId 'legacy-apps' $clip $dataBase 'legacy mixer_enabled=false apps path'
  } catch {
    Add-ResultLine $CaseId 'legacy-apps' 1 'missing' 'INFO' $null 'none' ('legacy apps path: ' + $_.Exception.Message)
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($fx) { Stop-FixtureProcess $fx }
  }
}

function Invoke-A4 {
  $caseDir = Join-Path $script:OutDir 'cases\A4'
  $dataBase = Join-Path $script:OutDir 'data\A4'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  $fixtures = @()
  $hold = $null
  $baseline = @(
    (New-TrackExpectation 'BuffrX Mix' @{ '660' = New-ToneExpectation 0.0 }),
    (New-TrackExpectation 'BuffrX Track 2' @{}),
    (New-TrackExpectation 'BuffrX Desktop' @{}),
    (New-TrackExpectation 'BuffrX Track 4' @{}),
    (New-TrackExpectation 'BuffrX app' @{ '660' = New-ToneExpectation 0.0 })
  )
  $noneExp = @(
    (New-TrackExpectation 'BuffrX Mix' @{}),
    (New-TrackExpectation 'BuffrX Track 2' @{}),
    (New-TrackExpectation 'BuffrX Desktop' @{}),
    (New-TrackExpectation 'BuffrX Track 4' @{}),
    (New-TrackExpectation 'BuffrX app' @{})
  )
  $appKey = $script:MatrixAppName
  try {
    $config = New-ModeConfig 'apps' $clips $shots @{
      audio_sources = @(New-GroupSources $true $false)
      mic_enabled = $false
    }
    $hold = Start-FixtureProcess $script:MatrixHoldExe 'silence' 660 'CABLE'
    $fixtures += $hold
    $envs = @{
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$hold.Id
    }
    $eng = Start-PrivateEngine 'A4' $dataBase $config $envs
    Start-BufferReady $eng
    Start-Sleep -Milliseconds 800

    # app starts after engine
    $f = Start-FixtureProcess $script:MatrixAppExe 'tone' 660 'CABLE'
    $fixtures += $f
    $null = Wait-GroupAppConnected $eng $script:MatrixAppName $true 12
    Start-Sleep -Milliseconds 1800
    $before = @(Get-Mp4FullPaths $clips)
    $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 3 } 30000
    if (-not [bool]$save.ok) { throw ('buffer.save failed: ' + [string]$save.error) }
    $clip = Wait-NewClip $clips $before 90
    if (-not $clip) { Emit-Unmeasured 'A4' 'starts-after-engine' $baseline 'FAIL' 'no clip' } else {
      Measure-Output 'A4' 'starts-after-engine' $clip $baseline $script:Refs $dataBase | Out-Null
    }

    # silent app is not a stall
    try {
      $f.StandardInput.WriteLine('silence'); $f.StandardInput.Flush()
      Start-Sleep -Milliseconds 1500
      $before = @(Get-Mp4FullPaths $clips)
      $rec = Ask-Engine $eng.Pipe 'recording.start' @{} 30000
      if (-not [bool]$rec.ok) { throw ('recording.start failed: ' + [string]$rec.error) }
      $started = Wait-Until {
        $st = (Ask-Engine $eng.Pipe 'status.get' @{} 5000).data
        return [bool]$st.recording
      } 20 300
      if (-not $started) { throw 'recording did not start for silent app' }
      Start-Sleep -Milliseconds 4000
      $stMid = (Ask-Engine $eng.Pipe 'status.get' @{} 5000).data
      if (-not [bool]$stMid.recording) { throw 'recording stalled while the app was silent' }
      $stop = Ask-Engine $eng.Pipe 'recording.stop' @{} 30000
      $clipSilent = Wait-NewClip $clips $before 120
      if (-not $clipSilent) { throw 'silent app recording wrote no clip' }
      Measure-Output 'A4' 'silent-app' $clipSilent $noneExp $script:Refs $dataBase | Out-Null
    } catch {
      Emit-Unmeasured 'A4' 'silent-app' $noneExp 'FAIL' $_.Exception.Message
    }

    # app exits and restarts
    try {
      Stop-FixtureProcess $f
      $fixtures = @($fixtures | Where-Object { $_ -ne $f })
      $null = Wait-GroupAppConnected $eng $script:MatrixAppName $false 10
      $f2 = Start-FixtureProcess $script:MatrixAppExe 'tone' 660 'CABLE'
      $fixtures += $f2
      $null = Wait-GroupAppConnected $eng $script:MatrixAppName $true 15
      Start-Sleep -Milliseconds 1800
      $before = @(Get-Mp4FullPaths $clips)
      $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 3 } 30000
      $clipRestart = Wait-NewClip $clips $before 90
      if (-not $clipRestart) { throw 'no clip after app restart' }
      Measure-Output 'A4' 'exit-restart' $clipRestart $baseline $script:Refs $dataBase | Out-Null
    } catch {
      Emit-Unmeasured 'A4' 'exit-restart' $baseline 'FAIL' $_.Exception.Message
    }

    # two instances, one tone and one silent
    try {
      $f3 = Start-FixtureProcess $script:MatrixAppExe 'silence' 660 'CABLE'
      $fixtures += $f3
      Start-Sleep -Milliseconds 2200
      $before = @(Get-Mp4FullPaths $clips)
      $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 3 } 30000
      $clipTwo = Wait-NewClip $clips $before 90
      if (-not $clipTwo) { throw 'no clip with two instances' }
      Measure-Output 'A4' 'two-instances' $clipTwo $baseline $script:Refs $dataBase | Out-Null
      foreach ($p in @($f3, $f2)) {
        if ($p) { Stop-FixtureProcess $p; $fixtures = @($fixtures | Where-Object { $_ -ne $p }) }
      }
    } catch {
      Emit-Unmeasured 'A4' 'two-instances' $baseline 'FAIL' $_.Exception.Message
    }

    # blocked target rejected, and an excluded app is silent
    try {
      $blocked = @(
        [ordered]@{ window = 'Sonar:class:SteelSeriesSonar.exe'; exe = 'SteelSeriesSonar.exe'; title = 'SteelSeries Sonar'; kind = ''; track = 3; volume = 1.0; muted = $false }
      )
      $reply = Ask-Engine $eng.Pipe 'config.set' @{ patch = @{ audio_apps = $blocked } } 30000
      $cfgNow = (Ask-Engine $eng.Pipe 'config.get' @{} 10000).data
      $stillEmpty = (@($cfgNow.audio_apps).Count -eq 0)
      $rejected = (-not [bool]$reply.ok) -and $stillEmpty
      $why = ''
      if (-not $rejected) { $why = ('blocked app was not rejected: ' + [string]$reply.error) }
      Add-ResultLine 'A4' 'blocked-rejected' 1 'SteelSeriesSonar.exe' $(if ($rejected) { 'PASS' } else { 'FAIL' }) $null @{} $why

      $excludeReply = Ask-Engine $eng.Pipe 'config.set' @{ patch = @{ audio_app_prefs = @{ $appKey = @{ excluded = $true } } } } 30000
      if (-not [bool]$excludeReply.ok) { throw ('could not exclude app: ' + [string]$excludeReply.error) }
      $f4 = Start-FixtureProcess $script:MatrixAppExe 'tone' 660 'CABLE'
      $fixtures += $f4
      Start-Sleep -Milliseconds 2400
      $before = @(Get-Mp4FullPaths $clips)
      $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 3 } 30000
      $clipExcluded = Wait-NewClip $clips $before 90
      if (-not $clipExcluded) { throw 'no clip for excluded app' }
      Measure-Output 'A4' 'excluded-silent' $clipExcluded $noneExp $script:Refs $dataBase | Out-Null
      Stop-FixtureProcess $f4
      $fixtures = @($fixtures | Where-Object { $_ -ne $f4 })
    } catch {
      Add-ResultLine 'A4' 'blocked-rejected' 1 'SteelSeriesSonar.exe' 'FAIL' $null @{} $_.Exception.Message
    }
  } finally {
    foreach ($p in $fixtures) { Stop-FixtureProcess $p }
    if ($eng) { Stop-EngineProcess $eng }
  }
  try { Invoke-LegacyAppsInfo 'A4' } catch { }
}
function Invoke-A2b {
  $caseDir = Join-Path $script:OutDir 'cases\A2b'
  $dataBase = Join-Path $script:OutDir 'data\A2b'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  $f1 = $null
  $f2 = $null
  try {
    $micId = $script:CableInputId
    if (-not $micId) { $micId = 'default' }
    $config = New-BaseConfig $clips $shots
    $config.config_version = 13
    $config.audio_capture_mode = 'apps'
    $config.desktop_enabled = $false
    $config.mic_enabled = $false
    $config.mic_device = $micId
    $config.separate_tracks = $true
    $config.audio_tracks = 3
    $config.audio_apps = @(
      [ordered]@{ window = ('Matrix App:MatrixApp:' + $script:MatrixAppName); exe = $script:MatrixAppName; title = 'Matrix App'; kind = ''; track = 3; volume = 1.0; muted = $false },
      [ordered]@{ window = ('Matrix App2:MatrixApp2:' + $script:MatrixApp2Name); exe = $script:MatrixApp2Name; title = 'Matrix App 2'; kind = ''; track = 4; volume = 1.0; muted = $false }
    )
    $config.audio_apps_chosen = $true
    foreach ($key in @('mixer_enabled', 'audio_sources', 'audio_app_prefs', 'audio_other_volume', 'audio_other_muted')) { $config.Remove($key) }
    $f1 = Start-FixtureProcess $script:MatrixAppExe 'tone' 660 'CABLE'
    $f2 = Start-FixtureProcess $script:MatrixApp2Exe 'tone' 880 'CABLE'
    $envs = @{
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$f2.Id
    }
    $eng = Start-PrivateEngine 'A2b' $dataBase $config $envs
    Start-BufferReady $eng
    Start-Sleep -Milliseconds 3800
    $before = @(Get-Mp4FullPaths $clips)
    $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 4 } 30000
    if (-not [bool]$save.ok) { throw ('buffer.save failed: ' + [string]$save.error) }
    $clip = Wait-NewClip $clips $before 90
    $expected1 = @{ '660' = New-ToneExpectation 0.0; '880' = New-ToneExpectation 0.0 }
    if (-not $clip) {
      Add-ResultLine 'A2b' 'replay' 1 'missing' 'FAIL' $null $expected1 'no clip saved'
      return
    }
    $actual = @(Get-TrackInfo $clip $dataBase)
    if ($actual.Count -eq 0) {
      Add-ResultLine 'A2b' 'replay' 1 'missing' 'FAIL' $null $expected1 'no audio tracks'
      return
    }
    $duration = Get-FileDurationFfmpeg $clip
    $info = Get-MediaInfoJson $clip $dataBase
    if ($info -and [bool]$info.ok -and $info.duration) { $duration = [double]$info.duration }
    $rows = @()
    $present660 = @()
    $present880 = @()
    for ($i = 0; $i -lt $actual.Count; $i++) {
      $title = [string]$actual[$i].Title
      if (-not $title) { $title = 'Track ' + ($i + 1) }
      $m = Measure-Track $clip $i 0 0 $duration
      $l660 = [double]$m.Tones['660'].Rms
      $l880 = [double]$m.Tones['880'].Rms
      $p660 = ([Math]::Abs($l660 - $script:ExpectedToneDb) -le 1.0)
      $p880 = ([Math]::Abs($l880 - $script:ExpectedToneDb) -le 1.0)
      if ($p660) { $present660 += [string]($i + 1) }
      if ($p880) { $present880 += [string]($i + 1) }
      $rows += [pscustomobject]@{ Index = $i + 1; Title = $title; Measure = $m; P660 = $p660; P880 = $p880 }
    }
    $tracks660 = 'none'
    if ($present660.Count -gt 0) { $tracks660 = $present660 -join ',' }
    $tracks880 = 'none'
    if ($present880.Count -gt 0) { $tracks880 = $present880 -join ',' }
    $track1 = $rows[0]
    $track1Ok = $track1.P660 -and $track1.P880
    $reason = ('660_present_tracks=' + $tracks660 + '; 880_present_tracks=' + $tracks880)
    $status = 'FAIL'
    if ($track1Ok) { $status = 'PASS' }
    Add-ResultLine 'A2b' 'replay' 1 $track1.Title $status $track1.Measure.Tones $expected1 $reason
    for ($r = 1; $r -lt $rows.Count; $r++) {
      $row = $rows[$r]
      Add-ResultLine 'A2b' 'replay' $row.Index $row.Title 'INFO' $row.Measure.Tones 'observed' $reason
    }
  } catch {
    Add-ResultLine 'A2b' 'replay' 1 'error' 'FAIL' $null @{} $_.Exception.Message
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($f1) { Stop-FixtureProcess $f1 }
    if ($f2) { Stop-FixtureProcess $f2 }
  }
}

function Invoke-A2c {
  $caseDir = Join-Path $script:OutDir 'cases\A2c'
  $dataBase = Join-Path $script:OutDir 'data\A2c'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  $fixture = $null
  try {
    $micId = $script:CableInputId
    if (-not $micId) { $micId = 'default' }
    $config = New-BaseConfig $clips $shots
    $config.mixer_enabled = $true
    $config.audio_capture_mode = 'desktop'
    $config.desktop_enabled = $false
    $config.mic_enabled = $true
    $config.mic_device = $micId
    $config.separate_tracks = $true
    $config.audio_tracks = 6
    $config.audio_apps = @()
    $config.audio_app_prefs = @{}
    $config.audio_sources = @(New-GroupSources $false $true)
    $config.timeline_minutes = 30
    $config.timeline_everywhere = $true
    $fixture = Start-FixtureProcess $script:Matrix880Exe 'tone' 880 'CABLE'
    $envs = @{
      BUFFRX_TEST_MIC_FILE = $script:MicWav
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$fixture.Id
    }
    $eng = Start-PrivateEngine 'A2c' $dataBase $config $envs
    Start-BufferReady $eng
    Start-Sleep -Milliseconds 3500
    $before = @(Get-Mp4FullPaths $clips)
    $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 4 } 30000
    if (-not [bool]$save.ok) { throw ('buffer.save failed: ' + [string]$save.error) }
    $replayClip = Wait-NewClip $clips $before 90
    if (-not $replayClip) { throw 'no replay clip saved' }

    $before = @(Get-Mp4FullPaths $clips)
    $recStart = Ask-Engine $eng.Pipe 'recording.start' @{} 30000
    if (-not [bool]$recStart.ok) { throw ('recording.start failed: ' + [string]$recStart.error) }
    $started = Wait-Until {
      $st = (Ask-Engine $eng.Pipe 'status.get' @{} 5000).data
      return [bool]$st.recording
    } 25 300
    if (-not $started) { throw 'manual recording did not start' }
    Start-Sleep -Milliseconds 4000
    $recStop = Ask-Engine $eng.Pipe 'recording.stop' @{} 30000
    if (-not [bool]$recStop.ok) { throw ('recording.stop failed: ' + [string]$recStop.error) }
    $recordingClip = Wait-NewClip $clips $before 120
    if (-not $recordingClip) { throw 'manual recording wrote no clip' }

    $timelinePath = Join-Path $clips 'Timeline'
    $readyChunks = @()
    $chunkDeadline = [DateTime]::UtcNow.AddSeconds(30)
    while ([DateTime]::UtcNow -lt $chunkDeadline -and $readyChunks.Count -eq 0) {
      $chunks = @()
      if (Test-Path -LiteralPath $timelinePath) {
        $chunks = @(Get-ChildItem -LiteralPath $timelinePath -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue |
          Where-Object { $_.Name -notmatch '\.part' })
      }
      foreach ($chunk in $chunks) {
        if ($readyChunks -contains $chunk.FullName) { continue }
        if (Wait-ClipReady $chunk.FullName 3) { $readyChunks += $chunk.FullName }
      }
      if ($readyChunks.Count -eq 0) { Start-Sleep -Milliseconds 500 }
    }
    $tl = (Ask-Engine $eng.Pipe 'timeline.get' @{} 10000).data
    $session = [string]$tl.current_session
    $tlStart = [double]$tl.available_start_ms
    Ask-Engine $eng.Pipe 'buffer.stop' @{} 15000 | Out-Null
    Start-Sleep -Milliseconds 1500
    $rangeFile = $null
    $lastRangeError = ''
    for ($attempt = 0; $attempt -lt 8 -and -not $rangeFile; $attempt++) {
      if (-not $session) {
        $tl = (Ask-Engine $eng.Pipe 'timeline.get' @{} 10000).data
        $session = [string]$tl.current_session
        $tlStart = [double]$tl.available_start_ms
      }
      if ($session) {
        $r = Ask-Engine $eng.Pipe 'clips.export_range' @{
          id = $session; start_ms = [int64]($tlStart + 200); end_ms = [int64]($tlStart + 3500); name = 'A2c range'
        } 120000
        if ([bool]$r.ok -and $r.data -and $r.data.file) { $rangeFile = [string]$r.data.file }
        else { $lastRangeError = [string]$r.error }
      } else { $lastRangeError = 'no timeline session' }
      if (-not $rangeFile) { Start-Sleep -Milliseconds 1000 }
    }
    Stop-EngineProcess $eng; $eng = $null
    Stop-FixtureProcess $fixture; $fixture = $null

    Measure-OutputNoTone 'A2c' 'replay' $replayClip '880' $dataBase | Out-Null
    Measure-OutputNoTone 'A2c' 'recording' $recordingClip '880' $dataBase | Out-Null
    if ($readyChunks.Count -eq 0) {
      Add-ResultLine 'A2c' 'timeline-chunk' 1 'missing' 'FAIL' $null '880:absent' 'no closed Timeline chunk found'
    } else {
      $ci = 1
      foreach ($chunkFile in $readyChunks) {
        Measure-OutputNoTone 'A2c' ('timeline-chunk' + $ci) $chunkFile '880' $dataBase | Out-Null
        $ci++
      }
    }
    if (-not $rangeFile) {
      Add-ResultLine 'A2c' 'export-range' 1 'missing' 'FAIL' $null '880:absent' ('clips.export_range failed: ' + $lastRangeError)
    } else {
      Measure-OutputNoTone 'A2c' 'export-range' $rangeFile '880' $dataBase | Out-Null
    }
  } catch {
    Add-ResultLine 'A2c' 'error' 1 '' 'FAIL' $null @{} $_.Exception.Message
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($fixture) { Stop-FixtureProcess $fixture }
  }
}
function Invoke-A2d {
  $caseDir = Join-Path $script:OutDir 'cases\A2d'
  $dataBase = Join-Path $script:OutDir 'data\A2d'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  $fixture = $null
  try {
    $config = New-ModeConfig 'default' $clips $shots
    $fixture = Start-FixtureProcess $script:Matrix880Exe 'tone' 880 'CABLE'
    $envs = @{
      BUFFRX_TEST_MIC_FILE = $script:MicWav
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$fixture.Id
    }
    $eng = Start-PrivateEngine 'A2d' $dataBase $config $envs
    Start-BufferReady $eng

    $timelinePath = Join-Path $clips 'Timeline'
    $readyChunks = @()
    $chunkDeadline = [DateTime]::UtcNow.AddSeconds(45)
    while ([DateTime]::UtcNow -lt $chunkDeadline -and $readyChunks.Count -eq 0) {
      $chunks = @()
      if (Test-Path -LiteralPath $timelinePath) {
        $chunks = @(Get-ChildItem -LiteralPath $timelinePath -Recurse -File -Filter '*.mp4' -ErrorAction SilentlyContinue |
          Where-Object { $_.Name -notmatch '\.part' })
      }
      foreach ($chunk in $chunks) {
        if ($readyChunks -contains $chunk.FullName) { continue }
        if (Wait-ClipReady $chunk.FullName 3) { $readyChunks += $chunk.FullName }
      }
      if ($readyChunks.Count -eq 0) { Start-Sleep -Milliseconds 500 }
    }
    $tl = (Ask-Engine $eng.Pipe 'timeline.get' @{} 10000).data
    $session = [string]$tl.current_session
    $tlStart = [double]$tl.available_start_ms
    Ask-Engine $eng.Pipe 'buffer.stop' @{} 15000 | Out-Null
    Start-Sleep -Milliseconds 1500
    $rangeFile = $null
    $lastRangeError = ''
    for ($attempt = 0; $attempt -lt 8 -and -not $rangeFile; $attempt++) {
      if (-not $session) {
        $tl = (Ask-Engine $eng.Pipe 'timeline.get' @{} 10000).data
        $session = [string]$tl.current_session
        $tlStart = [double]$tl.available_start_ms
      }
      if ($session) {
        $r = Ask-Engine $eng.Pipe 'clips.export_range' @{
          id = $session; start_ms = [int64]($tlStart + 200); end_ms = [int64]($tlStart + 3500); name = 'A2d range'
        } 120000
        if ([bool]$r.ok -and $r.data -and $r.data.file) { $rangeFile = [string]$r.data.file }
        else { $lastRangeError = [string]$r.error }
      } else { $lastRangeError = 'no timeline session' }
      if (-not $rangeFile) { Start-Sleep -Milliseconds 1000 }
    }
    Stop-EngineProcess $eng; $eng = $null
    Stop-FixtureProcess $fixture; $fixture = $null

    $chunkFile = $null
    if ($readyChunks.Count -gt 0) { $chunkFile = [string]$readyChunks[0] }
    $chunkTracks = @()
    $chunkHasSpare = $false
    if ($chunkFile) {
      $chunkTracks = @(Get-TrackInfo $chunkFile $dataBase)
      $chunkHasSpare = @($chunkTracks | Where-Object { [string]$_.Title -eq 'BuffrX Spare' }).Count -gt 0
    }
    if (-not $chunkHasSpare) {
      Add-ResultLine 'A2d' 'timeline-chunk' 1 'BuffrX Spare' 'FAIL' $null @{} 'chunk has no spare track, case proves nothing'
    } else {
      Add-ResultLine 'A2d' 'timeline-chunk' 1 'BuffrX Spare' 'PASS' $null @{} ('audio_tracks=' + $chunkTracks.Count)
    }

    if (-not $rangeFile) {
      Add-ResultLine 'A2d' 'export-range' 1 'missing' 'FAIL' $null @{} ('clips.export_range failed: ' + $lastRangeError)
      return
    }
    $exportTracks = @(Get-TrackInfo $rangeFile $dataBase)
    $exportHasSpare = @($exportTracks | Where-Object { [string]$_.Title -eq 'BuffrX Spare' }).Count -gt 0
    $oneFewer = ($exportTracks.Count -eq ($chunkTracks.Count - 1))
    $exportOk = $chunkHasSpare -and (-not $exportHasSpare) -and $oneFewer
    $reason = 'chunk_tracks=' + $chunkTracks.Count + ' export_tracks=' + $exportTracks.Count + ' export_has_spare=' + $exportHasSpare
    Add-ResultLine 'A2d' 'export-range' 1 'BuffrX Spare' $(if ($exportOk) { 'PASS' } else { 'FAIL' }) $null @{} $reason
  } catch {
    Add-ResultLine 'A2d' 'error' 1 '' 'FAIL' $null @{} $_.Exception.Message
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($fixture) { Stop-FixtureProcess $fixture }
  }
}

function Invoke-A6 {
  $caseDir = Join-Path $script:OutDir 'cases\A6'
  $dataBase = Join-Path $script:OutDir 'data\A6'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  $fixture = $null
  try {
    $config = New-ModeConfig 'devices' $clips $shots
    $fixture = Start-FixtureProcess $script:Matrix880Exe 'tone' 880 'CABLE'
    $envs = @{
      BUFFRX_TEST_MIC_FILE = $script:MicWav
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$fixture.Id
    }
    $eng = Start-PrivateEngine 'A6' $dataBase $config $envs
    Start-BufferReady $eng
    Start-Sleep -Milliseconds 1500
    $before = @(Get-Mp4FullPaths $clips)
    $start = Ask-Engine $eng.Pipe 'recording.start' @{} 30000
    if (-not [bool]$start.ok) { throw ('recording.start failed: ' + [string]$start.error) }
    $started = Wait-Until {
      $st = (Ask-Engine $eng.Pipe 'status.get' @{} 5000).data
      return [bool]$st.recording
    } 25 250
    if (-not $started) { throw 'manual recording did not start' }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    Start-Sleep -Milliseconds 3200
    $tMute = $sw.Elapsed.TotalSeconds
    $r = Ask-Engine $eng.Pipe 'audio.set' @{ audio_sources = @(New-DeviceSources $true 1.0 4 $false 1.0 5) } 30000
    if (-not [bool]$r.ok) { throw ('live mute failed: ' + [string]$r.error) }
    Start-Sleep -Milliseconds 3200
    $tVol = $sw.Elapsed.TotalSeconds
    $r = Ask-Engine $eng.Pipe 'audio.set' @{ audio_sources = @(New-DeviceSources $false 0.5 4 $false 1.0 5) } 30000
    if (-not [bool]$r.ok) { throw ('live volume failed: ' + [string]$r.error) }
    Start-Sleep -Milliseconds 3200
    $tReassign = $sw.Elapsed.TotalSeconds
    $rTrack = Ask-Engine $eng.Pipe 'audio.set' @{ audio_sources = @(New-DeviceSources $false 0.5 6 $false 1.0 5) } 30000
    Start-Sleep -Milliseconds 1200
    $tMode = $sw.Elapsed.TotalSeconds
    $rMode = Ask-Engine $eng.Pipe 'config.set' @{ patch = @{ audio_capture_mode = 'apps' } } 30000
    Start-Sleep -Milliseconds 1800
    $sw.Stop()
    $stop = Ask-Engine $eng.Pipe 'recording.stop' @{} 30000
    if (-not [bool]$stop.ok) { throw ('recording.stop failed: ' + [string]$stop.error) }
    $clip = Wait-NewClip $clips $before 120
    if (-not $clip) { throw 'manual recording wrote no clip' }
    $newClips = @(Get-Mp4FullPaths $clips | Where-Object { $before -notcontains $_ })
    $oneFile = ($newClips.Count -eq 1)
    $info = Get-MediaInfoJson $clip $dataBase
    $totalDur = 4.0
    if ($info -and $info.duration) { $totalDur = [double]$info.duration }
    $fileReason = ''
    if (-not $oneFile) { $fileReason = ('expected ONE recording file, found ' + $newClips.Count) }
    if (-not [bool]$rTrack.ok -and -not ([string]$rTrack.error -match '(?i)recording')) { $fileReason = ($fileReason + '; track reassignment refusal: ' + [string]$rTrack.error).Trim('; ') }
    if ([bool]$rTrack.ok) { $fileReason = ($fileReason + '; track reassignment was accepted during recording').Trim('; ') }
    if (-not [bool]$rMode.ok -and -not ([string]$rMode.error -match '(?i)recording')) { $fileReason = ($fileReason + '; mode switch refusal: ' + [string]$rMode.error).Trim('; ') }
    # A legacy audio_capture_mode patch is accepted and ignored under the mixer: no rebuild, one file.

    $baseBefore = @(
      (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0; '880' = New-ToneExpectation 0.0 }),
      (New-TrackExpectation 'BuffrX Track 2' @{}),
      (New-TrackExpectation 'BuffrX Track 3' @{}),
      (New-TrackExpectation 'BuffrX VB-CABLE' @{ '880' = New-ToneExpectation 0.0 }),
      (New-TrackExpectation 'BuffrX Mic Test' @{ '440' = New-ToneExpectation 0.0 })
    )
    $baseMuted = @(
      (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0 }),
      (New-TrackExpectation 'BuffrX Track 2' @{}),
      (New-TrackExpectation 'BuffrX Track 3' @{}),
      (New-TrackExpectation 'BuffrX VB-CABLE' @{}),
      (New-TrackExpectation 'BuffrX Mic Test' @{ '440' = New-ToneExpectation 0.0 })
    )
    $halfDb = 20.0 * [Math]::Log10(0.5)
    $baseVol = @(
      (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation 0.0; '880' = New-ToneExpectation $halfDb }),
      (New-TrackExpectation 'BuffrX Track 2' @{}),
      (New-TrackExpectation 'BuffrX Track 3' @{}),
      (New-TrackExpectation 'BuffrX VB-CABLE' @{ '880' = New-ToneExpectation $halfDb }),
      (New-TrackExpectation 'BuffrX Mic Test' @{ '440' = New-ToneExpectation 0.0 })
    )
    $segments = @(
      @{ Name = 'before'; Start = 0.8; End = [Math]::Max(1.8, $tMute - 0.8); Expect = $baseBefore },
      @{ Name = 'muted'; Start = $tMute + 0.8; End = $tVol - 0.5; Expect = $baseMuted },
      @{ Name = 'volume'; Start = $tVol + 0.8; End = $tReassign - 0.5; Expect = $baseVol },
      @{ Name = 'refused'; Start = $tReassign + 1.8; End = $totalDur - 0.4; Expect = $baseVol }
    )
    foreach ($seg in $segments) {
      $s = [Math]::Max(0.0, [double]$seg.Start)
      $e = [Math]::Min($totalDur, [double]$seg.End)
      if ($e -le $s + 0.4) {
        Emit-Unmeasured 'A6' $seg.Name $seg.Expect 'FAIL' ('invalid slice ' + $s.ToString('0.0') + '-' + $e.ToString('0.0') + 's')
        continue
      }
      Measure-Output 'A6' $seg.Name $clip $seg.Expect $script:Refs $dataBase $s $e $fileReason | Out-Null
    }
  } catch {
    Add-ResultLine 'A6' 'error' 1 '' 'FAIL' $null @{} $_.Exception.Message
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($fixture) { Stop-FixtureProcess $fixture }
  }
}

function Invoke-A8 {
  $caseDir = Join-Path $script:OutDir 'cases\A8'
  $dataBase = Join-Path $script:OutDir 'data\A8'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $deviceFixture = $null
  $eng = $null
  try {
    # 0.6.1-style flat config: keys as written by 0.6.1 (config.cpp at 3503288c), version 13.
    $micId = $script:CableInputId
    if (-not $micId) { $micId = 'default' }
    $old = New-BaseConfig $clips $shots
    $old.config_version = 13
    $old.audio_capture_mode = 'desktop'
    $old.audio_capture_legacy_mode = ''
    $old.desktop_enabled = $true
    $old.desktop_volume = 0.5
    $old.desktop_muted = $false
    $old.desktop_device = $script:CableOutputId
    $old.mic_enabled = $true
    $old.mic_volume = 0.5
    $old.mic_gain_db = 0
    $old.mic_muted = $false
    $old.mic_device = $micId
    $old.mic_noise_suppress = $false
    $old.mic_noise_gate = $false
    $old.separate_tracks = $true
    $old.audio_tracks = 3
    $old.audio_bitrate_kbps = 192
    $old.audio_apps = @()
    $old.audio_apps_chosen = $false
    $old.audio_app_prefs = @{}
    $old.audio_other_volume = 1.0
    $old.audio_other_muted = $false
    $old.launch_on_startup = $false
    $old.notifications = $false
    $old.notification_sound = $false
    $old.notify_sound_while_recording = $false
    $old.auto_game_capture = $false
    foreach ($key in @('mixer_enabled', 'audio_sources', 'audio_app_prefs', 'audio_other_volume', 'audio_other_muted')) { $old.Remove($key) }
    $deviceFixture = Start-FixtureProcess $script:Matrix880Exe 'tone' 880 'CABLE'
    $envs = @{
      BUFFRX_TEST_MIC_FILE = $script:MicWav
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$deviceFixture.Id
    }
    $eng = Start-PrivateEngine 'A8-0.6.1' $dataBase $old $envs
    $cfg = (Ask-Engine $eng.Pipe 'config.get' @{} 15000).data
    $sources = @($cfg.audio_sources)
    $outSrc = @($sources | Where-Object { [string]$_.kind -eq 'output' -and [string]$_.device_id -eq $script:CableOutputId }) | Select-Object -First 1
    $inSrc = @($sources | Where-Object { [string]$_.kind -eq 'input' -and [string]$_.device_id -eq $micId }) | Select-Object -First 1
    $migrationOk = ($cfg.config_version -eq 15) -and [bool]$cfg.mixer_enabled -and ($null -ne $outSrc) -and
                   ([Math]::Abs([double]$outSrc.volume - 0.5) -lt 0.001) -and [bool]$outSrc.enabled -and
                   ($null -ne $inSrc) -and ([Math]::Abs([double]$inSrc.volume - 0.5) -lt 0.001) -and [bool]$inSrc.enabled -and
                   ([int]$cfg.audio_tracks -eq 3) -and [bool]$cfg.separate_tracks
    $why = ''
    if (-not $migrationOk) { $why = '0.6.1-style config migration lost named output, controls or tracks' }
    Start-BufferReady $eng
    Start-Sleep -Milliseconds 2500
    $before = @(Get-Mp4FullPaths $clips)
    $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 4 } 30000
    $clip = Wait-NewClip $clips $before 90
    $expOld = @(
      (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation -6.0206; '880' = New-ToneExpectation -6.0206 }),
      (New-TrackExpectation 'BuffrX Microphone' @{ '440' = New-ToneExpectation -6.0206 }),
      (New-TrackExpectation 'BuffrX Desktop' @{ '880' = New-ToneExpectation -6.0206 }),
      (New-TrackExpectation 'BuffrX Track 4' @{}),
      (New-TrackExpectation 'BuffrX Track 5' @{})
    )
    if (-not $clip) { Emit-Unmeasured 'A8' '0.6.1-migrated' $expOld 'FAIL' ($why + '; no clip saved').Trim('; ') }
    else { Measure-Output 'A8' '0.6.1-migrated' $clip $expOld $script:Refs $dataBase 0 0 $why | Out-Null }
    Stop-EngineProcess $eng; $eng = $null
    Stop-FixtureProcess $deviceFixture; $deviceFixture = $null

    # Version 13 profile/config with SteelSeries Sonar - Media selected by fake endpoint id.
    $dataBase2 = Join-Path $script:OutDir 'data\A8-sonar'
    $clips2 = Join-Path $dataBase2 'clips'
    $shots2 = Join-Path $dataBase2 'screenshots'
    New-Item -ItemType Directory -Force -Path $dataBase2, $clips2, $shots2, (Join-Path $clips2 'Screenshots') | Out-Null
    $sonarId = '{0.0.0.00000000}.{media-sonar}'
    $sens = New-BaseConfig $clips2 $shots2
    $sens.config_version = 13
    $sens.audio_capture_mode = 'desktop'
    $sens.audio_capture_legacy_mode = ''
    $sens.desktop_enabled = $true
    $sens.desktop_volume = 0.35
    $sens.desktop_muted = $false
    $sens.desktop_device = $sonarId
    $sens.mic_enabled = $true
    $sens.mic_volume = 0.5
    $sens.mic_gain_db = 0
    $sens.mic_muted = $false
    $sens.mic_device = $micId
    $sens.mic_noise_suppress = $false
    $sens.mic_noise_gate = $false
    $sens.separate_tracks = $true
    $sens.audio_tracks = 4
    $sens.audio_bitrate_kbps = 192
    $sens.audio_apps = @()
    $sens.audio_apps_chosen = $false
    $sens.audio_app_prefs = @{}
    $sens.audio_other_volume = 1.0
    $sens.audio_other_muted = $false
    foreach ($key in @('mixer_enabled', 'audio_sources', 'audio_app_prefs', 'audio_other_volume', 'audio_other_muted')) { $sens.Remove($key) }
    $deviceFixture = Start-FixtureProcess $script:Matrix880Exe 'silence' 880 'CABLE'
    $envs2 = @{
      BUFFRX_TEST_MIC_FILE = $script:MicWav
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$deviceFixture.Id
    }
    $eng = Start-PrivateEngine 'A8-sonar' $dataBase2 $sens $envs2
    $cfg2 = (Ask-Engine $eng.Pipe 'config.get' @{} 15000).data
    $sources2 = @($cfg2.audio_sources)
    $sonarSrc = @($sources2 | Where-Object { [string]$_.kind -eq 'output' -and [string]$_.device_id -eq $sonarId }) | Select-Object -First 1
    $inSrc2 = @($sources2 | Where-Object { [string]$_.kind -eq 'input' -and [string]$_.device_id -eq $micId }) | Select-Object -First 1
    $sonarOk = ($cfg2.config_version -eq 15) -and [bool]$cfg2.mixer_enabled -and ($null -ne $sonarSrc) -and
               ([Math]::Abs([double]$sonarSrc.volume - 0.35) -lt 0.001) -and [bool]$sonarSrc.enabled -and -not [bool]$sonarSrc.muted -and
               ($null -ne $inSrc2) -and ([Math]::Abs([double]$inSrc2.volume - 0.5) -lt 0.001) -and [bool]$inSrc2.enabled -and
               ([int]$cfg2.audio_tracks -eq 4) -and [bool]$cfg2.separate_tracks
    $why2 = ''
    if (-not $sonarOk) { $why2 = 'version 13 Sonar Media output migration lost endpoint, controls or tracks' }
    Start-BufferReady $eng
    Start-Sleep -Milliseconds 2500
    $before = @(Get-Mp4FullPaths $clips2)
    $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 4 } 30000
    $clip2 = Wait-NewClip $clips2 $before 90
    $expSonar = @(
      (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation -6.0206 }),
      (New-TrackExpectation 'BuffrX Microphone' @{ '440' = New-ToneExpectation -6.0206 }),
      (New-TrackExpectation 'BuffrX Desktop' @{}),
      (New-TrackExpectation 'BuffrX Track 4' @{}),
      (New-TrackExpectation 'BuffrX Track 5' @{})
    )
    if (-not $clip2) { Emit-Unmeasured 'A8' 'profile-v13-sonar' $expSonar 'FAIL' ($why2 + '; no clip saved').Trim('; ') }
    else { Measure-Output 'A8' 'profile-v13-sonar' $clip2 $expSonar $script:Refs $dataBase2 0 0 $why2 | Out-Null }
  } catch {
    Add-ResultLine 'A8' 'error' 1 '' 'FAIL' $null @{} $_.Exception.Message
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($deviceFixture) { Stop-FixtureProcess $deviceFixture }
  }
}

function Invoke-A9 {
  $caseDir = Join-Path $script:OutDir 'cases\A9'
  $dataBase = Join-Path $script:OutDir 'data\A9'
  $clips = Join-Path $dataBase 'clips'
  $shots = Join-Path $dataBase 'screenshots'
  New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
  $eng = $null
  $deviceFixture = $null
  try {
    $config = New-ModeConfig 'default' $clips $shots @{ buffer_seconds = 65; quick_clip_seconds = 20 }
    $deviceFixture = Start-FixtureProcess $script:Matrix880Exe 'tone' 880 'CABLE'
    $envs = @{
      BUFFRX_TEST_MIC_FILE = $script:MicWav
      BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
      BUFFRX_TEST_SPARE_PID = [string]$deviceFixture.Id
    }
    $eng = Start-PrivateEngine 'A9' $dataBase $config $envs
    Start-BufferReady $eng
    $held = Wait-Until {
      $st = (Ask-Engine $eng.Pipe 'status.get' @{} 5000).data
      if (-not [bool]$st.buffering -or -not [bool]$st.capture_ready) { return $false }
      return ([double]$st.stats.ring.held_seconds -ge 60.5)
    } 100 1000
    if (-not $held) { throw 'ring did not hold 60 s of footage' }
    $before = @(Get-Mp4FullPaths $clips)
    $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 60 } 30000
    if (-not [bool]$save.ok) { throw ('60 s buffer.save failed: ' + [string]$save.error) }
    $clip = Wait-NewClip $clips $before 150
    if (-not $clip) { throw '60 s replay save wrote no clip' }
    $baseline = Get-ModeExpectations 'default'
    Measure-Output 'A9' 'replay' $clip $baseline $script:Refs $dataBase | Out-Null

    $info = Get-MediaInfoJson $clip $dataBase
    $fps = 30.0
    if ($info -and $info.fps -and [double]$info.fps -gt 0.0) { $fps = [double]$info.fps }
    $vStart = Get-StreamStartPts $clip '0:v:0' 'video'
    $aStart = Get-StreamStartPts $clip '0:a:0' 'audio'
    $vEnd = Get-StreamEndSeconds $clip '0:v:0'
    $aEnd = Get-StreamEndSeconds $clip '0:a:0'
    $syncOk = $false
    $syncWhy = ''
    if ($null -eq $vStart -or $null -eq $aStart -or $null -eq $vEnd -or $null -eq $aEnd) {
      $syncWhy = 'could not read stream start/end times'
    } else {
      $vDur = $vEnd - $vStart
      $aDur = $aEnd - $aStart
      $startOffset = [Math]::Abs($aStart - $vStart)
      $endOffset = [Math]::Abs(($aStart + $aDur) - ($vStart + $vDur))
      $frame = 1.0 / $fps
      $syncOk = ($startOffset -lt $frame) -and ($endOffset -lt $frame)
      $syncWhy = ('start_offset=' + $startOffset.ToString('0.0000') + 's end_offset=' + $endOffset.ToString('0.0000') + 's frame=' + $frame.ToString('0.0000') + 's fps=' + $fps.ToString('0.0') + ' video_dur=' + $vDur.ToString('0.000') + 's audio_dur=' + $aDur.ToString('0.000') + 's')
    }
    Add-ResultLine 'A9' 'sync' 1 'av-offset' $(if ($syncOk) { 'PASS' } else { 'FAIL' }) $null @{} $syncWhy
  } catch {
    Add-ResultLine 'A9' 'sync' 1 'av-offset' 'FAIL' $null @{} $_.Exception.Message
  } finally {
    if ($eng) { Stop-EngineProcess $eng }
    if ($deviceFixture) { Stop-FixtureProcess $deviceFixture }
  }
}

function Invoke-A13 {
  $caseDir = Join-Path $script:OutDir 'cases\A13'
  $micId = $script:CableInputId
  if (-not $micId) { $micId = 'default' }
  $exp = @(
    (New-TrackExpectation 'BuffrX Mix' @{ '440' = New-ToneExpectation -6.0206; '880' = New-ToneExpectation -6.0206 }),
    (New-TrackExpectation 'BuffrX Microphone' @{ '440' = New-ToneExpectation -6.0206 }),
    (New-TrackExpectation 'BuffrX Desktop' @{ '880' = New-ToneExpectation -6.0206 }),
    (New-TrackExpectation 'BuffrX Track 4' @{}),
    (New-TrackExpectation 'BuffrX Track 5' @{})
  )
  $variantsJson = [ordered]@{}
  foreach ($variant in @(
      @{ Name = 'v13-vb-cable'; Device = $script:CableOutputId; ExpectDesktopOn = $false },
      @{ Name = 'v13-default'; Device = 'default'; ExpectDesktopOn = $true }
    )) {
    $eng = $null
    $deviceFixture = $null
    $dataBase = Join-Path $script:OutDir ('data\A13-' + $variant.Name)
    $clips = Join-Path $dataBase 'clips'
    $shots = Join-Path $dataBase 'screenshots'
    New-Item -ItemType Directory -Force -Path $caseDir, $dataBase, $clips, $shots, (Join-Path $clips 'Screenshots') | Out-Null
    try {
      $old = New-BaseConfig $clips $shots
      $old.config_version = 13
      $old.audio_capture_mode = 'desktop'
      $old.audio_capture_legacy_mode = ''
      $old.desktop_enabled = $true
      $old.desktop_volume = 0.5
      $old.desktop_muted = $false
      $old.desktop_device = $variant.Device
      $old.mic_enabled = $true
      $old.mic_volume = 0.5
      $old.mic_gain_db = 0
      $old.mic_muted = $false
      $old.mic_device = $micId
      $old.mic_noise_suppress = $false
      $old.mic_noise_gate = $false
      $old.separate_tracks = $true
      $old.audio_tracks = 3
      $old.audio_bitrate_kbps = 192
      $old.audio_apps = @()
      $old.audio_apps_chosen = $false
      $old.launch_on_startup = $false
      $old.notifications = $false
      $old.notification_sound = $false
      $old.notify_sound_while_recording = $false
      $old.auto_game_capture = $false
      foreach ($key in @('mixer_enabled', 'audio_sources', 'audio_app_prefs', 'audio_other_volume', 'audio_other_muted')) { $old.Remove($key) }
      $deviceFixture = Start-FixtureProcess $script:Matrix880Exe 'tone' 880 'CABLE'
      $envs = @{
        BUFFRX_TEST_MIC_FILE = $script:MicWav
        BUFFRX_TEST_AUTO_ONLY = $script:FixturePrefix
        BUFFRX_TEST_SPARE_PID = [string]$deviceFixture.Id
      }
      $eng = Start-PrivateEngine ('A13-' + $variant.Name) $dataBase $old $envs
      $cfg = (Ask-Engine $eng.Pipe 'config.get' @{} 15000).data
      $sources = @($cfg.audio_sources)
      $desktopSrc = @($sources | Where-Object { [string]$_.kind -eq 'desktop' }) | Select-Object -First 1
      $outputSrc = @($sources | Where-Object { [string]$_.kind -eq 'output' }) | Select-Object -First 1
      $migrationOk = ($cfg.config_version -eq 15) -and [bool]$cfg.mixer_enabled -and ($null -ne $desktopSrc)
      if ($variant.ExpectDesktopOn) {
        $migrationOk = $migrationOk -and [bool]$desktopSrc.enabled -and ($null -eq $outputSrc)
      } else {
        $migrationOk = $migrationOk -and (-not [bool]$desktopSrc.enabled) -and ($null -ne $outputSrc) -and
                       [bool]$outputSrc.enabled -and ([string]$outputSrc.device_id -eq $script:CableOutputId)
      }
      $why = ''
      if (-not $migrationOk) { $why = ('unexpected migrated shape for ' + $variant.Name) }
      Start-BufferReady $eng
      Start-Sleep -Milliseconds 3500
      $before = @(Get-Mp4FullPaths $clips)
      $save = Ask-Engine $eng.Pipe 'buffer.save' @{ seconds = 4 } 30000
      if (-not [bool]$save.ok) { throw ('buffer.save failed: ' + [string]$save.error) }
      $clip = Wait-NewClip $clips $before 90
      if (-not $clip) {
        Emit-Unmeasured 'A13' $variant.Name $exp 'FAIL' ('no clip saved; ' + $why).Trim('; ')
        continue
      }
      $measured = @(Measure-Output 'A13' $variant.Name $clip $exp $script:Refs $dataBase 0 0 $why)
      $tracksJson = @()
      foreach ($row in $measured) {
        $m = $row.Measure
        $toneObj = [ordered]@{}
        foreach ($freq in @('440', '660', '880')) {
          $t = $m.Tones[$freq]
          $left = Get-ChannelStat $t 1
          $right = Get-ChannelStat $t 2
          $toneObj[$freq] = [ordered]@{
            db = [Math]::Round([double]$t.Rms, 2)
            left_db = [Math]::Round([double]$left.Rms, 2)
            right_db = [Math]::Round([double]$right.Rms, 2)
          }
        }
        $tracksJson += [ordered]@{
          index = $row.Index
          name = $row.Title
          rms_db = [Math]::Round([double]$m.Overall.Rms, 2)
          peak_db = [Math]::Round([double]$m.Overall.Peak, 2)
          tones = $toneObj
        }
      }
      $variantsJson[$variant.Name] = [ordered]@{ track_count = $tracksJson.Count; tracks = $tracksJson }
    } catch {
      Add-ResultLine 'A13' $variant.Name 1 'error' 'FAIL' $null @{} $_.Exception.Message
    } finally {
      if ($eng) { Stop-EngineProcess $eng }
      if ($deviceFixture) { Stop-FixtureProcess $deviceFixture }
    }
  }
  $doc = [ordered]@{
    case = 'A13'
    mode = 'v13-migrated'
    expected_tone_dbfs = [Math]::Round($script:ExpectedToneDb, 2)
    variants = $variantsJson
  }
  [IO.File]::WriteAllText((Join-Path $script:OutDir 'default-replay.json'), ($doc | ConvertTo-Json -Depth 12), $script:Utf8)
}
# ---- main -------------------------------------------------------------------------------------------------
$allIds = @('A1', 'A2', 'A2b', 'A2c', 'A2d', 'A3', 'A4', 'A6', 'A8', 'A9', 'A13')
$selected = @()
if (-not $Cases -or $Cases.Count -eq 0) { $selected = $allIds }
else {
  foreach ($raw in $Cases) {
    foreach ($part in ([string]$raw -split ',')) {
      $id = $part.Trim().ToUpperInvariant()
      if (-not $id) { continue }
      if ($id -eq 'ALL') { $selected = $allIds; break }
      if ($allIds -notcontains $id) { Fail-Startup ('unknown case id: ' + $id) }
      if ($selected -notcontains $id) { $selected += $id }
    }
  }
}
if ($selected.Count -eq 0) { $selected = $allIds }

$script:MicWav = Join-Path $script:OutDir 'mic-440.wav'
$script:LeftMicWav = Join-Path $script:OutDir 'mic-440-left.wav'
$script:Refs = @{}
$script:LeftRefs = @{}

try {
  New-SineWav $script:MicWav 440 80 $false
  New-SineWav $script:LeftMicWav 440 25 $true

  $script:PresentLoop = Start-Process -FilePath $loopExePath -ArgumentList @('--seconds', '7200', '--motion', '1', '--width', '640', '--height', '360') -PassThru
  $loopDeadline = [DateTime]::UtcNow.AddSeconds(15)
  while ([DateTime]::UtcNow -lt $loopDeadline) {
    try { $script:PresentLoop.Refresh() } catch { }
    if ($script:PresentLoop.HasExited) { throw 'buffrx-present-loop.exe exited while starting' }
    if ($script:PresentLoop.MainWindowHandle -ne [IntPtr]::Zero) { break }
    Start-Sleep -Milliseconds 200
  }

  # Discover VB-CABLE through the engine's own device list (no audio source is created for this probe).
  $discRoot = Join-Path $script:OutDir 'data\discover'
  $discClips = Join-Path $discRoot 'clips'
  $discShots = Join-Path $discRoot 'screenshots'
  New-Item -ItemType Directory -Force -Path $discRoot, $discClips, $discShots, (Join-Path $discClips 'Screenshots') | Out-Null
  $discCfg = New-BaseConfig $discClips $discShots
  $disc = Start-PrivateEngine 'discover' $discRoot $discCfg @{}
  $devReply = Ask-Engine $disc.Pipe 'devices.list' @{ refresh = $true } 30000
  Stop-EngineProcess $disc
  $disc = $null
  if ([bool]$devReply.ok -and $devReply.data) {
    $outMatch = @($devReply.data.outputs | Where-Object { [string]$_.name -match '(?i)CABLE' }) | Select-Object -First 1
    $inMatch = @($devReply.data.inputs | Where-Object { [string]$_.name -match '(?i)CABLE' }) | Select-Object -First 1
    if ($outMatch) { $script:CableOutputId = [string]$outMatch.id }
    if ($inMatch) { $script:CableInputId = [string]$inMatch.id }
  }
  if (-not $script:CableOutputId) {
    foreach ($id in $selected) {
      Add-ResultLine $id 'setup' 1 'VB-CABLE' 'NOTRUN' $null @{} 'VB-CABLE output (friendly name containing CABLE) was not found; no audio device was captured'
    }
    exit 0
  }

  foreach ($id in $selected) {
    try {
      if ($id -eq 'A1') { Invoke-A1 }
      elseif ($id -eq 'A2') { Invoke-A2 }
      elseif ($id -eq 'A2b') { Invoke-A2b }
      elseif ($id -eq 'A2c') { Invoke-A2c }
      elseif ($id -eq 'A2d') { Invoke-A2d }
      elseif ($id -eq 'A3') { Invoke-A3 }
      elseif ($id -eq 'A4') { Invoke-A4 }
      elseif ($id -eq 'A6') { Invoke-A6 }
      elseif ($id -eq 'A8') { Invoke-A8 }
      elseif ($id -eq 'A9') { Invoke-A9 }
      elseif ($id -eq 'A13') { Invoke-A13 }
    } catch {
      Add-ResultLine $id 'case' 1 '' 'FAIL' $null @{} $_.Exception.Message
    }
  }
} catch {
  $msg = $_.Exception.Message
  foreach ($id in $selected) { Add-ResultLine $id 'setup' 1 'audio-matrix' 'FAIL' $null @{} $msg }
} finally {
  foreach ($eng in @($script:EngineProcesses)) { Stop-EngineProcess $eng }
  foreach ($fx in @($script:FixtureProcesses)) { Stop-FixtureProcess $fx }
  if ($script:PresentLoop) {
    try { if (-not $script:PresentLoop.HasExited) { Stop-Process -Id $script:PresentLoop.Id -Force -ErrorAction SilentlyContinue; $script:PresentLoop.WaitForExit(3000) | Out-Null } } catch { }
  }
}

if ($script:Failures -gt 0) { exit 1 }
exit 0
