<#
.SYNOPSIS
  Tests the launcher stub + redirect DLL WITHOUT starting Left 4 Dead 2.
  Uses a fake Steam dir, a fake Documents dir and fakegame.exe (all under build\testenv).
  Never touches the real Steam folder or the real Documents folder.
.PARAMETER Build      Build dir of launcher\build.cmd (default ..\..\build\native)
.PARAMETER Launcher   Launcher exe to test (default: <Build>\package\launcher\left-4-dead-2.exe;
                      the repack build passes its dist exe here)
#>
param([string]$Build, [string]$Launcher, [string]$TestEnv)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
if (-not $Build) { $Build = "$repo\build\native" }
if (-not $Launcher) { $Launcher = "$Build\package\launcher\left-4-dead-2.exe" }
if (-not $TestEnv) { $TestEnv = "$repo\build\testenv" }
$fake = "$Build\tests\fakegame.exe"
foreach ($f in $Launcher, $fake, "$Build\tests\fakesteam.exe") { if (-not (Test-Path $f)) { throw "missing $f (build first)" } }

if (Test-Path $TestEnv) { Remove-Item -Recurse -Force $TestEnv }
$steam = "$TestEnv\steam\Left 4 Dead 2"
$docs = "$TestEnv\Documents"
New-Item -ItemType Directory -Force "$steam\left4dead2\cfg", "$steam\left4dead2_dlc1", $docs | Out-Null
[IO.File]::WriteAllText("$steam\left4dead2.exe", 'placeholder, never started')
[IO.File]::WriteAllText("$steam\left4dead2\cfg\existing.cfg", 'orig')
[IO.File]::WriteAllText("$steam\left4dead2_dlc1\pak01_dir.vpk", 'vpk')
[IO.File]::WriteAllText("$steam\left4dead2\cfg\config_default.cfg", 'default')
function TreeHash($d) { (Get-ChildItem -Recurse -File $d | Sort-Object FullName | ForEach-Object { "$($_.FullName)|$((Get-FileHash $_.FullName).Hash)" }) -join "`n" }
$steamBefore = TreeHash $steam
$exeDirBefore = (Get-ChildItem (Split-Path $Launcher) | ForEach-Object Name) -join ","

$root = "$docs\My Games\Left 4 Dead 2"
$gamedir = "$root\cache\game\left4dead2"
$fails = 0
function Check($ok, $what) { if ($ok) { Write-Host "PASS $what" } else { Write-Host "FAIL $what" -ForegroundColor Red; $script:fails++ } }
function Run($argList) {
  $p = Start-Process -FilePath $Launcher -ArgumentList $argList -Wait -PassThru -WindowStyle Hidden
  return $p.ExitCode
}
$common = @('--test', '--quiet', '--no-update', '--steam-dir', "`"$steam`"", '--documents', "`"$docs`"", '--target', "`"$fake`"")

# 1. Full scenario
$code = Run $common
Check ($code -eq 0) "launcher + fakegame exit 0 (got $code)"
$result = "$root\logs\game\fakegame-result.txt"
if (Test-Path $result) { Get-Content $result | ForEach-Object { Write-Host "  fakegame: $_" } }
Check ((Test-Path $result) -and ((Get-Content $result -Raw) -match 'DONE failures=0')) 'fakegame self-checks all pass'
Check (Test-Path "$root\config\cfg\config.cfg") 'config.cfg -> config\cfg'
Check (-not (Test-Path "$gamedir\cfg\config.cfg")) 'no config.cfg left in the -game dir'
Check (Test-Path "$root\config\cfg\dynamic.cfg") 'GetProcAddress path redirected'
Check (Test-Path "$root\config\cfg\late.cfg") 'late-loaded DLL redirected'
Check (Test-Path "$root\saves\screenshots\shot0001.jpg") 'screenshot -> saves\screenshots'
Check (Test-Path "$root\saves\demos\test1.dem") 'demo -> saves\demos'
Check (Test-Path "$root\logs\console.log") 'console.log -> logs'
Check (Test-Path "$root\logs\crashdumps\crash_left4dead2.exe_test.mdmp") 'crash dump -> logs\crashdumps'
Check ((Get-Content -Raw "$root\cache\steam-overlay\left4dead2\cfg\existing.cfg") -eq 'orig+mod') 'copy-on-write overlay'
Check (Test-Path "$root\cache\steam-overlay\left4dead2\cfg\config.cfg") 'Steam-relative write -> overlay'
Check (Test-Path "$root\config\platform\serverbrowser.vdf") 'Steam config dir (server browser favourites) -> config\platform'
Check ((TreeHash $steam) -eq $steamBefore) 'fake Steam dir byte-identical (nothing written, moved or deleted)'
Check (Test-Path "$gamedir\gameinfo.txt") 'gameinfo.txt in -game dir'
Check (Test-Path "$root\config\launcher.ini") 'launcher.ini created'
Check (Test-Path "$root\logs\redirect.log") 'redirect.log written'
$regtxt = if (Test-Path "$root\config\registry.txt") { Get-Content -Raw "$root\config\registry.txt" } else { "" }
Check ($regtxt -match "l4d2mod_fakegame") "registry writes -> config\registry.txt"
Check (-not (Test-Path "HKCU:\Software\Valve\Source\l4d2mod_fakegame")) "real registry untouched"
Check ($null -eq (Get-ItemProperty "HKCU:\Software\Valve\Steam\Apps\550" -Name L4d2modTestCloud -ErrorAction SilentlyContinue)) "overlay key: real registry untouched"
Check ($regtxt -match "Apps\\550") "overlay key -> config\registry.txt"
$log = Get-Content -Raw "$root\logs\launcher.log"
Check ($log -match ' -insecure ') 'command line has -insecure'
Check ($log -match ' -vulkan') 'vulkan is the default renderer'
Check ($log -match '-windowed -nosound -w 1280 -h 720') 'test mode args'
$exeDir = Split-Path $Launcher
Check (((Get-ChildItem $exeDir | ForEach-Object Name) -join ",") -eq $exeDirBefore) "nothing written next to the launcher"

