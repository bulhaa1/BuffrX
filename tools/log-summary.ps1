# One screen about an engine.log: which runs it holds and how each ended, how many lines per level, the lines that repeat
# most, and the worst stalls and slow commands. Reads the log and the .1 file beside it; changes nothing.
#   powershell -File tools\log-summary.ps1
#   powershell -File tools\log-summary.ps1 -Area timeline      (engine, timeline, media, share or ui)
#   powershell -File tools\log-summary.ps1 -Since "2026-11-15 18:00" -Top 10
param(
  [ValidateSet('engine', 'timeline', 'media', 'share', 'ui')][string]$Area = 'engine',   # which log file
  [string]$Path = (Join-Path $env:LOCALAPPDATA "BuffrX\logs\$Area.log"),
  [string]$Since = '',   # a prefix of a log time: "2026-11-15" or "2026-11-15 18:00"
  [int]$Top = 12
)

$files = @("$Path.1", $Path) | Where-Object { Test-Path $_ }
if (-not $files) { Write-Output "No log at $Path"; exit 1 }
$lines = foreach ($file in $files) { Get-Content -LiteralPath $file -Encoding UTF8 }

# A line is "[time run] [level] text"; anything else (a libobs settings block, an old exception line) belongs to the line before.
$entries = New-Object System.Collections.Generic.List[object]
foreach ($line in $lines) {
  if ($line -match '^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d(?:\.\d+)?)(?: (r[0-9a-f]+))?\] (?:\[(debug|info|note|warn|error)\] )?(.*)$') {
    if ($Since -and $Matches[1].Substring(0, [Math]::Min($Since.Length, $Matches[1].Length)) -lt $Since) { continue }
    $entries.Add([pscustomobject]@{ Time = $Matches[1]; Run = $Matches[2]; Level = $Matches[3]; Text = $Matches[4] })
  }
}
if ($entries.Count -eq 0) { Write-Output 'No lines in that range.'; exit 0 }

Write-Output "== $($entries.Count) lines, $($entries[0].Time) to $($entries[-1].Time) =="
$logDir = Split-Path $Path
$others = Get-ChildItem -LiteralPath $logDir -Filter '*.log' -ErrorAction SilentlyContinue | ForEach-Object { "{0} {1} KB" -f $_.Name, [int]($_.Length / 1024) }
if ($others) { Write-Output ("log files here: " + ($others -join ', ')) }

Write-Output "`n== runs =="
$entries | Where-Object { $_.Text -like '`[run`] BuffrX*started*' } | ForEach-Object { "{0}  {1}  {2}" -f $_.Time, $_.Run, ($_.Text -replace '^\[run\] ', '') }
$clean = ($entries | Where-Object { $_.Text -like '`[run`] clean exit*' }).Count
$unclean = ($entries | Where-Object { $_.Text -like '*did not exit cleanly*' }).Count
Write-Output "clean exits: $clean, starts after an unclean end: $unclean"
$entries | Where-Object { $_.Text -like '*did not exit cleanly*' } | Select-Object -First 5 | ForEach-Object { "{0}  {1}" -f $_.Time, $_.Text }

Write-Output "`n== lines per level =="
$entries | Group-Object Level | Sort-Object Name | ForEach-Object { "{0,-6} {1}" -f $(if ($_.Name) { $_.Name } else { 'none' }), $_.Count }

Write-Output "`n== lines that repeat most (numbers ignored) =="
$entries | Group-Object { ($_.Text -replace '\d+', 'N') } | Sort-Object Count -Descending | Select-Object -First $Top |
  ForEach-Object { "{0,6}  {1}" -f $_.Count, ($_.Name.Substring(0, [Math]::Min(110, $_.Name.Length))) }

Write-Output "`n== worst stalls =="
$stalls = foreach ($entry in $entries) {
  if ($entry.Text -match 'stalled for (\d+) ms|held (\d+) ms in one pass') {
    $ms = if ($Matches[1]) { [int]$Matches[1] } else { [int]$Matches[2] }
    [pscustomobject]@{ Ms = $ms; Time = $entry.Time; Text = $entry.Text }
  }
}
$stalls | Sort-Object Ms -Descending | Select-Object -First $Top | ForEach-Object { "{0,6} ms  {1}  {2}" -f $_.Ms, $_.Time, $_.Text.Substring(0, [Math]::Min(100, $_.Text.Length)) }

Write-Output "`n== slow commands =="
$entries | Where-Object { $_.Text -like 'slow command*' } | Select-Object -Last $Top | ForEach-Object { "{0}  {1}" -f $_.Time, $_.Text }

Write-Output "`n== saves =="
$entries | Where-Object { $_.Text -like '`[save`]*' } | Select-Object -Last $Top | ForEach-Object { "{0}  {1}" -f $_.Time, $_.Text.Substring(0, [Math]::Min(170, $_.Text.Length)) }
