<#
.SYNOPSIS
  Draws LdacSource.ico: the headphones glyph the tray icon uses (Segoe Fluent Icons E7F6, or
  Segoe MDL2 Assets), white on a blue rounded square, at 16-256 px (PNG-compressed frames).
  The .ico is committed; run this only to change it. Windows PowerShell 5.1 (System.Drawing).
#>
param([string] $Out = (Join-Path $PSScriptRoot 'LdacSource.ico'))
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$face = 'Segoe Fluent Icons'
$fonts = New-Object System.Drawing.Text.InstalledFontCollection
if (-not ($fonts.Families | Where-Object Name -eq $face)) { $face = 'Segoe MDL2 Assets' }

function New-Frame([int]$Size) {
    $bmp = New-Object System.Drawing.Bitmap $Size, $Size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'
    $g.TextRenderingHint = 'AntiAliasGridFit'
    $g.Clear([System.Drawing.Color]::Transparent)
    # Rounded square, top-to-bottom blue gradient.
    $r = [Math]::Max(2, $Size * 0.22)
    $rect = New-Object System.Drawing.RectangleF 0, 0, ($Size - 1), ($Size - 1)
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $r * 2
    $path.AddArc($rect.X, $rect.Y, $d, $d, 180, 90)
    $path.AddArc($rect.Right - $d, $rect.Y, $d, $d, 270, 90)
    $path.AddArc($rect.Right - $d, $rect.Bottom - $d, $d, $d, 0, 90)
    $path.AddArc($rect.X, $rect.Bottom - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    $brush = New-Object System.Drawing.Drawing2D.LinearGradientBrush $rect,
        ([System.Drawing.Color]::FromArgb(255, 0, 120, 212)), ([System.Drawing.Color]::FromArgb(255, 0, 76, 153)), 90.0
    $g.FillPath($brush, $path)
    # The glyph.
    $font = New-Object System.Drawing.Font $face, ([single]($Size * 0.62)), ([System.Drawing.FontStyle]::Regular),
        ([System.Drawing.GraphicsUnit]::Pixel)
    $sf = New-Object System.Drawing.StringFormat
    $sf.Alignment = 'Center'
    $sf.LineAlignment = 'Center'
    $glyph = [string][char]0xE7F6
    $g.DrawString($glyph, $font, [System.Drawing.Brushes]::White, (New-Object System.Drawing.RectangleF 0, ($Size * 0.03), $Size, $Size), $sf)
    $g.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    , $ms.ToArray()
}

$sizes = 16, 20, 24, 32, 40, 48, 64, 256
$frames = foreach ($s in $sizes) { , (New-Frame $s) }
$fs = [System.IO.File]::Create($Out)
$w = New-Object System.IO.BinaryWriter $fs
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)   # ICONDIR
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {                                  # ICONDIRENTRY
    $s = $sizes[$i]
    $w.Write([byte]($(if ($s -ge 256) { 0 } else { $s })))
    $w.Write([byte]($(if ($s -ge 256) { 0 } else { $s })))
    $w.Write([byte]0); $w.Write([byte]0)
    $w.Write([uint16]1); $w.Write([uint16]32)
    $w.Write([uint32]$frames[$i].Length); $w.Write([uint32]$offset)
    $offset += $frames[$i].Length
}
foreach ($f in $frames) { $w.Write($f) }
$w.Close()
Write-Host "Wrote $Out ($($sizes -join ', ') px)"
