<#
.SYNOPSIS
  Draws launcher\left-4-dead-2.ico: four linked players on a dark tile. Our own simple drawing; nothing in it comes
  from the game (no logo, characters or lettering). Sizes 16, 24, 32, 48, 64 (32-bit bitmaps) and 256 (PNG).
.PARAMETER Out      Target .ico
.PARAMETER Preview  Optional .png with all sizes next to each other
#>
param([string]$Out = "$PSScriptRoot\..\left-4-dead-2.ico", [string]$Preview)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$sizes = 16, 24, 32, 48, 64, 256

function New-Frame([int]$s) {
  $k = 4                                  # draw larger, then scale down: smooth edges at every size
  $n = $s * $k
  $big = New-Object Drawing.Bitmap($n, $n, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [Drawing.Graphics]::FromImage($big); $g.SmoothingMode = 'AntiAlias'
  $r = [single]($n * 0.40)                # tile with rounded corners
  $p = New-Object Drawing.Drawing2D.GraphicsPath
  $e = $n - 1 - $r
  $p.AddArc(0, 0, $r, $r, 180, 90); $p.AddArc($e, 0, $r, $r, 270, 90); $p.AddArc($e, $e, $r, $r, 0, 90); $p.AddArc(0, $e, $r, $r, 90, 90); $p.CloseFigure()
  $tile = New-Object Drawing.Drawing2D.LinearGradientBrush((New-Object Drawing.Rectangle(0, 0, $n, $n)), [Drawing.Color]::FromArgb(45, 74, 110), [Drawing.Color]::FromArgb(22, 34, 56), 90)
  $g.FillPath($tile, $p)
  $small = $s -le 24                      # thicker shapes where there are few pixels
  $a = $n * $(if ($small) { 0.29 } else { 0.28 }); $b = $n - $a
  $d = $n * $(if ($small) { 0.31 } else { 0.27 })
  $pen = New-Object Drawing.Pen([Drawing.Color]::FromArgb(120, 178, 222), [single]($n * $(if ($small) { 0.09 } else { 0.065 })))
  foreach ($l in @($a, $a, $b, $a), @($b, $a, $b, $b), @($b, $b, $a, $b), @($a, $b, $a, $a)) { $g.DrawLine($pen, [single]$l[0], [single]$l[1], [single]$l[2], [single]$l[3]) }
  $white = New-Object Drawing.SolidBrush([Drawing.Color]::FromArgb(244, 247, 250))
  $accent = New-Object Drawing.SolidBrush([Drawing.Color]::FromArgb(247, 160, 58))
  foreach ($c in @($a, $a, $accent), @($b, $a, $white), @($b, $b, $white), @($a, $b, $white)) { $g.FillEllipse($c[2], [single]($c[0] - $d / 2), [single]($c[1] - $d / 2), [single]$d, [single]$d) }
  $g.Dispose()
  $bmp = New-Object Drawing.Bitmap($s, $s, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
  for ($y = 0; $y -lt $s; $y++) { for ($x = 0; $x -lt $s; $x++) {
    if ($s -gt 64) { break }
    $sa = 0; $sr = 0; $sg = 0; $sb = 0    # box filter, colour weighted by alpha
    for ($j = 0; $j -lt $k; $j++) { for ($i = 0; $i -lt $k; $i++) { $q = $big.GetPixel($x * $k + $i, $y * $k + $j); $sa += $q.A; $sr += $q.R * $q.A; $sg += $q.G * $q.A; $sb += $q.B * $q.A } }
    if ($sa) { $bmp.SetPixel($x, $y, [Drawing.Color]::FromArgb([int]($sa / ($k * $k)), [int]($sr / $sa), [int]($sg / $sa), [int]($sb / $sa))) }
  } }
  if ($s -gt 64) {
    $g = [Drawing.Graphics]::FromImage($bmp); $g.InterpolationMode = 'HighQualityBicubic'; $g.PixelOffsetMode = 'HighQuality'
    $g.DrawImage($big, 0, 0, $s, $s); $g.Dispose()
  }
  $big.Dispose()
  return $bmp
}

$frames = @{}; $data = @{}
foreach ($s in $sizes) {
  $bmp = $frames[$s] = New-Frame $s
  $m = New-Object IO.MemoryStream
  if ($s -eq 256) { $bmp.Save($m, [Drawing.Imaging.ImageFormat]::Png) }
  else {
    $w = New-Object IO.BinaryWriter($m)
    $w.Write([int]40); $w.Write([int]$s); $w.Write([int]($s * 2)); $w.Write([int16]1); $w.Write([int16]32)
    $w.Write([int]0); $w.Write([int]($s * $s * 4)); 1..4 | ForEach-Object { $w.Write([int]0) }
    for ($y = $s - 1; $y -ge 0; $y--) { for ($x = 0; $x -lt $s; $x++) { $w.Write($bmp.GetPixel($x, $y).ToArgb()) } }
    $w.Write((New-Object byte[] ([int][Math]::Ceiling($s / 32) * 4 * $s)))   # AND mask: unused, alpha decides
    $w.Flush()
  }
  $data[$s] = $m.ToArray()
}
$o = New-Object IO.MemoryStream; $w = New-Object IO.BinaryWriter($o)
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$off = 6 + 16 * $sizes.Count
foreach ($s in $sizes) {
  $w.Write([byte]($s % 256)); $w.Write([byte]($s % 256)); $w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]32)
  $w.Write([uint32]$data[$s].Length); $w.Write([uint32]$off); $off += $data[$s].Length
}
foreach ($s in $sizes) { $w.Write([byte[]]$data[$s]) }
$w.Flush(); [IO.File]::WriteAllBytes([IO.Path]::GetFullPath($Out), $o.ToArray())
if ($Preview) {
  $sheet = New-Object Drawing.Bitmap(520, 280); $g = [Drawing.Graphics]::FromImage($sheet); $g.Clear([Drawing.Color]::FromArgb(235, 235, 235)); $x = 8
  foreach ($s in $sizes) { $g.DrawImage($frames[$s], $x, 8, $s, $s); $x += $s + 8 }
  $g.Dispose(); $sheet.Save($Preview, [Drawing.Imaging.ImageFormat]::Png)
}
Write-Host "$Out ($((Get-Item $Out).Length) bytes)"
