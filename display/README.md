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

## What the launcher does

1. `powershell -File tools\Build-DisplayOverlay.ps1 -Vanilla "<steam>\Left 4 Dead 2" -OutDir "<Documents>\My Games\Left 4 Dead 2\gamedir" [-Release]`
   at every start (cheap, idempotent). Exit code 2 = no version label possible, still start the game.
   The label text is `mod v<version>[-dev]+<commit>` (release builds: `mod v<version>`).
2. Start `left4dead2.exe` directly (Steam must be running) with
   `-insecure -game "<OutDir>" -novid`. Never start without `-insecure` while hooks or overrides are present.
3. First run only (no `config.cfg` in `<OutDir>\cfg`): add `-w <W> -h <H> -freq <Hz>` for the primary monitor's native mode and `+exec mod_display_defaults.cfg`.
   The engine then remembers the player's choices (video.txt / config.cfg) in the write path, which is `<OutDir>` because it is the first search path.
4. Environment for the game process: `__COMPAT_LAYER=HighDpiAware` (the exe has no DPI manifest), `DXVK_CONFIG_FILE`, `DXVK_STATE_CACHE_PATH`, `DXVK_LOG_PATH` (cache and logs into `My Games`).
5. Window mode: `-windowed -noborder` (borderless), `-windowed`, or `-fullscreen`; the in-game menu also offers these.
