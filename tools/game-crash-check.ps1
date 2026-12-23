# Was a game's crash BuffrX's doing? Reads Windows' own crash records for a game and says which module faulted, which is the
# one fact that tells the three suspects apart. Changes nothing, sends nothing; run it on the PC where the game crashed.
#   powershell -File tools\game-crash-check.ps1 -Exe ArkAscended.exe
#   powershell -File tools\game-crash-check.ps1 -Exe ArkAscended.exe -Days 14
#
# The faulting module is the answer:
#   graphics-hook*.dll          BuffrX's game-capture hook, injected into the game: switch that game to window capture
#   amd*/atidx*/nv*/igd* driver  the graphics driver (often a device reset): GPU load or a driver fault, not the hook
#   d3d12 / dxgi / KERNELBASE    the game lost its graphics device: look for a Display "stopped responding" event below
#   the game's own .exe / .dll   the game itself: not us, unless the hook line below says it was injected a moment before
param(
  [Parameter(Mandatory)][string]$Exe,
  [int]$Days = 7,
  [string]$EnginePath = ''
)

$since = (Get-Date).AddDays(-$Days)
$exeName = [IO.Path]::GetFileName($Exe).ToLowerInvariant()
$logDir = Join-Path $env:LOCALAPPDATA 'BuffrX\logs'

Write-Output "== crashes of $exeName in the last $Days days (Windows Application log) =="
# Event 1000's fields are read by position, not by their English labels: Properties[0] the program, [3] the faulting
# module, [6] the exception code. A Windows in another language words the message differently but orders these the same.
$crashes = @(Get-WinEvent -FilterHashtable @{ LogName = 'Application'; Id = 1000; StartTime = $since } -ErrorAction SilentlyContinue |
  Where-Object { $_.Properties.Count -ge 7 -and ([string]$_.Properties[0].Value).ToLowerInvariant() -eq $exeName })
if (-not $crashes) { Write-Output 'none recorded (the game may have exited without Windows noticing, or it is older than that)' }
foreach ($event in $crashes) {
  $module = ([string]$event.Properties[3].Value).ToLowerInvariant()
  $code = [string]$event.Properties[6].Value
  $verdict = switch -Regex ($module) {
    'graphics-hook'                       { 'BuffrX hook: the crash is inside the injected hook' ; break }
    '^(amd|atidx|atiu|aticfx|nv|igd|ig9)'  { 'graphics driver' ; break }
    '^(d3d1[12]|dxgi|dxcore|kernelbase)'   { 'graphics device lost / API error: see the Display events below' ; break }
    default                               { if ($module -eq $exeName) { 'the game itself' } else { 'another module: read its name' } }
  }
  '{0}  module {1}  code {2}  ->  {3}' -f $event.TimeCreated.ToString('yyyy-MM-dd HH:mm:ss'), $module, $code, $verdict
}

Write-Output "`n== graphics driver resets in the same days (Windows System log, Display) =="
$resets = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Display'; StartTime = $since } -ErrorAction SilentlyContinue)
if (-not $resets) { Write-Output 'none' }
$resets | ForEach-Object { '{0}  {1}' -f $_.TimeCreated.ToString('yyyy-MM-dd HH:mm:ss'), ($_.Message -split "`r?`n")[0] }

Write-Output "`n== what BuffrX did with this game (engine.log) =="
$log = Join-Path $logDir 'engine.log'
if (Test-Path -LiteralPath $log) {
  $stem = [IO.Path]::GetFileNameWithoutExtension($exeName)
  Select-String -LiteralPath $log -Pattern ([regex]::Escape($stem)), 'game capture produced no frame', 'hook', 'libobs: .*(device|removed|reset|hung)' |
    Select-Object -Last 20 | ForEach-Object { $_.Line }
  Write-Output '-- engine runs that did not end cleanly (an engine crash in the graphics driver also leaves driver_crash.json in the BuffrX data folder) --'
  Select-String -LiteralPath $log -Pattern 'did not exit cleanly' | Select-Object -Last 3 | ForEach-Object { $_.Line }
} else { Write-Output "no engine.log at $log" }
$hookMemory = Join-Path $env:LOCALAPPDATA 'BuffrX\hook_memory.json'
if (Test-Path -LiteralPath $hookMemory) {
  Write-Output "`n== games whose hook delivered nothing (hook_memory.json) =="
  (Get-Content -LiteralPath $hookMemory -Raw | ConvertFrom-Json).games | Format-Table exe, failures -AutoSize | Out-String
}
Write-Output "`n== hook files, signature and Vulkan state (--hook-report, isolated) =="
# The report utility returns before the engine's log is opened, but it still reads DATA_ROOT for redaction. Use a
# private, throwaway root and pipe so no default/owner path is touched, without needing a local ignored wrapper.
if (-not $EnginePath) {
  $engine = Join-Path $PSScriptRoot '..\runtime\bin\64bit\buffrx-engine.exe'
  if (Test-Path -LiteralPath $engine) { $EnginePath = (Resolve-Path -LiteralPath $engine).Path }
}
if ($EnginePath -and (Test-Path -LiteralPath $EnginePath)) {
  $privateRoot = Join-Path ([IO.Path]::GetTempPath()) ('buffrx-hook-report-' + [guid]::NewGuid().ToString('N'))
  New-Item -ItemType Directory -Force -Path $privateRoot | Out-Null
  $savedData = $env:BUFFRX_DATA_ROOT
  $savedPipe = $env:BUFFRX_PIPE
  try {
    $env:BUFFRX_DATA_ROOT = $privateRoot
    $env:BUFFRX_PIPE = 'buffrx-report-' + [guid]::NewGuid().ToString('N')
    & $EnginePath --hook-report $Exe
  } catch {
    Write-Output "hook report unavailable: $($_.Exception.Message)"
  } finally {
    $env:BUFFRX_DATA_ROOT = $savedData
    $env:BUFFRX_PIPE = $savedPipe
    Remove-Item -LiteralPath $privateRoot -Recurse -Force -ErrorAction SilentlyContinue
  }
} else {
  Write-Output 'buffrx-engine.exe not found next to this tool; pass -EnginePath to include the hook report'
}

Write-Output "`nA crash whose faulting module is the game's own, with no hook line above, is not BuffrX's hook."
Write-Output 'Before you send this output on: the engine.log lines above can hold folder paths with a user name in them.'
