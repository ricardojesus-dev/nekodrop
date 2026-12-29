# SPDX-License-Identifier: GPL-2.0-only
<#
Puts the Apple ID helpers built by the apple-sign-in workflow into an installed
nekodrop, or the original ones back with -Undo. Needs administrator rights;
nothing has to be stopped, because the helpers only run during a sign-in.

  install-apple-helpers.ps1 -Helpers <folder> -Backup <folder> [-Log <file>]
  install-apple-helpers.ps1 -Undo -Backup <folder> [-Log <file>]
#>
param(
  [string]$Helpers,
  [Parameter(Mandatory)][string]$Backup,
  [switch]$Undo,
  [string]$App = "$env:ProgramFiles\nekodrop",
  [string]$Log
)
$ErrorActionPreference = 'Stop'
$programs = 'appleid\appleid.exe', 'appleid\appleid-anisette.exe', 'appleid-plus\appleid-plus.exe', 'appleid-plus\appleid-anisette.exe'

function Write-Step([string]$text) {
  Write-Host $text
  if ($Log) { Add-Content -LiteralPath $Log -Value ("{0:HH:mm:ss} {1}" -f (Get-Date), $text) -Encoding UTF8 }
}

function Copy-Checked([string]$from, [string]$to) {
  New-Item -ItemType Directory -Force -Path (Split-Path $to) | Out-Null
  Copy-Item -LiteralPath $from $to -Force
  if ((Get-FileHash -LiteralPath $from).Hash -ne (Get-FileHash -LiteralPath $to).Hash) { throw "$to was not copied whole" }
}

try {
  $source = if ($Undo) { $Backup } else { $Helpers }
  foreach ($p in $programs) {
    if (-not (Test-Path -LiteralPath "$source\$p")) { throw "$source\$p is missing" }
    if (-not (Test-Path -LiteralPath "$App\$p")) { throw "$App\$p is missing: is nekodrop installed?" }
  }
  if (Get-Process appleid, appleid-plus -ErrorAction SilentlyContinue) { throw 'a sign-in is running; close it first' }
  if (-not $Undo) {
    foreach ($p in $programs) {
      if (-not (Test-Path -LiteralPath "$Backup\$p")) { Copy-Checked "$App\$p" "$Backup\$p" }
    }
    Write-Step "originals kept in $Backup"
  }
  foreach ($p in $programs) { Copy-Checked "$source\$p" "$App\$p" }
  Write-Step 'OK'
} catch {
  Write-Step "FAILED: $($_.Exception.Message)"
  exit 1
}
