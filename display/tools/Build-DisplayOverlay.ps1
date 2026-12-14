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
#>
param(
  [Parameter(Mandatory)][string]$Vanilla,
  [Parameter(Mandatory)][string]$OutDir,
  [string]$ModVersion,
  [string]$Hash,
  [switch]$Release
)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$display = Split-Path -Parent $here
$repo = Split-Path -Parent $display
$Vanilla = $Vanilla.TrimEnd('\','/')

if (-not (Test-Path "$Vanilla\left4dead2\pak01_dir.vpk")) { Write-Error "Vanilla not found at $Vanilla"; exit 1 }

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
function Exit-NoLabel($why) { Write-Warning "$why; no version label (gameinfo.txt, cfg and dxvk.conf are written)"; exit 2 }

# Engine search order for vanilla (first hit wins), as in the shipped gameinfo.txt.
$order = 'update','left4dead2_dlc3','left4dead2_dlc2','left4dead2_dlc1','left4dead2'
$want = 'resource/ui/l4d360ui/mainmenu.res'
$bytes = $null
foreach ($d in $order) {
  $loose = Join-Path $Vanilla "$d\$($want -replace '/','\')"
  if (Test-Path $loose) { $bytes = [IO.File]::ReadAllBytes($loose); break }
  $vpk = Join-Path $Vanilla "$d\pak01_dir.vpk"
  if (Test-Path $vpk) { $bytes = [L4dVpk]::Read($vpk, $want); if ($bytes) { break } }
}
if (-not $bytes) { Exit-NoLabel 'vanilla mainmenu.res not found' }

$text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)   # Latin-1: byte-transparent
$close = $text.LastIndexOf('}')
if ($close -lt 0 -or $text -notmatch '"MainMenu"') { Exit-NoLabel 'unexpected mainmenu.res layout' }
$frag = (Get-Content (Join-Path $display 'ui\mainmenu.version-label.fragment.res') -Raw).Replace('@MOD_VERSION_TEXT@', $label)
$patched = $text.Substring(0,$close) + "`r`n" + $frag.TrimEnd() + "`r`n" + $text.Substring($close)

# Sanity: braces balanced outside quotes/comments.
$depth = 0; $inQ = $false; $i = 0
while ($i -lt $patched.Length) {
  $c = $patched[$i]
  if ($inQ) { if ($c -eq '"') { $inQ = $false } }
  elseif ($c -eq '"') { $inQ = $true }
  elseif ($c -eq '/' -and $i+1 -lt $patched.Length -and $patched[$i+1] -eq '/') { while ($i -lt $patched.Length -and $patched[$i] -ne "`n") { $i++ } }
  elseif ($c -eq '{') { $depth++ } elseif ($c -eq '}') { $depth-- }
  $i++
}
if ($depth -ne 0) { Exit-NoLabel "patched mainmenu.res unbalanced ($depth)" }

Write-IfChanged (Join-Path $OutDir 'resource\ui\l4d360ui\mainmenu.res') ([Text.Encoding]::GetEncoding(28591).GetBytes($patched))
Write-Host "overlay ok: $label -> $OutDir"
exit 0
