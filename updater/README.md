# updater (AGENTS.md section 6 and 6.1)

C++17 / Win32 static library, no external dependencies (WinHTTP, BCrypt, SHGetKnownFolderPath). The launcher links `updater.lib`
and calls `l4d2upd_run()` once at startup. API: `include/l4d2_updater.h`.

Build and test (MSVC Build Tools, x64): `build.cmd test`. Output in `build\` (updater.lib, updater_host.exe, updater_tests.exe).
Tests use a local mock of the GitHub API and the asset CDN; they never touch the network, the Steam folder or the real My Games.

## What it does at start

1. Cleans up `.old` files of a previous update (`<exe>.old`, `<exe>.bin.old`, `cache\pending-cleanup.txt`).
2. Stops here (no network) when: `--updated` is on the command line (we were just restarted after an update), or updates are
   deferred: `--no-update` / `-noupdate` / `--defer-updates` flag, `defer_updates=1` in `My Games\Left 4 Dead 2\config\updater.cfg`,
   or env `L4D2_NO_UPDATE=1`.
3. `GET https://api.github.com/repos/patatties/left-4-dead-2-online/releases/latest`, 3 s timeout (hard deadline 3.5 s, also for DNS).
   Any failure (offline, timeout, HTTP 403/5xx, rate limit) = status `OFFLINE`, the caller just starts the game.
4. Newer semver than the installed version (prereleases/drafts ignored)? Download `checksums.txt` and the mod zip into
   `My Games\Left 4 Dead 2\cache\update\<version>\`, verify SHA-256. No match, no entry or no `checksums.txt` = nothing installed.
5. Mod mode: unpack the zip to a staging folder (zip-slip safe), then in-place and transactional: every changed file is renamed to
   `<file>.old` and the new one moved on its place (works for the running exe); any failure rolls everything back.
   If the install dir is not writable, the new mod stays in `cache\mod-overlay\` (`report.used_cache_fallback`,
   `report.active_mod_dir`; on later starts `l4d2upd_active_overlay()`).
6. If code (`.exe`/`.dll`) changed: `restart_required=1`, and with `options.relaunch` the new exe is started with `--updated`
   appended and the status is `RESTARTING` (the caller must exit at once).

State: `cache\updater.state` (installed mod version, overlay dir). Log: `logs\updater.log` (rotates at 512 KB).

## Repack variant (6.1)

`options.mode = L4D2UPD_MODE_REPACK` plus `L4d2UpdRepackOps`. The updater only queries, downloads and verifies; the repack
implements `get_mod_version` and `replace_mod_part(zip, version)` on its stub+parts container (use `l4d2upd_replace_file_inplace`
for the exe/bin swap). Only the mod part is replaced; the vanilla part is never touched. `L4D2UPD_OPS_READONLY` makes the updater
unpack the mod to `cache\mod-overlay\` instead. Optional `get_stub_sha256` + `replace_stub`: a new stub asset
(`left-4-dead-2-stub.exe`) is applied when its checksum differs from the running stub's.

## Release assets the updater expects (release-agent)

| Asset | Content |
|---|---|
| `left-4-dead-2-mod-<semver>.zip` | The mod package; paths relative to the mod root (contains `launcher/left-4-dead-2.exe`, `display/...`, `twofly.json`, ...). `<semver>` equals the tag without `v`. Forward-slash paths, deflate or stored, no zip64, no encryption, each file < 256 MiB. |
| `checksums.txt` | `sha256sum` format, one line per asset: `<64 hex>  <asset name>`. Must contain the mod zip (and the stub if present). |
| `left-4-dead-2-stub.exe` | Optional; new repack stub only (repack mode). |
| `twofly.json` | Updated manifest. |

Tag: `vMAJOR.MINOR.PATCH`. Never put vanilla files or a repack exe/bin in a release.
