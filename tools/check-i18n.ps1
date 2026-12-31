# Translation coverage check for BuffrX.
#
#   powershell -File tools/check-i18n.ps1
#
# Reports duplicate dictionary keys, tr()/trf() or t()/tf() keys with no dictionary entry, and
# placeholder sets that differ between an English key and its translation. A development check, not a
# build gate: the native helpers translate their own arguments, so a string is only checked here when
# the code looks it up explicitly.

param(
  [string]$Root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
)

$ErrorActionPreference = 'Stop'
Set-Location $Root

function Strip-Comments([string]$text) {
  # Line comments and block comments outside nothing fancy: enough for this code base, and it keeps a
  # commented-out example from being reported as a real key.
  $text = [regex]::Replace($text, '(?s)/\*.*?\*/', '')
  return [regex]::Replace($text, '(?m)^\s*//.*$', '')
}

function Decode-Cpp([string]$text) {
  $bytes = New-Object System.Collections.Generic.List[byte]
  $i = 0
  while ($i -lt $text.Length) {
    $c = $text[$i]
    if ($c -eq '\' -and $i + 1 -lt $text.Length) {
      $next = $text[$i + 1]
      if ($next -eq 'n') { $bytes.Add(10); $i += 2; continue }
      if ($next -eq 't') { $bytes.Add(9); $i += 2; continue }
      if ($next -eq 'r') { $bytes.Add(13); $i += 2; continue }
      if ($next -eq '"') { $bytes.Add(34); $i += 2; continue }
      if ($next -eq '\') { $bytes.Add(92); $i += 2; continue }
      if ($next -eq 'x' -and $i + 3 -lt $text.Length) {
        $hex = $text.Substring($i + 2, 2)
        try { $bytes.Add([Convert]::ToByte($hex, 16)); $i += 4; continue } catch { }
      }
      $bytes.Add(92)
      $i++
      continue
    }
    foreach ($b in [Text.Encoding]::UTF8.GetBytes([string]$c)) { $bytes.Add($b) }
    $i++
  }
  return [Text.Encoding]::UTF8.GetString($bytes.ToArray())
}

function Decode-CppLiterals([string]$group) {
  $out = ''
  foreach ($m in [regex]::Matches($group, '"((?:[^"\\]|\\.)*)"')) { $out += Decode-Cpp $m.Groups[1].Value }
  return $out
}

function Decode-Js([string]$text) {
  return $text.Replace('\\', '\').Replace('\"', '"').Replace("\'", "'").Replace('\n', "`n").Replace('\r', "`r").Replace('\t', "`t")
}

function Placeholders([string]$text) {
  $set = @()
  foreach ($m in [regex]::Matches($text, '\{([a-zA-Z0-9_]+)\}')) { $set += $m.Groups[1].Value }
  return ($set | Sort-Object -Unique) -join ','
}

$dictionary = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
$conflicts = New-Object System.Collections.Generic.List[string]
$dictFiles = @('src/shared/i18n_zh.h') + @(Get-ChildItem 'src/shared' -Filter 'i18n_zh*.inc' | ForEach-Object { "src/shared/$($_.Name)" })
foreach ($file in $dictFiles) {
  $text = Strip-Comments ([IO.File]::ReadAllText((Join-Path $Root $file), [Text.Encoding]::UTF8))
  foreach ($m in [regex]::Matches($text, '\{"((?:[^"\\]|\\.)*)",\s*"((?:[^"\\]|\\.)*)"\}')) {
    $key = Decode-Cpp $m.Groups[1].Value
    $value = Decode-Cpp $m.Groups[2].Value
    if ($dictionary.ContainsKey($key)) {
      if ($dictionary[$key] -ne $value) { $conflicts.Add("$key -> '$($dictionary[$key])' / '$value'") }
    } else {
      $dictionary[$key] = $value
    }
  }
}

$missing = New-Object System.Collections.Generic.List[string]
$checked = 0
$cppFiles = Get-ChildItem 'src' -Recurse -Include '*.cpp', '*.h', '*.hpp'
foreach ($file in $cppFiles) {
  $text = Strip-Comments ([IO.File]::ReadAllText($file.FullName, [Text.Encoding]::UTF8))
  foreach ($m in [regex]::Matches($text, '\btrf?\s*\(\s*("(?:[^"\\]|\\.)*"(?:\s*"(?:[^"\\]|\\.)*")*)')) {
    $key = Decode-CppLiterals $m.Groups[1].Value
    $checked++
    if (-not $dictionary.ContainsKey($key)) { $missing.Add("$($file.FullName.Replace("$Root\", '')): $key") }
  }
}

$jsChecked = 0
$htmlChecked = 0
$jsDictionary = [System.Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal)
$jsConflicts = New-Object System.Collections.Generic.List[string]
$jsDictFiles = @('ui/src/lib/i18n.zh.ts', 'ui/src/lib/i18n.zh.timeline.ts', 'ui/src/lib/i18n.zh.editor.ts')
foreach ($file in $jsDictFiles) {
  $path = Join-Path $Root $file
  if (-not (Test-Path $path)) { continue }
  $text = Strip-Comments ([IO.File]::ReadAllText($path, [Text.Encoding]::UTF8))
  $entryPattern = '(?:"(?<key>(?:\\.|[^"\\])*)"|''(?<key>(?:\\.|[^''\\])*)'')\s*:\s*(?:"(?<value>(?:\\.|[^"\\])*)"|''(?<value>(?:\\.|[^''\\])*)'')'
  foreach ($m in [regex]::Matches($text, $entryPattern)) {
    $key = Decode-Js $m.Groups['key'].Value
    $value = Decode-Js $m.Groups['value'].Value
    if ($jsDictionary.ContainsKey($key)) {
      if ($jsDictionary[$key] -ne $value) { $jsConflicts.Add("$key -> '$($jsDictionary[$key])' / '$value'") }
    } else {
      $jsDictionary[$key] = $value
    }
  }
}
$jsFiles = Get-ChildItem 'ui/src' -Recurse -Include '*.ts', '*.tsx' | Where-Object { $_.Name -notmatch '\.test\.|i18n' }
foreach ($file in $jsFiles) {
  $text = Strip-Comments ([IO.File]::ReadAllText($file.FullName, [Text.Encoding]::UTF8))
  $callPattern = '\b(t|tf)\(\s*(?:"((?:\\.|[^"\\])*)"|''((?:\\.|[^''\\])*)'')'
  foreach ($m in [regex]::Matches($text, $callPattern)) {
    $key = if ($m.Groups[2].Success) { Decode-Js $m.Groups[2].Value } else { Decode-Js $m.Groups[3].Value }
    $jsChecked++
    if (-not $jsDictionary.ContainsKey($key)) { $missing.Add("$($file.FullName.Replace("$Root\", '')): $key") }
  }
}
$timelinePath = Join-Path $Root 'ui/timeline.html'
$timelineText = Strip-Comments ([IO.File]::ReadAllText($timelinePath, [Text.Encoding]::UTF8))
$htmlPattern = '\bdata-i18n(?:-title|-aria-label)?\s*=\s*(?:"([^"]+)"|''([^'']+)'')'
foreach ($m in [regex]::Matches($timelineText, $htmlPattern)) {
  $key = if ($m.Groups[1].Success) { Decode-Js $m.Groups[1].Value } else { Decode-Js $m.Groups[2].Value }
  $htmlChecked++
  if (-not $jsDictionary.ContainsKey($key)) { $missing.Add("ui/timeline.html: $key") }
}

$mismatch = New-Object System.Collections.Generic.List[string]
foreach ($key in $dictionary.Keys) {
  $a = Placeholders $key
  $b = Placeholders $dictionary[$key]
  if ($a -ne $b) { $mismatch.Add("$key ($a) / $($dictionary[$key]) ($b)") }
}
foreach ($key in $jsDictionary.Keys) {
  $a = Placeholders $key
  $b = Placeholders $jsDictionary[$key]
  if ($a -ne $b) { $mismatch.Add("$key ($a) / $($jsDictionary[$key]) ($b)") }
}

Write-Host "Dictionary entries: $($dictionary.Count) (C++), $($jsDictionary.Count) (editor/Timeline)"
Write-Host "Checked: $checked C++ calls, $jsChecked editor/Timeline calls, $htmlChecked Timeline attributes"
if ($conflicts.Count -or $jsConflicts.Count) {
  Write-Host "`nDuplicate keys with different translations:" -ForegroundColor Yellow
  $conflicts | Sort-Object -Unique | ForEach-Object { Write-Host "  $_" }
  $jsConflicts | Sort-Object -Unique | ForEach-Object { Write-Host "  $_" }
}
if ($mismatch.Count) {
  Write-Host "`nPlaceholder sets that differ:" -ForegroundColor Yellow
  $mismatch | Sort-Object -Unique | ForEach-Object { Write-Host "  $_" }
}
if ($missing.Count) {
  Write-Host "`nKeys with no translation:" -ForegroundColor Yellow
  $missing | Sort-Object -Unique | ForEach-Object { Write-Host "  $_" }
}
if ($missing.Count -or $conflicts.Count -or $jsConflicts.Count -or $mismatch.Count) {
  exit 1
}
Write-Host "PASS: every looked-up key has an entry."
