<#
.SYNOPSIS
  Builds the release assets of the version in twofly.json: mod zip, starter, twofly.json and checksums.txt.
  Our own programs are signed right after the build, before anything is packed or hashed: every byte written to them
  later breaks the signature. Without a valid signature there is no release. Publishes nothing.
.PARAMETER Out       Folder for the assets (emptied first).
.PARAMETER Build     Build folder.
.PARAMETER SignTool  Script that signs the files it gets and ends with 0 when all signatures are right.
#>
param([Parameter(Mandatory)][string]$Out, [Parameter(Mandatory)][string]$Build, [string]$SignTool = 'C:\DEV\GamesDev\twofly\tools\sign.ps1')
$ErrorActionPreference = 'Stop'
$mod = Split-Path $PSScriptRoot
$version = (Get-Content -Raw "$mod\twofly.json" | ConvertFrom-Json).version
$env:L4D2MOD_CMAKE_ARGS = '-DL4D2MOD_RELEASE=ON'
& cmd /c "`"$mod\launcher\build.cmd`" `"$Build`""
if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
$pkg = "$Build\package"; $starter = "$pkg\launcher\left-4-dead-2.exe"
if ((Get-Item $starter).VersionInfo.ProductVersion -ne $version) { throw "the starter does not say version $version" }

$own = @(Get-ChildItem -Recurse -File $pkg | Where-Object { $_.Extension -in '.exe', '.dll' } | ForEach-Object FullName)
$todo = @($own | Where-Object { (Get-AuthenticodeSignature -LiteralPath $_).Status -ne 'Valid' })
if ($todo) {
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $SignTool @todo
  if ($LASTEXITCODE) { throw "signing failed or is not set up (exit $LASTEXITCODE): no release without signatures" }
}
foreach ($f in $own) { if ((Get-AuthenticodeSignature -LiteralPath $f).Status -ne 'Valid') { throw "$f has no valid signature" } }

if (Test-Path $Out) { Remove-Item -Recurse -Force $Out }
$Out = (New-Item -ItemType Directory -Force $Out).FullName
Add-Type -AssemblyName System.IO.Compression
$zip = "left-4-dead-2-mod-$version.zip"
$fs = [IO.File]::Create("$Out\$zip"); $za = New-Object IO.Compression.ZipArchive($fs, [IO.Compression.ZipArchiveMode]::Create)
$root = (Resolve-Path $pkg).Path
foreach ($f in Get-ChildItem -Recurse -File $root | Sort-Object FullName) {
  $s = $za.CreateEntry(($f.FullName.Substring($root.Length + 1) -replace '\\', '/'), [IO.Compression.CompressionLevel]::Optimal).Open()
  $b = [IO.File]::ReadAllBytes($f.FullName); $s.Write($b, 0, $b.Length); $s.Close()
}
$za.Dispose(); $fs.Close()
Copy-Item $starter "$Out\left-4-dead-2-stub.exe"   # the same file as in the zip: updaters up to v0.2.0 ask for it
Copy-Item "$mod\twofly.json" $Out
$sums = foreach ($n in $zip, 'left-4-dead-2-stub.exe', 'twofly.json') { "$((Get-FileHash "$Out\$n" -Algorithm SHA256).Hash.ToLower())  $n" }
[IO.File]::WriteAllText("$Out\checksums.txt", ($sums -join "`n") + "`n")
Get-ChildItem $Out | ForEach-Object { '{0,-36} {1,10:N0} bytes' -f $_.Name, $_.Length }
