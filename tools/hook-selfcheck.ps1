# Read-only release gate for the game-hook work. One private --hook-report, parsed and checked without touching an
# owner data root, then the OBS pin-bump checklist printed from local sources. No network, no writes outside a
# throwaway temp folder, no change to ProgramData or the Vulkan registry.
#   powershell -File tools\hook-selfcheck.ps1
#   powershell -File tools\hook-selfcheck.ps1 -EnginePath '<path>\buffrx-engine.exe'
#   powershell -File tools\hook-selfcheck.ps1 -TimeoutSeconds 45
param([string]$EnginePath = '', [ValidateRange(1, 3600)][int]$TimeoutSeconds = 45)

$failures = 0
function Say([string]$text, [bool]$ok) {
  $script:failures += [int](-not $ok)
  '{0} {1}' -f $(if ($ok) { 'ok  ' } else { 'FAIL' }), $text
}

if (-not $EnginePath) {
  $candidate = Join-Path $PSScriptRoot '..\runtime\bin\64bit\buffrx-engine.exe'
  if (Test-Path -LiteralPath $candidate) { $EnginePath = (Resolve-Path -LiteralPath $candidate).Path }
}
if (-not $EnginePath -or -not (Test-Path -LiteralPath $EnginePath)) {
  Say 'buffrx-engine.exe not found; pass -EnginePath' $false
  exit 1
}

# Fresh throwaway data root and pipe: never the owner's data root.
$privateRoot = Join-Path ([IO.Path]::GetTempPath()) ('buffrx-hook-selfcheck-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $privateRoot | Out-Null
$stdoutPath = Join-Path $privateRoot 'hook-report.out'
$stderrPath = Join-Path $privateRoot 'hook-report.err'
$savedData = $env:BUFFRX_DATA_ROOT
$savedPipe = $env:BUFFRX_PIPE
$text = ''
$timedOut = $false
try {
  $env:BUFFRX_DATA_ROOT = $privateRoot
  $env:BUFFRX_PIPE = 'buffrx-selfcheck-' + [guid]::NewGuid().ToString('N')
  $process = Start-Process -FilePath $EnginePath -ArgumentList '--hook-report' -PassThru -NoNewWindow `
    -RedirectStandardOutput $stdoutPath -RedirectStandardError $stderrPath
  try { $process.PriorityClass = 'Idle' } catch { }
  if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
    $timedOut = $true
    Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
  } else {
    $stdoutText = Get-Content -LiteralPath $stdoutPath -Raw
    $stderrText = Get-Content -LiteralPath $stderrPath -Raw
    $text = (($stdoutText, $stderrText) | Where-Object { $_ }) -join "`n"
  }
} catch {
  Say "hook report failed: $($_.Exception.Message)" $false
} finally {
  $env:BUFFRX_DATA_ROOT = $savedData
  $env:BUFFRX_PIPE = $savedPipe
  Remove-Item -LiteralPath $privateRoot -Recurse -Force -ErrorAction SilentlyContinue
}

if ($timedOut) {
  Say "hook report timed out after $TimeoutSeconds s" $false
} elseif (-not $text) {
  Say 'hook report produced no output' $false
}
$report = $null
if ($text -and -not $timedOut) {
  try { $report = $text | ConvertFrom-Json } catch { Say 'hook report is not JSON' $false }
  Say 'hook report parsed as JSON' ($null -ne $report)
}
if ($report) {
  Say 'report_version is 1' ([int]$report.report_version -eq 1)
  $roles = @{}
  foreach ($file in $report.files) { $roles[[string]$file.role] = $file }
  foreach ($required in @('shared64', 'staged64', 'module64', 'helper64', 'offsets64', 'vulkan64')) {
    Say "inventory has $required" ($roles.ContainsKey($required))
  }
  foreach ($file in $report.files) {
    if ([bool]$file.manifest) {
      Say "$($file.role): manifest signature is n/a and parsing is separate" (
        ([string]$file.signature -eq 'n/a') -and ($null -ne $file.parsed))
    } elseif ([bool]$file.present) {
      Say "$($file.role): signed PE reports a signature verdict" (
        ([string]$file.signature -eq 'valid') -or ([string]$file.signature -eq 'invalid'))
    }
  }
  $profile = $env:USERPROFILE
  $machine = $env:COMPUTERNAME
  $leaksProfile = $profile -and $text.ToLowerInvariant().Contains($profile.ToLowerInvariant())
  $leaksMachine = $machine -and $text.ToLowerInvariant().Contains($machine.ToLowerInvariant())
  Say 'report redacts the profile folder and the machine name' (-not $leaksProfile -and -not $leaksMachine)
  Say 'report is diagnostic only (no network fields)' (-not ($text -match '"(url|endpoint|telemetry)"'))
}

Write-Output "`n== OBS pin bump checklist (local files, no network) =="
Write-Output '1. Read tools/prepare-runtime.ps1: OBS version, asset hash and the $modules list. Stage the hook files to core\win-capture\data as well as data\obs-plugins\win-capture.'
Write-Output '2. Read work/obs/allsrc/obs-studio-<pinned>/plugins/win-capture/game-capture-file-init.c: update_hook_file (full-version copy, major refusal), get_hook_path (ProgramData vs obs_module_file) and init_vulkan_registry (REG_DWORD 0).'
Write-Output '3. Re-verify the signed certificate and publisher OBS Project, LLC with --hook-report; do not add a trust certificate.'
Write-Output '4. Re-read OBS anti-cheat compatibility and run the docs/hook-matrix.md subset: borderless, exclusive, windowed, Vulkan, anti-cheat refusal, elevated game. Rows move only after a real run.'
Write-Output '5. Rebuild with -NoStage, run build\buffrx-tests.exe with a private BUFFRX_DATA_ROOT, and confirm tools\game-crash-check.ps1 includes the isolated --hook-report section.'

Write-Output "`n$($failures) gate failure(s)."
exit ([int]($failures -gt 0))
