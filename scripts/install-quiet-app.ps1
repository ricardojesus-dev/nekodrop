# SPDX-License-Identifier: GPL-2.0-only
<#
Puts the app built by the quiet-app workflow into an installed nekodrop and turns
quiet mode on: no tray icon, drag panel or notices of what went well. The command
nekodrop-ui (terminal or Win+R) opens its window. -Undo goes back.

Run it as yourself, not as administrator: only the copy into Program Files asks
for administrator rights. It closes the app and starts it again hidden; the
service, and with it the radio, is left alone.

  install-quiet-app.ps1 -Client <nekodrop-gpui.exe> -Backup <folder> [-Log <file>]
  install-quiet-app.ps1 -Undo -Backup <folder> [-Log <file>]
#>
param(
  [string]$Client,
  [Parameter(Mandatory)][string]$Backup,
  [switch]$Undo,
  [string]$App = "$env:ProgramFiles\nekodrop",
  [string]$Bin = "$env:USERPROFILE\.local\bin",
  [string]$Log,
  [switch]$CopyOnly
)
$ErrorActionPreference = 'Stop'
$installed = "$App\nekodrop.exe"
$original = "$Backup\nekodrop.exe"
$command = "$Bin\nekodrop-ui.exe"
$settings = "$env:LOCALAPPDATA\nekodrop\settings.json"

function Write-Step([string]$text) {
  Write-Host $text
  if ($Log) { Add-Content -LiteralPath $Log -Value ("{0:HH:mm:ss} {1}" -f (Get-Date), $text) -Encoding UTF8 }
}

function Copy-Checked([string]$from, [string]$to) {
  New-Item -ItemType Directory -Force -Path (Split-Path $to) | Out-Null
  Copy-Item -LiteralPath $from $to -Force
  if ((Get-FileHash -LiteralPath $from).Hash -ne (Get-FileHash -LiteralPath $to).Hash) { throw "$to was not copied whole" }
}

function Set-Quiet([bool]$on) {
  $data = Get-Content -LiteralPath $settings -Raw -Encoding UTF8 | ConvertFrom-Json
  $data | Add-Member -NotePropertyName Quiet -NotePropertyValue $on -Force
  $new = "$settings.quiet"
  [IO.File]::WriteAllText($new, ($data | ConvertTo-Json -Depth 50), (New-Object Text.UTF8Encoding $false))
  Move-Item -LiteralPath $new $settings -Force
}

$source = if ($Undo) { $original } else { $Client }
if ($CopyOnly) {
  try { Copy-Checked $source $installed; exit 0 } catch { Write-Step "copy: $($_.Exception.Message)"; exit 1 }
}

$stopped = $false
try {
  if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "$source is missing" }
  if (-not (Test-Path -LiteralPath $installed)) { throw "$installed is missing: is nekodrop installed?" }
  $have = (Get-Item -LiteralPath $installed).VersionInfo.ProductVersion
  $new = (Get-Item -LiteralPath $source).VersionInfo.ProductVersion
  if ($have -ne $new) { throw "nekodrop $have is installed and this is for $new" }
  if (-not $Undo -and -not (Test-Path -LiteralPath $original)) { Copy-Checked $installed $original; Write-Step "original kept in $Backup" }

  # The app and the engine it started; the service has its own.
  $apps = @(Get-CimInstance Win32_Process -Filter "Name='nekodrop.exe'" | Where-Object ExecutablePath -eq $installed)
  $engines = @(Get-CimInstance Win32_Process -Filter "Name='nekodrop-engine.exe'" | Where-Object { $apps.ProcessId -contains $_.ParentProcessId })
  $stopped = $true
  foreach ($p in $apps + $engines) { Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue }
  foreach ($p in $apps + $engines) { Wait-Process -Id $p.ProcessId -Timeout 10 -ErrorAction SilentlyContinue }

  $line = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -CopyOnly -Backup `"$Backup`" -App `"$App`""
  if ($Undo) { $line += ' -Undo' } else { $line += " -Client `"$Client`"" }
  if ($Log) { $line += " -Log `"$Log`"" }
  $copy = Start-Process powershell.exe $line -Verb RunAs -WindowStyle Hidden -Wait -PassThru
  if ($copy.ExitCode) { throw 'the app was not replaced' }

  if (Test-Path -LiteralPath $settings) { Set-Quiet (-not $Undo) }
  if ($Undo) { Remove-Item -LiteralPath $command -ErrorAction SilentlyContinue }
  else {
    New-Item -ItemType Directory -Force $Bin | Out-Null
    if (Test-Path -LiteralPath $command) { Remove-Item -LiteralPath $command }
    Add-Type -OutputAssembly $command -OutputType WindowsApplication -TypeDefinition @"
static class Program { static void Main() { System.Diagnostics.Process.Start(@"$installed"); } }
"@
  }
  Write-Step 'OK'
} catch {
  Write-Step "FAILED: $($_.Exception.Message)"
  $failed = $true
} finally {
  if ($stopped) { Start-Process $installed '--background' }
}
if ($failed) { exit 1 }
