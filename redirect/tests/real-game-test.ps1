<#
.SYNOPSIS
  Real-game test of the launcher + redirect layer (AGENTS.md §8, with Peter's permission:
  his own desktop, windowed 1280x720, no sound, always -insecure, one instance).
  Sends NO input to the desktop: the in-game test hook (launcher --test) posts messages
  to the game's own window only. Stops only the processes it started.

  Steps: Steam must already run (with -SteamOff: must not run, the launcher starts it) -> baseline of the Steam folder
  (path|size|mtime of every file) and of HKCU\Software\Valve\Source -> launcher --test ->
  PrintWindow screenshots of the game window -> close via the test hook -> compare.
.PARAMETER Out        Output folder for screenshots, logs and diffs.
.PARAMETER Launcher   Launcher exe (default: build\native\package\launcher\left-4-dead-2.exe).
.PARAMETER MenuWait   Seconds after the window appears before the "main menu" screenshot.
.PARAMETER GameArgs   Extra game arguments as ONE string (e.g. '-condebug +path'); split here because
                      powershell -File joins array arguments with commas.
.PARAMETER Documents  Use this folder instead of the real Documents (fresh first-run state).
#>
param(
  [Parameter(Mandatory)][string]$Out,
  [string]$Launcher,
  [int]$MenuWait = 45,
  [string]$GameArgs = '',
  [string]$LauncherArgs = '',
  [string]$Documents = '',
  [switch]$Trace,
  [switch]$StackDump,
  # Seconds to wait for the game process (a repack unpacks its game files first on the first start).
  [int]$StartTimeout = 120,
  # Test the launcher's own Steam start: refuse to run while Steam runs. Steam keeps running afterwards.
  [switch]$SteamOff,
  # Extra steps after the main-menu shots, each "seconds|console command" (seconds = wait before the
  # command). Each command runs exactly once (alias guard), e.g. "0|jpeg","5|map c1m1_hotel","90|jpeg".
  # "5|hook:key RETURN" or "5|hook:click 240 320" goes to the in-game test hook instead.
  [string[]]$Steps = @()
)
$ErrorActionPreference = 'Stop'
$Steps = @($Steps | ForEach-Object { $_ -split ';;' } | Where-Object { $_ })   # -File passes one string: allow "a;;b"
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
if (-not $Launcher) { $Launcher = "$repo\build\native\package\launcher\left-4-dead-2.exe" }
$steamDir = 'C:\Program Files (x86)\Steam\steamapps\common\Left 4 Dead 2'
New-Item -ItemType Directory -Force $Out | Out-Null

$steamPid = (Get-Process steam -ErrorAction SilentlyContinue | Select-Object -First 1).Id
if (-not $SteamOff -and -not $steamPid) { Write-Host 'Steam is not running; not starting it. Abort.'; exit 3 }
if ($SteamOff -and $steamPid) { Write-Host "-SteamOff: Steam is running (pid $steamPid). Stop it first (steam.exe -shutdown). Abort."; exit 3 }
Write-Host "Steam pid before: $(if ($steamPid) { $steamPid } else { 'none' })"
if (Get-Process left4dead2 -ErrorAction SilentlyContinue) { Write-Host 'left4dead2.exe already running. Abort.'; exit 3 }

Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices; using System.Drawing;
public static class Win {
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  public static bool Shot(IntPtr h, string path) {
    RECT r; GetWindowRect(h, out r); int w = r.R - r.L, hh = r.B - r.T; if (w <= 0 || hh <= 0) return false;
    using (var bmp = new Bitmap(w, hh)) { using (var g = Graphics.FromImage(bmp)) { var dc = g.GetHdc(); PrintWindow(h, dc, 2); g.ReleaseHdc(dc); }
      bmp.Save(path, System.Drawing.Imaging.ImageFormat.Png); }
    return true;
  }
}
'@ -ReferencedAssemblies System.Drawing

function SteamListing { Get-ChildItem -Recurse -File -Force $steamDir | ForEach-Object { "$($_.FullName.Substring($steamDir.Length))|$($_.Length)|$($_.LastWriteTimeUtc.Ticks)" } }
Write-Host 'baseline Steam folder...'
$before = SteamListing
$before | Set-Content "$Out\steam-before.txt"
try { & reg export 'HKCU\Software\Valve\Source' "$Out\reg-before.reg" /y 2>$null | Out-Null } catch {}
if (-not (Test-Path "$Out\reg-before.reg")) { [IO.File]::WriteAllText("$Out\reg-before.reg", "") }