# 2. Refusals (fakegame must not start)
Remove-Item $result
Check ((Run ($common + '-secure')) -eq 10) '-secure refused (exit 10)'
Check ((Run ($common + @('-game', 'x'))) -eq 10) '-game override refused (exit 10)'
Check (-not (Test-Path $result)) 'fakegame not started on refusal'

# 3. DLL guard: refuses without -insecure, and with -insecure but without launcher env
$dll = "$exeDir\l4d2mod_redirect.dll"
if (-not (Test-Path $dll)) { $dll = Get-ChildItem -Recurse "$root\cache\mod" -Filter l4d2mod_redirect.dll | Select-Object -First 1 -ExpandProperty FullName }
$p = Start-Process $fake -ArgumentList @('--loadtest', "`"$dll`"") -Wait -PassThru -WindowStyle Hidden
Check ($p.ExitCode -eq 0) 'redirect DLL refuses to load without -insecure'
$p = Start-Process $fake -ArgumentList @('--loadtest', "`"$dll`"", '-insecure') -Wait -PassThru -WindowStyle Hidden
Check ($p.ExitCode -eq 0) 'redirect DLL refuses to load without launcher environment'

# 4. dx9 fallback via config
(Get-Content "$root\config\launcher.ini") -replace '^renderer=.*', 'renderer=dx9' | Set-Content "$root\config\launcher.ini"
Check ((Run ($common + '--dry-run')) -eq 0) 'dry run exit 0'
$log = Get-Content -Raw "$root\logs\launcher.log"
Check (($log -notmatch ' -vulkan') -and ($log -match 'renderer=dx9')) 'renderer=dx9 from launcher.ini drops -vulkan'

# 5. lan=1: direct connect allowed, and no sv_lan 1 (the engine would reject Radmin VPN addresses, 26.x)
Check ($log -notmatch 'sv_lan|sv_allow_lobby_connect_only') 'lan=0 (default): no LAN cvars on the command line'
Check ((Run ($common + @('--dry-run', '--lan'))) -eq 0) 'dry run --lan exit 0'
$log = Get-Content -Raw "$root\logs\launcher.log"
Check (($log -match '\+sv_allow_lobby_connect_only 0') -and ($log -notmatch '\+sv_lan')) '--lan: +sv_allow_lobby_connect_only 0 without sv_lan'

# 6. Steam client: started when it is not running, then wait for the login. A stand-in steam.exe and a test key in
#    HKCU (--test only); the real client and its registry values are not used.
if (Get-Process left4dead2 -ErrorAction SilentlyContinue) { throw 'left4dead2.exe is running; close it first' }
$sub = 'Software\l4d2mod-test-steam'; $key = "HKCU:\$sub"
$steam2 = "$TestEnv\steam2\Left 4 Dead 2"; $fakeSteam = "$TestEnv\fakesteam\steam.exe"
New-Item -ItemType Directory -Force (Split-Path $steam2), (Split-Path $fakeSteam) | Out-Null
Copy-Item -Recurse $steam $steam2
Copy-Item -Force $fake "$steam2\left4dead2.exe"; Copy-Item "$Build\tests\latedll.dll" $steam2
Copy-Item "$Build\tests\fakesteam.exe" $fakeSteam
$env:L4D2MOD_TEST_STEAM_KEY = $sub
$docs2 = "$TestEnv\Documents2"; $log2 = "$docs2\My Games\Left 4 Dead 2\logs\launcher.log"
$noTarget = @('--test', '--quiet', '--no-update', '--steam-dir', "`"$steam2`"", '--documents', "`"$docs2`"")
# Not Start-Process -Wait: that also waits for the stand-in Steam, which outlives the launcher. Fresh state per run
# (fakegame's own checks expect that).
function RunSteam($extra) {
  if (Test-Path $docs2) { Remove-Item -Recurse -Force $docs2 }
  $p = Start-Process -FilePath $Launcher -ArgumentList ($noTarget + $extra) -PassThru -WindowStyle Hidden
  [void]$p.Handle; [void]$p.WaitForExit(120000)
  return $p.ExitCode
}
function StopFakeSteam { if (Test-Path $key) { Set-ItemProperty $key FakeStop 1 -Type DWord }; Get-Process steam -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $fakeSteam } | ForEach-Object { [void]$_.WaitForExit(5000) } }
function ResetFakeSteam($loginMs, $oldUser = 0) {
  StopFakeSteam
  Remove-Item -Recurse -Force $key -ErrorAction SilentlyContinue
  New-Item -Force "$key\ActiveProcess" | Out-Null
  Set-ItemProperty $key SteamExe ($fakeSteam -replace '\\', '/')      # Steam writes forward slashes
  if ($null -ne $loginMs) { Set-ItemProperty $key FakeLoginDelay $loginMs -Type DWord }
  Set-ItemProperty "$key\ActiveProcess" pid $(if ($oldUser) { 999999 } else { 0 }) -Type DWord
  Set-ItemProperty "$key\ActiveProcess" ActiveUser $oldUser -Type DWord
}
function Starts { $v = (Get-ItemProperty $key).FakeStarts; if ($v) { $v } else { 0 } }
function LauncherLog { Get-Content -Raw $log2 }
try {
  ResetFakeSteam 1500
  foreach ($x in @(@('--target', "`"$fake`""), @('--dry-run'), @('--update-only'))) { [void](RunSteam $x) }
  Check ((Starts) -eq 0) '--target, --dry-run and --update-only do not start Steam'

  $code = RunSteam @(); $l = LauncherLog
  Check ($code -eq 0) "Steam not running: started, game runs, exit 0 (got $code)"
  Check (($l -match 'Steam not running: starting .*steam\.exe"? -silent') -and ($l -match 'Steam client running \(pid \d+\), user logged in \(waited')) 'log: start and wait'
  Check (((Starts) -eq 1) -and ((Get-ItemProperty $key).FakeCmdLine -match ' -silent$')) 'one steam.exe -silent started'
  Check ($null -ne (Get-Process steam -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $fakeSteam })) 'Steam keeps running after the game exits'

  $code = RunSteam @(); $l = LauncherLog
  Check (($code -eq 0) -and ((Starts) -eq 1) -and ($l -match 'Steam client running \(pid \d+\), user logged in\r?\n')) 'Steam running: no second start, no wait'

  ResetFakeSteam 3000 4321
  $code = RunSteam @(); $l = LauncherLog
  Check (($code -eq 0) -and ($l -match 'waited (\d+\.\d) s') -and ([double]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture) -ge 2.5)) 'old ActiveUser after a Steam crash is not taken for a login'

  $env:L4D2MOD_TEST_STEAM_TIMEOUT = '3'
  ResetFakeSteam $null
  $code = RunSteam @(); $l = LauncherLog
  Check (($code -eq 11) -and ($l -match 'no account is logged in')) "Steam started, nobody logs in: exit 11 (got $code)"
  $code = RunSteam @(); $l = LauncherLog
  Check (($code -eq 11) -and ((Starts) -eq 1) -and ($l -match 'no account logged in yet: waiting') -and ($l -match 'no account is logged in')) "Steam running, nobody logged in: exit 11, no second start (got $code)"

  $env:L4D2MOD_TEST_STEAM_TIMEOUT = '6'
  $first = Start-Process -FilePath $Launcher -ArgumentList $noTarget -PassThru -WindowStyle Hidden
  [void]$first.Handle; Start-Sleep 2
  $p = Start-Process -FilePath $Launcher -ArgumentList $noTarget -PassThru -WindowStyle Hidden
  [void]$p.Handle; [void]$p.WaitForExit(20000); $code = $p.ExitCode
  [void]$first.WaitForExit(20000)
  Check (($code -eq 10) -and ($first.ExitCode -eq 11)) "second launcher while the first waits for Steam: exit 10 (got $code, first $($first.ExitCode))"

  ResetFakeSteam $null
  Set-ItemProperty $key SteamExe "$TestEnv\gone\steam.exe"
  $code = RunSteam @(); $l = LauncherLog
  Check (($code -eq 11) -and ($l -match 'steam\.exe was not found')) "no steam.exe: exit 11 (got $code)"
} finally {
  StopFakeSteam
  Remove-Item -Recurse -Force $key -ErrorAction SilentlyContinue
  Remove-Item Env:L4D2MOD_TEST_STEAM_KEY, Env:L4D2MOD_TEST_STEAM_TIMEOUT -ErrorAction SilentlyContinue
}

Write-Host ""
if ($fails) { Write-Host "$fails test(s) FAILED" -ForegroundColor Red; exit 1 }
Write-Host 'all tests passed' -ForegroundColor Green
exit 0
