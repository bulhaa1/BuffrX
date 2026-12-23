# Exercises the product's actual Inno [Run] rules with a harmless launcher fixture.
# The fixture installs only under work/, without an uninstall entry or shortcuts.
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$paths = Get-Content -LiteralPath (Join-Path $repo 'work/paths.json') -Raw | ConvertFrom-Json
$root = Join-Path $repo ('work/installer-launch-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $root | Out-Null
$source = Join-Path $root 'launcher.cpp'
@'
#include <cstdio>
#include <cstdlib>
#include <string>
#include <windows.h>
int main() {
  // Setup can launch through another user context with its own environment.
  // Observe the installed fixture itself instead of relying on inherited variables.
  wchar_t path[32768] = {};
  const DWORD length = GetModuleFileNameW(nullptr, path, 32768);
  if (!length || length >= 32768) return 2;
  std::wstring directory(path, length);
  directory.resize(directory.find_last_of(L"\\/"));
  FILE* file = _wfopen((directory + L"\\launch.log").c_str(), L"ab");
  if (!file) return 3;
  std::fputs(std::getenv("BUFFRX_INSTALLER_LAUNCH_LOG") ? "launch env=present\n" : "launch env=missing\n", file);
  return std::fclose(file) == 0 ? 0 : 4;
}
'@ | Set-Content -LiteralPath $source -Encoding ascii
& $paths.clangxx -static $source -o (Join-Path $root 'BuffrX.exe')
if ($LASTEXITCODE -ne 0) { throw 'Launcher fixture build failed' }
$product = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'buffrx.iss') -Raw
$rules = [regex]::Match($product, '(?s)\[Run\].*?(?=\{ The editor)').Value
if (-not $rules.Contains('function RelaunchAfterSilent')) { throw 'Installer launch rules not found' }
$fixture = @'
#define AppName "BuffrX launch probe"
#define AppExe "BuffrX.exe"
[Setup]
AppName={#AppName}
AppVersion=1.0
DefaultDirName={src}\installed
PrivilegesRequired=lowest
Uninstallable=no
CreateUninstallRegKey=no
UsePreviousAppDir=no
DisableDirPage=yes
DisableProgramGroupPage=yes
OutputBaseFilename=launch-probe
[Files]
Source: "BuffrX.exe"; DestDir: "{app}"; Flags: ignoreversion
'@
$script = Join-Path $root 'fixture.iss'
($fixture + "`r`n" + $rules) | Set-Content -LiteralPath $script -Encoding ascii
$compiler = Get-ChildItem -LiteralPath (Join-Path $repo 'work/toolchain') -Filter ISCC.exe -Recurse | Select-Object -First 1
& $compiler.FullName /Qp ('/O' + $root) $script
if ($LASTEXITCODE -ne 0) { throw 'Installer fixture build failed' }
$previous = $env:BUFFRX_INSTALLER_LAUNCH_LOG
try {
  foreach ($relaunch in @(0, 1)) {
    $log = Join-Path $root ('installed-' + $relaunch + '/launch.log')
    $env:BUFFRX_INSTALLER_LAUNCH_LOG = $log
    $process = Start-Process -FilePath (Join-Path $root 'launch-probe.exe') -ArgumentList @(
      '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', ('/relaunch=' + $relaunch),
      ('/DIR="' + (Join-Path $root ('installed-' + $relaunch)) + '"'),
      ('/LOG="' + (Join-Path $root ('setup-' + $relaunch + '.log')) + '"')
    ) -WindowStyle Hidden -PassThru
    if (-not $process.WaitForExit(30000)) { $process.Kill(); throw 'Installer fixture timed out' }
    if ($process.ExitCode -ne 0) { throw 'Installer fixture failed' }
    # The product's Run entry is nowait; first-launch scanning may outlive Setup.
    # Wait for the fixture's acknowledgement rather than assuming 500 ms is enough.
    if ($relaunch -eq 1) {
      $deadline = [DateTime]::UtcNow.AddSeconds(10)
      while ((-not (Test-Path -LiteralPath $log) -or (Get-Item -LiteralPath $log).Length -eq 0) -and
             [DateTime]::UtcNow -lt $deadline) {
        Start-Sleep -Milliseconds 50
      }
    }
    $setupLog = Join-Path $root ('setup-' + $relaunch + '.log')
    $runEntries = @(Select-String -LiteralPath $setupLog -SimpleMatch '-- Run entry --').Count
    if ($runEntries -ne $relaunch) { throw "Silent /relaunch=$relaunch selected $runEntries run entries; expected $relaunch" }
    $count = 0
    if (Test-Path -LiteralPath $log) { $count = @(Get-Content -LiteralPath $log).Count }
    if ($count -ne $relaunch) { throw "Silent /relaunch=$relaunch started $count copies; expected $relaunch" }
    Write-Output "PASS silent /relaunch=$relaunch starts $count copies"
  }
} finally { $env:BUFFRX_INSTALLER_LAUNCH_LOG = $previous }