$docs = if ($Documents) { New-Item -ItemType Directory -Force $Documents | Out-Null; (Resolve-Path $Documents).Path } else { [Environment]::GetFolderPath('MyDocuments') }
$root = Join-Path $docs 'My Games\Left 4 Dead 2'
$ctl = "$root\cache\testhook.txt"
# Engine-side test channel: mod_test.cfg polls mod_test_cmd.cfg every 30 frames. The harness
# writes "jpeg" (engine screenshot of exactly the game frame, incl. menu) and later "quit" into it.
$cmdCfg = "$root\config\cfg\mod_test_cmd.cfg"
New-Item -ItemType Directory -Force "$root\config\cfg" | Out-Null
$autoexec = "$root\config\cfg\autoexec.cfg"
if ((Test-Path $autoexec) -and -not ((Get-Content -Raw $autoexec) -match "mod_test_poll")) { Write-Host "refusing to overwrite a user autoexec.cfg: $autoexec"; exit 3 }
# Started from autoexec.cfg (valve.rc runs it): the engine keeps only one +exec from the command line.
[IO.File]::WriteAllText($autoexec, "echo mod_test poll loaded`r`nalias mod_test_poll `"wait 30; exec mod_test_cmd.cfg; mod_test_poll`"`r`nmod_test_poll`r`n")
[IO.File]::WriteAllText($cmdCfg, "")
function Send-EngineCmd($text, [int]$holdMs = 250) { [IO.File]::WriteAllText($cmdCfg, "$text`r`n"); Start-Sleep -Milliseconds $holdMs; [IO.File]::WriteAllText($cmdCfg, "") }
# Runs a console command exactly once: the poll execs the cmd file every few frames, so a plain
# command would repeat. Phase 1 defines a one-shot alias, phase 2 calls it and empties it.
function Send-EngineOnce($text) {
  $id = Get-Random -Maximum 1000000
  [IO.File]::WriteAllText($cmdCfg, "alias mod_once_$id `"$text`"`r`n"); Start-Sleep -Milliseconds 400
  [IO.File]::WriteAllText($cmdCfg, "mod_once_$id`r`nalias mod_once_$id `"`"`r`n"); Start-Sleep -Milliseconds 400
  [IO.File]::WriteAllText($cmdCfg, "")
}
if (Test-Path $ctl) { Remove-Item $ctl }
if ($Trace) { $env:L4D2MOD_TRACE = '1' } else { Remove-Item Env:L4D2MOD_TRACE -ErrorAction SilentlyContinue }
$split = { param($s) @($s -split '\s+' | Where-Object { $_ }) }
$args2 = @('--test', '--no-update', '--quiet') + (& $split $LauncherArgs)
if ($Documents) { $args2 += @('--documents', "`"$docs`"") }
$args2 += & $split $GameArgs
$t0 = Get-Date
$lp = Start-Process -FilePath $Launcher -ArgumentList $args2 -PassThru
Write-Host "launcher pid $($lp.Id): $args2"

# The game is our launcher's child; only that PID is ever stopped.
$game = $null
for ($i = 0; $i -lt $StartTimeout -and -not $game; $i++) {
  Start-Sleep 1
  $game = Get-CimInstance Win32_Process -Filter "Name='left4dead2.exe' AND ParentProcessId=$($lp.Id)" | Select-Object -First 1
  if ($lp.HasExited) { break }
}
if (-not $game) { Write-Host "game did not start (launcher exit $($lp.ExitCode))"; exit 4 }
$gp = Get-Process -Id $game.ProcessId
Write-Host "game pid $($gp.Id)"
$shots = @()
$hwnd = [IntPtr]::Zero
for ($i = 0; $i -lt 90 -and $hwnd -eq [IntPtr]::Zero; $i++) { Start-Sleep 1; $gp.Refresh(); $hwnd = $gp.MainWindowHandle; if ($gp.HasExited) { break } }
$tw = Get-Date
foreach ($s in 12, 22, $MenuWait, ($MenuWait + 10)) {
  $wait = $s - ((Get-Date) - $tw).TotalSeconds
  if ($wait -gt 0) { Start-Sleep -Milliseconds ([int]($wait * 1000)) }
  if ($gp.HasExited) { break }
  $gp.Refresh(); $hwnd = $gp.MainWindowHandle
  $f = "$Out\shot-$s.png"
  if ($hwnd -ne [IntPtr]::Zero -and [Win]::Shot($hwnd, $f)) { $shots += $f; Write-Host "screenshot $f (responding: $($gp.Responding))" }
  if ($StackDump) { Add-Content $ctl 'stack' }
}
foreach ($st in $Steps) {
  if ($gp.HasExited) { break }
  $sec, $cmd = $st -split '\|', 2
  Start-Sleep -Seconds ([int]$sec)
  if ($gp.HasExited) { break }
  # "hook:<line>" goes to the test hook (key/click posted to the game's own window), not the console.
  if ($cmd -like 'hook:*') { Add-Content $ctl $cmd.Substring(5); Write-Host "hook: $($cmd.Substring(5))"; continue }
  Send-EngineOnce $cmd; Write-Host "step: $cmd"
}
# Engine screenshot, then quit through the console (clean exit writes config.cfg/video.txt).
if (-not $gp.HasExited) { Send-EngineOnce 'jpeg'; Write-Host 'requested engine screenshot (jpeg)' }
if (-not $gp.HasExited) { [IO.File]::WriteAllText($cmdCfg, "quit`r`n"); Write-Host 'requested quit via console' }
if (-not $gp.WaitForExit(30000)) { Add-Content $ctl 'close'; Write-Host 'requested close via test hook' }
if (-not $gp.WaitForExit(15000)) { Write-Host "stopping own game pid $($gp.Id)"; Stop-Process -Id $gp.Id -Force; $closed = 'killed' } else { $closed = 'clean' }
$lp.WaitForExit(30000) | Out-Null
Write-Host "Steam pid after: $((Get-Process steam -ErrorAction SilentlyContinue).Id -join ',')"
Write-Host "game ended ($closed), launcher exit $($lp.ExitCode), ran $([int]((Get-Date)-$t0).TotalSeconds) s"

$after = SteamListing
$after | Set-Content "$Out\steam-after.txt"
$diff = Compare-Object $before $after
$diff | ForEach-Object { "$($_.SideIndicator) $($_.InputObject)" } | Set-Content "$Out\steam-diff.txt"
try { & reg export 'HKCU\Software\Valve\Source' "$Out\reg-after.reg" /y 2>$null | Out-Null } catch {}
if (-not (Test-Path "$Out\reg-after.reg")) { [IO.File]::WriteAllText("$Out\reg-after.reg", "") }
foreach ($f in 'launcher.log', 'redirect.log') { if (Test-Path "$root\logs\$f") { Copy-Item "$root\logs\$f" $Out -Force } }
if (Test-Path "$root\config\registry.txt") { Copy-Item "$root\config\registry.txt" $Out -Force }
if (Test-Path "$root\saves\screenshots") { Get-ChildItem "$root\saves\screenshots" -File | Where-Object { $_.LastWriteTime -gt $t0 } | Copy-Item -Destination $Out -Force }
[IO.File]::WriteAllText($cmdCfg, "")
Get-ChildItem -Recurse -File -Force $root -ErrorAction SilentlyContinue | Where-Object { $_.FullName -notmatch '\\cache\\(mod|dxvk)\\' } |
  ForEach-Object { "$($_.FullName.Substring($root.Length))|$($_.Length)" } | Set-Content "$Out\state-files.txt"
$regDiff = Compare-Object @(Get-Content "$Out\reg-before.reg" -ErrorAction SilentlyContinue | Where-Object { $_ }) @(Get-Content "$Out\reg-after.reg" -ErrorAction SilentlyContinue | Where-Object { $_ })
$regDiff | ForEach-Object { "$($_.SideIndicator) $($_.InputObject)" } | Set-Content "$Out\reg-diff.txt"
Write-Host "Registry HKCU\Software\Valve\Source changes: $(@($regDiff).Count)  (reg-diff.txt)"
if (Test-Path "$root\logs\console.log") { Copy-Item "$root\logs\console.log" $Out -Force }
Write-Host "Steam folder changes: $(@($diff).Count)  (details in steam-diff.txt)"
$consent = @(Get-Process consent -ErrorAction SilentlyContinue)
Write-Host "consent.exe (UAC prompts) open: $($consent.Count)"
if ($consent.Count) { Write-Host 'WARNING: a UAC prompt is open - stop testing and tell Peter' -ForegroundColor Red }
$diff | Select-Object -First 20 | ForEach-Object { Write-Host "  $($_.SideIndicator) $($_.InputObject)" }
