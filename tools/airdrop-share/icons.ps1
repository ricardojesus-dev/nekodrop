# SPDX-License-Identifier: GPL-2.0-only
# Draws the icons of the "Share with" entries and indexes them (resources.pri).
# The menu looks each icon up in that index and shows a blank page without it.
# Needs makepri.exe (Windows SDK), so GitHub runs it: see menu-icons.yml. The
# result is kept in the icons folder and install.ps1 only copies it.
#
#   icons.ps1 [-Out folder] [-NoIndex]
param([string]$Out = "$PSScriptRoot\icons", [switch]$NoIndex)
$ErrorActionPreference = 'Stop'

# Rings above a wedge (AirDrop), and rings on both sides of a phone. The small
# sizes have thicker lines and one ring less, or they turn into a blur.
Add-Type -AssemblyName System.Drawing
function New-Logo([string]$Path, [bool]$Phone, [int]$Size) {
  $bmp = New-Object Drawing.Bitmap $Size, $Size
  $g = [Drawing.Graphics]::FromImage($bmp)
  $g.SmoothingMode = 'AntiAlias'; $g.PixelOffsetMode = 'HighQuality'
  $g.ScaleTransform($Size / 150, $Size / 150)
  $small = $Size -le 32
  $all = New-Object Drawing.RectangleF 2, 2, 146, 146
  $blue = New-Object Drawing.Drawing2D.LinearGradientBrush $all, ([Drawing.Color]::FromArgb(66, 178, 255)), ([Drawing.Color]::FromArgb(0, 98, 245)), 90
  $g.FillEllipse($blue, $all)
  $width = 7.5; if ($small) { $width = 11 }
  $pen = New-Object Drawing.Pen ([Drawing.Color]::White), $width
  $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  if ($Phone) {
    $body = New-Object Drawing.Drawing2D.GraphicsPath
    $x = 53; $y = 30; $w = 44; $h = 90; $r = 20
    $body.AddArc($x, $y, $r, $r, 180, 90); $body.AddArc($x + $w - $r, $y, $r, $r, 270, 90)
    $body.AddArc($x + $w - $r, $y + $h - $r, $r, $r, 0, 90); $body.AddArc($x, $y + $h - $r, $r, $r, 90, 90)
    $body.CloseFigure()
    if ($small) { $g.FillPath([Drawing.Brushes]::White, $body); $rings = @(92) }
    else { $g.DrawPath($pen, $body); $g.DrawLine($pen, 71, 41, 79, 41); $rings = 62, 92 }
    foreach ($ring in $rings) {
      $o = 75 - $ring / 2
      $g.DrawArc($pen, [single]$o, [single]$o, [single]$ring, [single]$ring, 152, 56)
      $g.DrawArc($pen, [single]$o, [single]$o, [single]$ring, [single]$ring, -28, 56)
    }
  } else {
    $rings = 34, 64, 94; if ($small) { $rings = 46, 92 }
    foreach ($ring in $rings) {
      $o = 75 - $ring / 2
      $g.DrawArc($pen, [single]$o, [single]($o - 6), [single]$ring, [single]$ring, 130, 280)
    }
    $wedge = [Drawing.PointF[]]@((New-Object Drawing.PointF 75, 74), (New-Object Drawing.PointF 104, 116), (New-Object Drawing.PointF 46, 116))
    $g.FillPolygon([Drawing.Brushes]::White, $wedge)
  }
  $g.Dispose(); $bmp.Save($Path, [Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
}

# The program's own icon, from the same drawings.
function New-Ico([string]$Path, [string]$Assets) {
  $sizes = 16, 32, 48, 256
  $w = New-Object IO.BinaryWriter ([IO.File]::Create($Path))
  $w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count); $at = 6 + 16 * $sizes.Count
  $images = foreach ($size in $sizes) { , [IO.File]::ReadAllBytes("$Assets\logo.targetsize-$size.png") }
  for ($i = 0; $i -lt $sizes.Count; $i++) {
    $w.Write([byte]($sizes[$i] % 256)); $w.Write([byte]($sizes[$i] % 256)); $w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]32)
    $w.Write([uint32]$images[$i].Length); $w.Write([uint32]$at); $at += $images[$i].Length
  }
  foreach ($image in $images) { $w.Write([byte[]]$image) }
  $w.Dispose()
}

if (-not $NoIndex) {
  $makepri = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\makepri.exe" -ErrorAction SilentlyContinue |
    Sort-Object FullName | Select-Object -Last 1 -ExpandProperty FullName
  if (-not $makepri) { throw 'makepri.exe not found: install the Windows SDK' }
}

foreach ($entry in @{ Folder = 'direct'; Package = 'airdrop.share'; Phone = $true }, @{ Folder = 'window'; Package = 'airdrop.window'; Phone = $false }) {
  $folder = Join-Path $Out $entry.Folder
  $assets = "$folder\Assets"
  New-Item -ItemType Directory -Force $assets | Out-Null
  New-Logo "$assets\logo.png" $entry.Phone 150
  New-Logo "$assets\logo.scale-200.png" $entry.Phone 300
  foreach ($size in 16, 20, 24, 32, 48, 64, 256) {
    New-Logo "$assets\logo.targetsize-$size.png" $entry.Phone $size
    foreach ($form in 'unplated', 'lightunplated') {
      Copy-Item "$assets\logo.targetsize-$size.png" "$assets\logo.targetsize-${size}_altform-$form.png" -Force
    }
  }
  if ($NoIndex) { continue }

  $folder = (Resolve-Path $folder).Path
  $config = Join-Path ([IO.Path]::GetTempPath()) "$($entry.Folder)-priconfig.xml"
  & $makepri createconfig /cf $config /dq es-MX /pv 10.0.0 /o | Out-Null
  if ($LASTEXITCODE) { throw "makepri createconfig failed ($LASTEXITCODE)" }
  # Everything in one index: by default it is split by language and scale.
  [xml]$x = Get-Content -Raw $config
  @($x.SelectNodes('//packaging')) | ForEach-Object { [void]$_.ParentNode.RemoveChild($_) }
  $x.Save($config)
  & $makepri new /pr $folder /cf $config /in $entry.Package /of "$folder\resources.pri" /o
  if ($LASTEXITCODE) { throw "makepri new failed ($LASTEXITCODE)" }
}
New-Ico "$Out\direct.ico" "$Out\direct\Assets"
