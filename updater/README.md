# updater (AGENTS.md section 6 and 6.1)

C++17 / Win32 static library, no external dependencies (WinHTTP, BCrypt, SHGetKnownFolderPath). The launcher links `updater.lib`
and calls `l4d2upd_run()` once at startup. API: `include/l4d2_updater.h`.

Build and test (MSVC Build Tools, x64): `build.cmd test`. Output in `build\` (updater.lib, updater_host.exe, updater_tests.exe).
Tests use a local mock of the GitHub pages, the API and the asset CDN; they never touch the network, the Steam folder or the real My Games.

## What it does at start

0. Removes `cache\updater.state`, the version that v0.1.0 and v0.1.1 shared between all installs (see "Versions").
1. Cleans up `.old` files of a previous update (`<exe>.old`, `<exe>.bin.old`, `cache\pending-cleanup.txt`).
2. Stops here (no network) when: `--updated` is on the command line (we were just restarted after an update), or updates are
   deferred: `--no-update` / `-noupdate` / `--defer-updates` flag, `defer_updates=1` in `My Games\Left 4 Dead 2\config\updater.cfg`,
   or env `L4D2_NO_UPDATE=1`.
3. `GET https://github.com/patatties/left-4-dead-2-online/releases/latest` and read the redirect to `releases/tag/<tag>`
   (not followed). This is a normal web page, so the API limit of 60 requests per hour per IP address does not apply; GitHub
   leaves out drafts and prereleases here. Assets then come from `releases/download/<tag>/<asset>`. If the page answers with
   something else, the API (`api.github.com/repos/.../releases/latest`) is the fallback. 3 s timeout, and one hard deadline of
   3.5 s for both together (also for DNS). Any failure = status `OFFLINE`, the caller just starts the game; a 403 or 429 is
   logged as such, with the reset time when GitHub gives one. Only https to `github.com`, `*.github.com` and
   `*.githubusercontent.com`, checked again for every redirect.
4. Newer semver than the installed version (prereleases/drafts ignored)? Download `checksums.txt` and the mod zip into
   `My Games\Left 4 Dead 2\cache\update\<version>\`, verify SHA-256. No match, no entry or no `checksums.txt` = nothing installed.
5. Mod mode: unpack the zip to a staging folder (zip-slip safe), then in-place and transactional: every changed file is renamed to
   `<file>.old` and the new one moved on its place (works for the running exe); any failure rolls everything back.
   If the install dir is not writable, the new mod stays in `cache\overlays\<key>\<version>\` (`report.used_cache_fallback`,
   `report.active_mod_dir`; on later starts `l4d2upd_active_overlay()`).
6. If code (`.exe`/`.dll`) changed: `restart_required=1`, and with `options.relaunch` the new exe is started with `--updated`
   appended and the status is `RESTARTING` (the caller must exit at once).

Log: `logs\updater.log` (rotates at 512 KB).

## Versions

Several installs can share one `My Games` folder (mod package, repack, a copy on a stick). Each uses its **own** version: what is
compiled into the launcher (mod mode) or the version of its mod part (repack). `cache\installs\<key>.state` only adds what the exe
cannot say, for exactly one exe: `exe` (full path), `exe_sha256`, `mod_version` (release it got) and `overlay` (1 = the mod files of
that release are in `cache\overlays\<key>\<mod_version>\` because the install is read-only). `<key>` comes from the path. A moved,
copied or replaced exe does not match its record and simply counts as what it is. Records of exes that are gone from a local disk are
removed.

v0.1.0 and v0.1.1 kept one `mod_version` for everything in `cache\updater.state` and used the highest of that and their own version,
so one updated install stopped the others from updating. Newer versions never write that file and delete it at every start.

**For other programs (TwoFly):** read `ProductVersion` from the version resource of the exe (drop `+...`), nothing else. It is the
version of the mod in that exe, also after an update and also for a repack: the launcher rewrites the version resource whenever it
replaces the mod part or the stub. Do not read `cache\updater.state`. Only a read-only install keeps its old version in the exe while
it already plays a newer mod from the cache.

## Repack variant (6.1)

`options.mode = L4D2UPD_MODE_REPACK` plus `L4d2UpdRepackOps`. The updater only queries, downloads and verifies; the repack
implements `get_mod_version` and `replace_mod_part(zip, version)` on its stub+parts container (use `l4d2upd_replace_file_inplace`
for the exe/bin swap). Only the mod part is replaced; the vanilla part is never touched. `L4D2UPD_OPS_READONLY` makes the updater
unpack the mod to the cache overlay of this install instead. Optional `get_stub_sha256` + `replace_stub`: a new stub asset
(`left-4-dead-2-stub.exe`) is applied when its checksum differs from the running stub's. Both downloads are verified before anything
is replaced. The repack keeps its own icon; the stub of a release has the icon of the mod launcher.

## Release assets the updater expects (release-agent)

| Asset | Content |
|---|---|
| `left-4-dead-2-mod-<semver>.zip` | The mod package; paths relative to the mod root (contains `launcher/left-4-dead-2.exe`, `display/...`, `twofly.json`, ...). `<semver>` equals the tag without `v`. Forward-slash paths, deflate or stored, no zip64, no encryption, each file < 256 MiB. |
| `checksums.txt` | `sha256sum` format, one line per asset: `<64 hex>  <asset name>`. Must contain the mod zip (and the stub if present). |
| `left-4-dead-2-stub.exe` | The launcher, for repacks. Always add it when the launcher changed: without it an installed repack keeps its old launcher and updater. |
| `twofly.json` | Updated manifest. |

Tag: `vMAJOR.MINOR.PATCH`. Never put vanilla files or a repack exe/bin in a release.
