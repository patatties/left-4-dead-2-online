# display layer (resolution, framerate, version label)

Own files only. No Valve files are stored here. Nothing is ever written into the Steam folder.

| File | Purpose |
|---|---|
| `tools/Build-DisplayOverlay.ps1` | Builds the overlay game dir from the vanilla install (read-only) |
| `ui/mainmenu.version-label.fragment.res` | Our label control, patched into the vanilla main menu at build time |
| `gameinfo.template.txt` | Own gameinfo: our dir first, then vanilla paths by absolute path |
| `cfg/mod_display_defaults.cfg` | First-run defaults (`fps_max 0`, `mat_vsync 0`, `fov_desired 90`) |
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
   there): add `-w <W> -h <H> -freq <Hz>` (primary monitor), `-forcenovsync` and `+exec mod_display_defaults.cfg`.
   Once the engine has written `config\cfg\video.txt`, the launcher sets `setting.mat_vsync "0"` in it one time
   (`mat_vsync` is not a console variable in this build). Players can change it again in Video options.
4. Environment for the game process: `__COMPAT_LAYER=HighDpiAware` (the exe has no DPI manifest), `DXVK_CONFIG_FILE`
   (`<OutDir>\dxvk.conf`), `DXVK_STATE_CACHE_PATH` (`My Games\...\cache\dxvk`), `DXVK_LOG_PATH` (`My Games\...\logs\dxvk`).
5. Window mode from `launch_args_optional` (`launcher.ini` window=borderless|windowed|fullscreen|game); `-vulkan` is the
   default renderer (`renderer=dx9` falls back).
