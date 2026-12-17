# Left 4 Dead 2 Online

A modernisation layer for Left 4 Dead 2, run through the TwoFly launcher.

This repository holds only our own mod files. It contains **no** game files: you need your own copy of Left 4 Dead 2 from Steam (AppID 550).

Status: v0.1.4 — modern resolutions/ultrawide, Steam lobbies and LAN work; the private repack runs the vanilla game straight from its `.bin` parts via a virtual filesystem (nothing is unpacked).

- Hooks and proxies only load when the game runs with `-insecure` (no VAC servers), which the launcher enforces.
- Settings, logs and cache are stored in `Documents\My Games\Left 4 Dead 2\`.

## Launcher settings

`Documents\My Games\Left 4 Dead 2\config\launcher.ini` is created on the first start. Edit it while the game is closed.

| Key | Default | Meaning |
|---|---|---|
| `renderer` | `vulkan` | `vulkan` (DXVK, `-vulkan`) or `dx9` (fallback) |
| `window` | `game` | `borderless`, `windowed`, `fullscreen`, or `game` (keep the in-game choice) |
| `updates` | `on` | `off` skips the update check (e.g. while testing) |
| `fps_max` | `0` | frame cap passed on every start (`+fps_max`); 0 = uncapped |
| `vpk_association` | `0` | `0`: the game never asks to register `.vpk` addon files (`+cl_ignore_vpk_assocation 1`). `1`: vanilla behaviour, the main menu runs `bin\addoninstaller.exe /register` as administrator, which shows a Windows UAC prompt. |
| `hud_safe_zone` | `16:9` | `16:9`: on screens wider than 16:9 (21:9, 32:9) the HUD (team status, weapons, health, kill feed, chat, ...) is kept inside a centred 16:9 zone instead of the screen edges. The launcher decides per start from `-w`/`-h`, then the saved resolution in `video.txt`, then the desktop. `off`: vanilla HUD. |
| `lan` | `0` | `1`: games you host are for the local network only (`+sv_lan 1`: no Steam authentication, only local class-C addresses) and others may join with `connect <your LAN IP>` in the console (`+sv_allow_lobby_connect_only 0`). Leave at `0` for playing over the internet. |
| `extra_args` | empty | extra game arguments; `-secure` and `-game` are refused |

## Launcher options

The Steam client must be running with an account that owns Left 4 Dead 2; the launcher never starts Steam itself and says so when it is missing.

| Option | Meaning |
|---|---|
| `--no-update` | skip the update check for this start |
| `--update-only` | run the update check (and install an update), then exit without starting the game |
| `--verify-vanilla` | packed builds only: re-check every game file (`cache\vanilla\` in old unpacked packs) or every `.bin` file's SHA-256 (VFS packs) and repair / report damaged ones |
| `--dry-run` | resolve everything and log the game command line, do not start |
| `--window=...`, `--renderer=...` | override `launcher.ini` for this start |
| `--lan`, `--lan=0` | override `lan` in `launcher.ini` for this start |

## Multiplayer

The game always runs with `-insecure` (no VAC). What that means:

- **Friends and lobbies work as usual.** *Play Campaign > Play With Friends > Create New Campaign Lobby*, choose **Server Type: Local Server**, then *Invite Friends* (Steam overlay) or let friends join through Steam. Your game hosts a listen server; Steam connects your friends to it, also through NAT/relay, so no port forwarding is needed. An insecure server accepts normal (secure) clients, so friends should not need this mod; a friend who runs the mod can join you as well.
- **Official and most community servers are VAC-secured and refuse you** while `-insecure` is on. In a lobby, *Official Dedicated* and *Best Available Dedicated* will not work; use *Local Server*. In the server browser only servers without the VAC shield can be joined (filter *Anti-cheat: not secure*).
- **LAN:** start with `lan=1` (or `--lan`), host a game, and let the others type `connect <host LAN IP>` in the console (enable the console under Options > Keyboard/Mouse). The *Lan* tab of the server browser lists dedicated LAN servers only; a game hosted from the menu or with `map` does not show up there.
- Steam must be running: Left 4 Dead 2 needs it for the licence, also for LAN games.
- **Firewall (repack):** the repack starts `left4dead2.exe` from `%TEMP%\Left 4 Dead 2\`, so the existing Windows Firewall rule for the Steam path does not apply. When you host on LAN or use `connect <ip>`, allow the Windows Firewall prompt for `left4dead2.exe` (or add a rule yourself). Steam lobbies use Steam's connection/relay, so they normally need no rule.
- Server-side files of a game you host (`banned_user.cfg`, `banned_ip.cfg`, `listenserver.cfg`, `server.cfg`) live in `config\cfg\`, server logs (`log on`) in `logs\game\`, the server browser's favourites and history in `config\platform\serverbrowser.vdf`. Maps and other content downloaded from servers go to `cache\game\left4dead2\`.

The launcher also accepts a game folder packed next to it (`<name>.bin`, `<name>.bin.001`, ...). That format exists only for private, local builds; such packs are never published here.

In a repack (container v2, format 2) the vanilla files are **not unpacked**: the `.bin` files hold them raw (each file wholly inside one `.bin` part) and the redirect DLL's VFS serves every file of the game root straight from the `.bin` files (`CreateFile`, `ReadFile`, `SetFilePointer`, `GetFileSize`, `GetFileInformationByHandle`, `CreateFileMapping`/`MapViewOfFile`, `GetFileAttributes`, `FindFirstFile`/`FindNextFile`, ...). The launcher extracts only the small loader subset (about 125 MB: `left4dead2.exe`, `bin\`, `left4dead2\bin\`) to `%TEMP%\Left 4 Dead 2`; that folder is removed when the game exits (and on the next start after a crash). Nothing of the vanilla game is cached in `My Games`; only state, logs, saves and the mod package live there. Older packs in the previous format (files may span `.bin` parts) still unpack once to `cache\vanilla\`.
