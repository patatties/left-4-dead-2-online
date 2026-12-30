# Left 4 Dead 2 Online

A modernisation layer for Left 4 Dead 2, run through the TwoFly launcher.

This repository holds only our own mod files. It contains **no** game files: you need your own copy of Left 4 Dead 2 from Steam (AppID 550).

Status: v0.2.1 — modern resolutions/ultrawide, Steam lobbies and LAN work; the launcher starts Steam when needed; the private repack runs the vanilla game straight from its `.bin` parts via a virtual filesystem (nothing is unpacked).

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
| `lan` | `0` | No longer needed: a game you host with `map` can be joined with `connect <your IP>` with either value (see [LAN and Radmin VPN](#lan-and-radmin-vpn)). `1` only adds `+sv_allow_lobby_connect_only 0`. Up to v0.1.4 it also set `sv_lan 1`, which refused players on Radmin VPN. |
| `extra_args` | empty | extra game arguments; `-secure` and `-game` are refused |

## Launcher options

Left 4 Dead 2 needs the Steam client, logged in with an account that owns the game. If Steam is not running, the launcher starts it in the background (`steam.exe -silent`) and starts the game as soon as you are logged in. It waits up to two minutes; if Steam asks you to log in, do that and the game follows. If Steam already runs without a login, it waits one minute. After that, or when Steam is not installed, it tells you what to do and stops with exit code 11. If Steam already runs and you are logged in, nothing extra happens. Steam stays open after the game. `--dry-run` and `--update-only` never start Steam.

| Option | Meaning |
|---|---|
| `--no-update` | skip the update check for this start |
| `--update-only` | run the update check (and install an update), then exit without starting the game |
| `--verify-vanilla` | packed builds only: re-check every game file (`cache\vanilla\` in old unpacked packs) or every `.bin` file's SHA-256 (VFS packs) and repair / report damaged ones |
| `--dry-run` | resolve everything and log the game command line, do not start |
| `--window=...`, `--renderer=...` | override `launcher.ini` for this start |
| `--lan`, `--lan=0` | override `lan` in `launcher.ini` for this start (no longer needed) |

## Multiplayer

The game always runs with `-insecure` (no VAC). What that means:

- **Friends and lobbies work as usual.** *Play Campaign > Play With Friends > Create New Campaign Lobby*, choose **Server Type: Local Server**, then *Invite Friends* (Steam overlay) or let friends join through Steam. Your game hosts a listen server; Steam connects your friends to it, also through NAT/relay, so no port forwarding is needed. An insecure server accepts normal (secure) clients, so friends should not need this mod; a friend who runs the mod can join you as well.
- **Official and most community servers are VAC-secured and refuse you** while `-insecure` is on. In a lobby, *Official Dedicated* and *Best Available Dedicated* will not work; use *Local Server*. In the server browser only servers without the VAC shield can be joined (filter *Anti-cheat: not secure*).
- **LAN and Radmin VPN:** see below.
- Every player needs Steam and their own copy of Left 4 Dead 2, also for LAN games.
- **Firewall (repack):** the repack starts `left4dead2.exe` from `%TEMP%\Left 4 Dead 2\`, so the existing Windows Firewall rule for the Steam path does not apply. When you host on LAN or Radmin VPN, allow the Windows Firewall prompt for `left4dead2.exe` (or add a rule yourself), for private and public networks: Windows usually treats a VPN adapter as public. Steam lobbies use Steam's connection/relay, so they normally need no rule.
- Server-side files of a game you host (`banned_user.cfg`, `banned_ip.cfg`, `listenserver.cfg`, `server.cfg`) live in `config\cfg\`, server logs (`log on`) in `logs\game\`, the server browser's favourites and history in `config\platform\serverbrowser.vdf`. Maps and other content downloaded from servers go to `cache\game\left4dead2\`.

### LAN and Radmin VPN

Joining by IP address works on a normal LAN and on a virtual LAN such as Radmin VPN (addresses starting with `26.`). Everyone first enables the console once: *Options > Keyboard/Mouse > Developer Console*.

1. **Host:** open the console in the main menu and type `map c1m1_hotel coop` (or another map and mode). Do not host through a lobby for this: a lobby game only lets lobby members in.
2. **Host:** give the others your IP address. On Radmin VPN that is the `26.x.x.x` address in the Radmin window; the address that `status` shows is the one of your normal network.
3. **The others:** type `connect <host IP>:27015` in the console.

- Every player uses their own Steam account. The host's game checks each player with Steam, so a second PC with the same account is refused (`STEAM validation rejected`).
- Anyone who can reach UDP port 27015 on your PC can join. To keep others out, type `sv_password <word>` in the console; the game then asks everyone who joins for it.
- **LAN without internet:** if players are refused with `No Steam logon`, the host types `sv_lan 1` before `map`. The game then skips the Steam check, but only accepts normal LAN addresses (`10.x`, `172.16.x` to `172.31.x`, `192.168.x`), not Radmin VPN.
- The *Lan* tab of the server browser lists dedicated LAN servers only; a game you host with `map` does not show up there.

The launcher also accepts a game folder packed next to it (`<name>.bin`, `<name>.bin.001`, ...). That format exists only for private, local builds; such packs are never published here.

Our own programs are signed since v0.2.1. The exe of a repack is therefore the released `left-4-dead-2-stub.exe`, byte for byte; the mod package and the reference to the `.bin` files are in `<name>.dat` next to it, and an update replaces both. An older repack gets this form by itself: the updater of v0.2.0 still writes everything into the exe, and the first start after that puts the signed starter back and moves the rest to the `.dat`. If the folder is read-only, the exe stays as it is and works as before. Release build: `tools\make-release.ps1` (signs before it packs, and refuses without a valid signature).

In a repack (container v2, format 2) the vanilla files are **not unpacked**: the `.bin` files hold them raw (each file wholly inside one `.bin` part) and the redirect DLL's VFS serves every file of the game root straight from the `.bin` files (`CreateFile`, `ReadFile`, `SetFilePointer`, `GetFileSize`, `GetFileInformationByHandle`, `CreateFileMapping`/`MapViewOfFile`, `GetFileAttributes`, `FindFirstFile`/`FindNextFile`, ...). The launcher extracts only the small loader subset (about 125 MB: `left4dead2.exe`, `bin\`, `left4dead2\bin\`) to `%TEMP%\Left 4 Dead 2`; that folder is removed when the game exits (and on the next start after a crash). Nothing of the vanilla game is cached in `My Games`; only state, logs, saves and the mod package live there. Older packs in the previous format (files may span `.bin` parts) still unpack once to `cache\vanilla\`.
