# SPDX-License-Identifier: GPL-2.0-only
<#
Adds the RTL8192CU radio to an installed nekodrop, with the engine whose
service leaves the built-in card alone. -Undo takes both out again and turns
AirDrop off, because the original engine would take the built-in card.

  install.ps1 -Radio <exe> -Engine <exe> -Backup <folder> [-Log <file>]
  install.ps1 -Undo -Backup <folder> [-Log <file>]

-Radio and -Engine can be given alone to replace only that one. The engine that
came with nekodrop is kept in -Backup. Needs administrator rights.
#>
param(
  [string]$Radio,
  [string]$Engine,
  [Parameter(Mandatory)][string]$Backup,
  [ValidateSet('', 'ondemand', 'off')][string]$Mode = '',
  [switch]$Undo,
  [string]$Log
)
$ErrorActionPreference = 'Stop'
$id = 'nekodrop-rtl8192cu'
$app = "$env:ProgramFiles\nekodrop"
$data = "$env:ProgramData\nekodrop"
$plugin = "$data\radios\$id"
$service = 'NekoDropService'

function Write-Step([string]$text) {
  Write-Host $text
  if ($Log) { Add-Content -LiteralPath $Log -Value ("{0:HH:mm:ss} {1}" -f (Get-Date), $text) -Encoding UTF8 }
}

function Send-Command($command) {
  $pipe = New-Object IO.Pipes.NamedPipeClientStream '.', 'nekodrop', 'InOut', 'Asynchronous'
  try {
    $pipe.Connect(2000)
    $reader = New-Object IO.StreamReader $pipe
    $bytes = [Text.Encoding]::UTF8.GetBytes((ConvertTo-Json $command -Compress) + "`n")
    $pipe.Write($bytes, 0, $bytes.Length); $pipe.Flush()
    for ($i = 0; $i -lt 30; $i++) {
      $line = $reader.ReadLineAsync()
      if (-not $line.Wait(2000) -or -not $line.Result) { return }
      $state = $line.Result | ConvertFrom-Json
      if ($state.event -eq 'state') { return $state }
    }
  } catch { return } finally { $pipe.Dispose() }
}

# A running program's file can be renamed but not overwritten.
function Set-Program([string]$from, [string]$to) {
  $want = (Get-FileHash -LiteralPath $from).Hash
  if ((Test-Path -LiteralPath $to) -and (Get-FileHash -LiteralPath $to).Hash -eq $want) { return }
  $aside = "$to.previous"
  Remove-Item -LiteralPath $aside -Force -ErrorAction SilentlyContinue
  if (Test-Path -LiteralPath $to) { Move-Item -LiteralPath $to $aside -Force }
  try {
    Copy-Item -LiteralPath $from $to
    if ((Get-FileHash -LiteralPath $to).Hash -ne $want) { throw "$to was not copied whole" }
  } catch {
    if (Test-Path -LiteralPath $aside) { Move-Item -LiteralPath $aside $to -Force }
    throw
  }
  Remove-Item -LiteralPath $aside -Force -ErrorAction SilentlyContinue
}

function Set-Setting([string]$name, $value) {
  $file = "$data\service.json"
  $settings = if (Test-Path -LiteralPath $file) { Get-Content -LiteralPath $file -Raw -Encoding UTF8 | ConvertFrom-Json } else { [pscustomobject]@{} }
  $settings | Add-Member -NotePropertyName $name -NotePropertyValue $value -Force
  $text = ConvertTo-Json $settings -Depth 20
  [IO.File]::WriteAllText($file, $text, (New-Object Text.UTF8Encoding $false))
}

try {
  $kept = Join-Path $Backup 'nekodrop-engine.exe'
  if ($Engine -and -not (Test-Path -LiteralPath $kept)) {
    New-Item -ItemType Directory -Force -Path $Backup | Out-Null
    Copy-Item -LiteralPath "$app\nekodrop-engine.exe" $kept
    Write-Step "kept the original engine in $Backup"
  }
  Stop-Service $service -Force
  (Get-Service $service).WaitForStatus('Stopped', '00:01:00')
  Write-Step 'service stopped'
  try {
    if ($Undo) {
      if (Test-Path -LiteralPath $kept) { Set-Program $kept "$app\nekodrop-engine.exe"; Write-Step 'original engine back' }
      if (Test-Path -LiteralPath $plugin) { Remove-Item -LiteralPath $plugin -Recurse -Force; Write-Step 'radio removed' }
      Set-Setting 'AllowUnsignedLocalRadioPlugins' $false
      # The original engine would take the built-in card.
      Set-Setting 'Mode' 'off'
    } else {
      if ($Engine) { Set-Program $Engine "$app\nekodrop-engine.exe"; Write-Step 'engine installed' }
      if ($Radio) {
        New-Item -ItemType Directory -Force -Path $plugin | Out-Null
        Set-Program $Radio "$plugin\nekodrop-radio-rtl8192cu.exe"
        $manifest = Get-Content -LiteralPath "$PSScriptRoot\..\radio.json" -Raw -Encoding UTF8 | ConvertFrom-Json
        $hash = (Get-FileHash -LiteralPath $Radio -Algorithm SHA256).Hash.ToLowerInvariant()
        $manifest.entry | Add-Member -NotePropertyName exeSha256 -NotePropertyValue $hash -Force
        [IO.File]::WriteAllText("$plugin\radio.json", (ConvertTo-Json $manifest -Depth 10), (New-Object Text.UTF8Encoding $false))
        Set-Setting 'AllowUnsignedLocalRadioPlugins' $true
        Write-Step "radio installed in $plugin"
      }
    }
  } finally {
    Start-Service $service
    Write-Step 'service started'
  }
  $state = $null
  for ($i = 0; $i -lt 15 -and -not $state; $i++) { Start-Sleep -Seconds 1; $state = Send-Command @{ do = 'status' } }
  if ($Mode) { Send-Command @{ do = 'mode'; mode = $Mode } | Out-Null; Start-Sleep -Seconds 1; $state = Send-Command @{ do = 'status' } }
  Write-Step "card: $($state.card) [$($state.hardwareId)], mode $($state.mode), radio $($state.radio) $($state.detail)"
  Get-Content -LiteralPath "$data\service.log" -Tail 12 -Encoding UTF8 | ForEach-Object { Write-Step "  log: $_" }
  Write-Step 'OK'
} catch {
  Write-Step "FAILED: $($_.Exception.Message)"
  exit 1
}
