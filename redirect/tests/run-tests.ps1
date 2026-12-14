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
foreach ($f in $Launcher, $fake) { if (-not (Test-Path $f)) { throw "missing $f (build first)" } }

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

Write-Host ""
if ($fails) { Write-Host "$fails test(s) FAILED" -ForegroundColor Red; exit 1 }
Write-Host 'all tests passed' -ForegroundColor Green
exit 0
