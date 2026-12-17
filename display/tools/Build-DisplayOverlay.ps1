<#
.SYNOPSIS
  Builds the display overlay game directory for Left 4 Dead 2 Online.

.DESCRIPTION
  Reads the vanilla game (read-only) and writes a separate game directory (-OutDir),
  normally under Documents\My Games\Left 4 Dead 2\. Nothing is written to the Steam folder.

  - resource/ui/l4d360ui/mainmenu.res : the vanilla main menu (read from the game's VPKs at
    build time, in engine search order) plus our version label. The result is generated
    locally and is never committed; the repo only holds ui/mainmenu.version-label.fragment.res.
  - gameinfo.txt   : from gameinfo.template.txt, with the vanilla path filled in.
  - cfg/*.cfg      : mod_display_defaults.cfg (first-run defaults) and a generated mod_version.cfg.
  - dxvk.conf      : for the -vulkan path (use via DXVK_CONFIG_FILE).

  Safe to run on every start: it only rewrites generated files, and skips the rewrite when
  the output is already up to date. If the vanilla main menu cannot be read or patched, the
  script still writes gameinfo.txt, the cfg files and dxvk.conf, but no mainmenu.res, and exits
  with code 2 (the game then simply has no version label).

.PARAMETER Vanilla   Steam install dir of Left 4 Dead 2.
.PARAMETER OutDir    Target game directory (created if needed).
.PARAMETER ModVersion  Semver, e.g. 0.1.0-dev. Defaults to the version in ..\..\twofly.json.
.PARAMETER Hash      Short commit hash. Defaults to git rev-parse --short HEAD of the mod repo; "nogit" if unavailable.
.PARAMETER Release   Release build: label is "mod v<ModVersion>" without "+hash".
.PARAMETER HudSafeZone  Also put a scripts/hudlayout.res in the VPK that keeps the HUD inside a centred
             16:9 zone (for screens wider than 16:9; the launcher decides, see launcher.ini hud_safe_zone).
.PARAMETER MainMenuFile  Vanilla mainmenu.res already read from the repack .bins (VFS repack mode; the game
             root is then a temp loader folder without VPKs). Used instead of reading the VPKs.
.PARAMETER HudLayoutFile  Vanilla hudlayout.res already read from the repack .bins (VFS repack mode).
#>
param(
  [Parameter(Mandatory)][string]$Vanilla,
  [Parameter(Mandatory)][string]$OutDir,
  [string]$ModVersion,
  [string]$Hash,
  [switch]$Release,
  [switch]$HudSafeZone,
  [string]$MainMenuFile,
  [string]$HudLayoutFile
)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$display = Split-Path -Parent $here
$repo = Split-Path -Parent $display
$Vanilla = $Vanilla.TrimEnd('\','/')

if (-not (Test-Path "$Vanilla\left4dead2\pak01_dir.vpk") -and -not $MainMenuFile -and -not $HudLayoutFile) { Write-Error "Vanilla not found at $Vanilla"; exit 1 }

if (-not $ModVersion) {
  $ModVersion = '0.1.0-dev'
  $tj = Join-Path $repo 'twofly.json'
  if (Test-Path $tj) { try { $v = (Get-Content $tj -Raw | ConvertFrom-Json).version; if ($v) { $ModVersion = $v } } catch {} }
}
if (-not $Hash) {
  $Hash = 'nogit'
  try { $h = & git -C $repo rev-parse --short HEAD 2>$null; if ($LASTEXITCODE -eq 0 -and $h) { $Hash = $h.Trim() } } catch {}
}
if (-not $Release -and $ModVersion -notmatch "-") { $ModVersion = "$ModVersion-dev" }
$label = if ($Release) { "mod v$ModVersion" } else { "mod v$ModVersion+$Hash" }
if ($label -notmatch '^mod v[0-9A-Za-z.+\-]+$') { Write-Error "Unexpected version text: $label"; exit 1 }

Add-Type -TypeDefinition @'
using System;using System.IO;using System.Collections.Generic;using System.Text;
public static class L4dVpk {
  static string Z(BinaryReader r){var sb=new StringBuilder();int c;while((c=r.ReadByte())!=0)sb.Append((char)c);return sb.ToString();}
  // Returns the bytes of 'want' (lowercase, forward slashes) from a _dir.vpk (v1 or v2), or null.
  public static byte[] Read(string dir,string want){
    using(var f=File.OpenRead(dir))using(var r=new BinaryReader(f)){
      if(r.ReadUInt32()!=0x55AA1234)throw new Exception("not a VPK: "+dir);
      uint ver=r.ReadUInt32();uint tree=r.ReadUInt32();int hdr=12;
      if(ver==2){r.ReadUInt32();r.ReadUInt32();r.ReadUInt32();r.ReadUInt32();hdr=28;}
      else if(ver!=1)throw new Exception("VPK version "+ver);
      while(true){string ext=Z(r);if(ext=="")break;
       while(true){string p=Z(r);if(p=="")break;
        while(true){string n=Z(r);if(n=="")break;
          r.ReadUInt32();ushort pre=r.ReadUInt16();ushort arch=r.ReadUInt16();uint off=r.ReadUInt32();uint len=r.ReadUInt32();r.ReadUInt16();
          string path=((p==" "?"":p+"/")+(n==" "?"":n)+(ext==" "?"":"."+ext)).ToLowerInvariant();
          long here=f.Position;
          if(path==want){
            var ms=new MemoryStream();
            if(pre>0){var b=new byte[pre];f.Read(b,0,pre);ms.Write(b,0,pre);}
            if(len>0){
              string a=arch==0x7FFF?null:dir.Replace("_dir.vpk","_"+arch.ToString("000")+".vpk");
              using(var g=File.OpenRead(a??dir)){g.Position=off+(a==null?hdr+tree:0);var b=new byte[len];int got=0;while(got<len){int k=g.Read(b,got,(int)len-got);if(k<=0)break;got+=k;}ms.Write(b,0,got);}
            }
            return ms.ToArray();
          }
          f.Position=here+pre;
        }}}
    }
    return null;
  }
  // Builds a v1 _dir.vpk holding the given files (lowercase, forward slashes), data inside the
  // _dir file (archive index 0x7FFF). Needed because this engine branch reads VPK content before
  // loose files: a loose override in our game dir is never used.
  public static byte[] Build(string[] paths, byte[][] datas){
    var tree=new MemoryStream(); var tw=new BinaryWriter(tree); var blob=new MemoryStream();
    Action<string> S = s => { tw.Write(Encoding.ASCII.GetBytes(s)); tw.Write((byte)0); };
    var byExt=new SortedDictionary<string,SortedDictionary<string,List<int>>>(StringComparer.Ordinal);
    for(int i=0;i<paths.Length;i++){
      string p=paths[i].ToLowerInvariant(); int sl=p.LastIndexOf('/');
      string dir=sl<0?" ":p.Substring(0,sl); string file=p.Substring(sl+1); int dot=file.LastIndexOf('.');
      string ext=dot<0?" ":file.Substring(dot+1);
      if(!byExt.ContainsKey(ext)) byExt[ext]=new SortedDictionary<string,List<int>>(StringComparer.Ordinal);
      if(!byExt[ext].ContainsKey(dir)) byExt[ext][dir]=new List<int>();
      byExt[ext][dir].Add(i);
    }
    foreach(var e in byExt){ S(e.Key);
      foreach(var d in e.Value){ S(d.Key);
        foreach(int i in d.Value){
          string file=paths[i].ToLowerInvariant(); file=file.Substring(file.LastIndexOf('/')+1);
          int dot=file.LastIndexOf('.'); S(dot<0?file:file.Substring(0,dot));
          tw.Write(Crc(datas[i])); tw.Write((ushort)0); tw.Write((ushort)0x7FFF);
          tw.Write((uint)blob.Length); tw.Write((uint)datas[i].Length); tw.Write((ushort)0xFFFF);
          blob.Write(datas[i],0,datas[i].Length);
        }
        tw.Write((byte)0);
      }
      tw.Write((byte)0);
    }
    tw.Write((byte)0); tw.Flush();
    var o=new MemoryStream(); var w=new BinaryWriter(o);
    w.Write(0x55AA1234u); w.Write(1u); w.Write((uint)tree.Length); w.Write(tree.ToArray()); w.Write(blob.ToArray()); w.Flush();
    return o.ToArray();
  }
  static uint Crc(byte[] b){ uint c=0xFFFFFFFF; foreach(byte x in b){ c^=x; for(int k=0;k<8;k++) c=(c&1)!=0?(c>>1)^0xEDB88320:c>>1; } return ~c; }
}
'@

function Write-IfChanged($path, [byte[]]$data) {
  New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
  if ((Test-Path $path) -and ([IO.File]::ReadAllBytes($path) -join ',') -eq ($data -join ',')) { return }
  [IO.File]::WriteAllBytes($path, $data)
}
$ascii = [Text.Encoding]::ASCII
# Written first, so the game dir is complete even when the version label fails (exit 2).
Write-IfChanged (Join-Path $OutDir 'gameinfo.txt') ([Text.Encoding]::UTF8.GetBytes((Get-Content (Join-Path $display 'gameinfo.template.txt') -Raw).Replace('@VANILLA@', $Vanilla)))
Write-IfChanged (Join-Path $OutDir 'cfg\mod_display_defaults.cfg') ([IO.File]::ReadAllBytes((Join-Path $display 'cfg\mod_display_defaults.cfg')))
Write-IfChanged (Join-Path $OutDir 'cfg\mod_version.cfg') ($ascii.GetBytes("// generated`r`nalias mod_version `"echo $label`"`r`n"))
Write-IfChanged (Join-Path $OutDir 'dxvk.conf') ([IO.File]::ReadAllBytes((Join-Path $display 'dxvk.conf')))
$latin1 = [Text.Encoding]::GetEncoding(28591)   # byte-transparent for the .res files

# Engine search order for vanilla (first hit wins), as in the shipped gameinfo.txt.
$order = 'update','left4dead2_dlc3','left4dead2_dlc2','left4dead2_dlc1','left4dead2'
function Read-Vanilla($want) {
  # VFS repack: the launcher read this file from the .bins and wrote it to a temp file.
  if ($want -eq 'resource/ui/l4d360ui/mainmenu.res' -and $MainMenuFile -and (Test-Path -LiteralPath $MainMenuFile)) {
    return ,[IO.File]::ReadAllBytes($MainMenuFile)
  }
  if ($want -eq 'scripts/hudlayout.res' -and $HudLayoutFile -and (Test-Path -LiteralPath $HudLayoutFile)) {
    return ,[IO.File]::ReadAllBytes($HudLayoutFile)
  }
  foreach ($d in $order) {
    $loose = Join-Path $Vanilla "$d\$($want -replace '/','\')"
    if (Test-Path $loose) { return ,[IO.File]::ReadAllBytes($loose) }
    $vpk = Join-Path $Vanilla "$d\pak01_dir.vpk"
    if (Test-Path $vpk) { $b = [L4dVpk]::Read($vpk, $want); if ($b) { return ,$b } }
  }
  return $null
}
# Braces balanced outside quotes and // comments.
function Test-Balanced([string]$t) {
  $depth = 0; $inQ = $false; $i = 0
  while ($i -lt $t.Length) {
    $c = $t[$i]
    if ($inQ) { if ($c -eq '"') { $inQ = $false } }
    elseif ($c -eq '"') { $inQ = $true }
    elseif ($c -eq '/' -and $i+1 -lt $t.Length -and $t[$i+1] -eq '/') { while ($i -lt $t.Length -and $t[$i] -ne "`n") { $i++ } }
    elseif ($c -eq '{') { $depth++ } elseif ($c -eq '}') { $depth-- }
    $i++
  }
  return $depth -eq 0
}

$vpkPaths = @(); $vpkDatas = @(); $noLabel = $null

# --- version label in the main menu
$want = 'resource/ui/l4d360ui/mainmenu.res'
$bytes = Read-Vanilla $want
if (-not $bytes) { $noLabel = 'vanilla mainmenu.res not found' }
else {
  $text = $latin1.GetString($bytes)
  $close = $text.LastIndexOf('}')
  if ($close -lt 0 -or $text -notmatch '"MainMenu"') { $noLabel = 'unexpected mainmenu.res layout' }
  else {
    $frag = (Get-Content (Join-Path $display 'ui\mainmenu.version-label.fragment.res') -Raw).Replace('@MOD_VERSION_TEXT@', $label)
    $patched = $text.Substring(0,$close) + "`r`n" + $frag.TrimEnd() + "`r`n" + $text.Substring($close)
    if (-not (Test-Balanced $patched)) { $noLabel = 'patched mainmenu.res unbalanced' }
    else { $vpkPaths += $want; $vpkDatas += ,$latin1.GetBytes($patched) }
  }
}

# --- HUD safe zone (16:9, centred) for screens wider than 16:9
# HUD positions are in 640x480 "proportional" units scaled by the screen height, so a 16:9 screen is
# 853 units wide (half: 427). Elements anchored to the left edge ("xpos" "N") or the right edge
# ("rN") are re-anchored to the centre ("c-(427-N)" / "c(427-N)"); full-width panels ("wide" "fN")
# become 853-N wide. Full-screen effects (wide 640: crosshair, scope, blood, ...) and centred
# elements stay as they are. Only top-level element keys change; nested blocks are untouched.
function Convert-HudSafeZone([string]$text) {
  $half = 427; $full = 853
  $lines = $text -split "`n"
  $depth = 0; $start = -1; $changed = 0
  for ($i = 0; $i -lt $lines.Count; $i++) {
    $code = ($lines[$i] -replace '"[^"]*"', '""') -replace '//.*$', ''
    $open = ([regex]::Matches($code, '\{')).Count; $shut = ([regex]::Matches($code, '\}')).Count
    if ($depth -eq 1 -and $open -gt 0) { $start = $i }
    $depth += $open - $shut
    if ($depth -eq 1 -and $shut -gt 0 -and $start -ge 0) {
      # element block: lines $start..$i
      $d = 0; $top = @(); $fullScreen = $false; $rightAnchored = $false
      for ($k = $start; $k -le $i; $k++) {
        $c2 = ($lines[$k] -replace '"[^"]*"', '""') -replace '//.*$', ''
        $d += ([regex]::Matches($c2, '\{')).Count
        if ($d -eq 1) { $top += $k; if ($lines[$k] -match '^\s*"wide"\s+"640"') { $fullScreen = $true }; if ($lines[$k] -match '^\s*"xpos"\s+"r') { $rightAnchored = $true } }
        $d -= ([regex]::Matches($c2, '\}')).Count
      }
      # A 640-wide panel anchored to the right edge (pickup history) is moved like any other.
      if (-not $fullScreen -or $rightAnchored) {
        foreach ($k in $top) {
          $m = [regex]::Match($lines[$k], '^(\s*"xpos"\s+")([^"]*)(".*)$')
          if ($m.Success) {
            $v = $m.Groups[2].Value; $n = $null
            if ($v -match '^(\d+)$') { $n = [int]$Matches[1] - $half }
            elseif ($v -match '^r(\d+)$') { $n = $half - [int]$Matches[1] }
            if ($null -ne $n) {
              $lines[$k] = $m.Groups[1].Value + "c$n" + $m.Groups[3].Value; $changed++
            }
          }
          $m = [regex]::Match($lines[$k], '^(\s*"wide"\s+")f(\d+)(".*)$')
          if ($m.Success) { $lines[$k] = $m.Groups[1].Value + ($full - [int]$m.Groups[2].Value) + $m.Groups[3].Value; $changed++ }
        }
      }
      $start = -1
    }
  }
  if ($depth -ne 0 -or $changed -lt 10) { return $null }   # unexpected layout: keep vanilla
  return ($lines -join "`n")
}
$hudWant = 'scripts/hudlayout.res'
if ($HudSafeZone) {
  $hb = Read-Vanilla $hudWant
  $hud = if ($hb) { Convert-HudSafeZone ($latin1.GetString($hb)) } else { $null }
  if ($hud -and (Test-Balanced $hud)) { $vpkPaths += $hudWant; $vpkDatas += ,$latin1.GetBytes($hud); Write-Host 'hud safe zone 16:9: on' }
  else { Write-Warning 'hud safe zone: vanilla hudlayout.res not found or unexpected; HUD stays vanilla' }
}

# This engine branch reads VPK content before loose files, so our files go into our own
# pak01_dir.vpk (mounted first, because our directory is the first search path).
$vpkFile = Join-Path $OutDir 'pak01_dir.vpk'
if ($vpkPaths.Count -gt 0) {
  Write-IfChanged $vpkFile ([L4dVpk]::Build([string[]]$vpkPaths, [byte[][]]$vpkDatas))
  for ($j = 0; $j -lt $vpkPaths.Count; $j++) {
    $check = [L4dVpk]::Read($vpkFile, $vpkPaths[$j])
    if (-not $check -or ($check -join ',') -ne ($vpkDatas[$j] -join ',')) { Remove-Item -Force $vpkFile; $noLabel = 'pak01_dir.vpk read-back failed'; break }
  }
} elseif (Test-Path $vpkFile) { Remove-Item -Force $vpkFile }
$loose = Join-Path $OutDir 'resource\ui\l4d360ui\mainmenu.res'   # older builds wrote a loose file
if (Test-Path $loose) { Remove-Item -Force $loose }
if ($noLabel) { Write-Warning "$noLabel; no version label (gameinfo.txt, cfg and dxvk.conf are written)"; exit 2 }
Write-Host "overlay ok: $label -> $OutDir"
exit 0
