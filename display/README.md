# display layer (resolution, framerate, version label)

Own files only. No Valve files are stored here. Nothing is ever written into the Steam folder.

| File | Purpose |
|---|---|
| `tools/Build-DisplayOverlay.ps1` | Builds the overlay game dir from the vanilla install (read-only) |
| `ui/mainmenu.version-label.fragment.res` | Our label control, patched into the vanilla main menu at build time |
| `gameinfo.template.txt` | Own gameinfo: our dir first, then vanilla paths by absolute path |
| `cfg/mod_display_defaults.cfg` | First-run defaults (`fov_desired 90`; fps and vsync are handled by the launcher) |
| `dxvk.conf` | DXVK options for `-vulkan` |
| `display.json` | Machine-readable summary of what the launcher passes |

## What the launcher does (mod\launcher, see work\notes\fase2-opslag.md)

1. `powershell -File tools\Build-DisplayOverlay.ps1 -Vanilla "<steam>\Left 4 Dead 2" -OutDir "<Documents>\My Games\Left 4 Dead 2\cache\game\left4dead2" -ModVersion <x.y.z> -Hash <commit> [-Release]`
   at every start (cheap, idempotent). Exit code 2 = no version label possible; gameinfo.txt, the cfg files and dxvk.conf
   are still written, and the game still starts. The label text is `mod v<version>[-dev]+<commit>` (release: `mod v<version>`).
   The last folder name must stay `left4dead2`: the engine uses it as the mod name.
2. Start `left4dead2.exe` directly (Steam must be running) with `-insecure -game "<OutDir>" -novid +fps_max <n>` and the
   redirect layer injected. Without that layer `-game` is ignored: `bin\launcher.dll` replaces it with the exe name.
   `fps_max` is not saved in config.cfg, so it is passed on every start (`launcher.ini`, default 0 = uncapped).
   The launcher also passes `+cl_ignore_vpk_assocation 1` unless `launcher.ini` has `vpk_association=1` (see the main README).
3. First run only (no `config.cfg` in `My Games\Left 4 Dead 2\config\cfg\`; the redirect layer moves the game's `cfg\`
   there): add `-w <W> -h <H> -freq <Hz>` (primary monitor) and `+exec mod_display_defaults.cfg`.
   vsync: `mat_vsync` is not a console variable in this build; it is `setting.mat_vsync` in `video.txt`, which the engine
   only writes when the player saves Video options. Until `config\cfg\video.txt` exists the launcher adds `-forcenovsync`;
   after that the player's own choice applies.
4b. The version label is written into `<OutDir>\pak01_dir.vpk` (not as a loose file): this engine branch reads VPK
   content before loose files, so a loose `resource\ui\l4d360ui\mainmenu.res` would never be used.
4c. With `-HudSafeZone` (the launcher passes it when `hud_safe_zone=16:9` and the screen is wider than 16:9) the
   same VPK also holds `scripts/hudlayout.res`, derived from the vanilla file at start: elements anchored to the
   left (`xpos N`) or right (`rN`) edge are re-anchored to the centre (`c-(427-N)` / `c(427-N)`, 427 = half of
   a 16:9 screen in proportional units) and full-width panels (`wide fN`) become `853-N` wide. Full-screen
   effects (wide 640) and centred elements stay. No Valve text in the repo.
4. Environment for the game process: `__COMPAT_LAYER=HighDpiAware` (the exe has no DPI manifest), `DXVK_CONFIG_FILE`
   (`<OutDir>\dxvk.conf`), `DXVK_STATE_CACHE_PATH` (`My Games\...\cache\dxvk`), `DXVK_LOG_PATH` (`My Games\...\logs\dxvk`).
5. Window mode from `launch_args_optional` (`launcher.ini` window=borderless|windowed|fullscreen|game); `-vulkan` is the
   default renderer (`renderer=dx9` falls back).
