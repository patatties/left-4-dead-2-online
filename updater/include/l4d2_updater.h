/*
 * l4d2_updater.h - public API of the Left 4 Dead 2 mod updater (AGENTS.md 6 and 6.1).
 *
 * Plain C ABI, so it can be linked from the launcher stub in any language.
 * Link updater.lib (static) plus winhttp.lib bcrypt.lib shell32.lib ole32.lib.
 *
 * The launcher calls l4d2upd_run() once, early at startup, before it builds the
 * game directory. The call never throws and never blocks longer than the network
 * timeouts (about 3 s for the release query when offline).
 */
#ifndef L4D2_UPDATER_H
#define L4D2_UPDATER_H

#include <stddef.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define L4D2UPD_API_VERSION 1

typedef enum L4d2UpdStatus {
    L4D2UPD_UP_TO_DATE = 0,   /* checked, nothing newer                                   */
    L4D2UPD_UPDATED = 1,      /* new release applied; see report.restart_required          */
    L4D2UPD_RESTARTING = 2,   /* new exe was started (relaunch); the caller MUST exit now  */
    L4D2UPD_DEFERRED = 3,     /* updates postponed by flag/config/env; nothing contacted   */
    L4D2UPD_OFFLINE = 4,      /* GitHub unreachable / timeout / rate limit; start normally */
    L4D2UPD_CHECKSUM_FAILED = 5, /* download did not match checksums.txt; nothing installed */
    L4D2UPD_ERROR = 6,        /* other failure; nothing changed, start normally            */
    L4D2UPD_SKIPPED = 7       /* run right after an update (--updated); no check done      */
} L4d2UpdStatus;

typedef enum L4d2UpdMode {
    L4D2UPD_MODE_MOD = 0,     /* mod install on disk (TwoFly mode): extract zip over the mod root */
    L4D2UPD_MODE_REPACK = 1   /* repack (6.1): only replace the mod part through L4d2UpdRepackOps */
} L4d2UpdMode;

/* Return values for L4d2UpdRepackOps callbacks. */
#define L4D2UPD_OPS_OK 0
#define L4D2UPD_OPS_FAIL 1
#define L4D2UPD_OPS_READONLY 2 /* cannot write next to the exe: updater falls back to the cache */

/*
 * Repack interface (6.1). The repack build (not part of this phase) implements these
 * callbacks on top of its own stub + parts container. The updater only downloads and
 * verifies; the repack decides how the container is rewritten.
 *
 * Container model: <name>.exe = stub (launcher/updater, our own code) + optional <name>.bin;
 * the vanilla part and the mod part are separate, individually replaceable parts. Only the
 * mod part (and the stub) ever change through an update; the vanilla part never does.
 */
typedef struct L4d2UpdRepackOps {
    size_t size;  /* sizeof(L4d2UpdRepackOps) */
    void *user;

    /* Required. Version string of the mod part currently inside the repack, e.g. "0.3.1". */
    int (*get_mod_version)(void *user, wchar_t *buf, size_t cap);

    /* Required. Replace ONLY the mod part with the verified mod package (zip) at path.
     * The implementation writes the new .exe/.bin in-place (rename running exe to .old,
     * l4d2upd_replace_file_inplace() helps) and must keep the vanilla part untouched.
     * Return L4D2UPD_OPS_OK, L4D2UPD_OPS_READONLY (not writable) or L4D2UPD_OPS_FAIL. */
    int (*replace_mod_part)(void *user, const wchar_t *mod_zip_path, const wchar_t *new_version);

    /* Optional. Lower-case hex SHA-256 of the stub part currently in the repack (65 bytes
     * buffer). With replace_stub it lets the updater pick up a new stub asset. */
    int (*get_stub_sha256)(void *user, char *hex65);

    /* Optional. Replace the stub with the verified exe at path (same rules as above).
     * Called after replace_mod_part succeeded; the stub was downloaded and verified before it. */
    int (*replace_stub)(void *user, const wchar_t *stub_exe_path, const wchar_t *new_version);
} L4d2UpdRepackOps;

typedef struct L4d2UpdOptions {
    size_t size;                    /* sizeof(L4d2UpdOptions) */
    int mode;                       /* L4d2UpdMode */
    const wchar_t *current_version; /* version of the running mod/stub, "0.1.0" (required) */
    const wchar_t *exe_path;        /* running exe; NULL = GetModuleFileName(NULL) */
    const wchar_t *install_root;    /* MODE_MOD: mod root; NULL = parent of the exe's folder
                                       (entry is launcher\left-4-dead-2.exe) */
    const wchar_t *command_line;    /* NULL = GetCommandLineW(); scanned for flags and reused for relaunch */
    int relaunch;                   /* 1: when the exe itself was replaced, start it and return RESTARTING */
    const L4d2UpdRepackOps *repack; /* required for MODE_REPACK */

    /* Overrides, mainly for tests; NULL = defaults. */
    const wchar_t *repo;            /* default "patatties/left-4-dead-2-online" */
    const wchar_t *api_base;        /* default "https://api.github.com" */
    const wchar_t *data_dir;        /* default <Documents>\My Games\Left 4 Dead 2 (SHGetKnownFolderPath) */
    const wchar_t *web_base;        /* default "https://github.com", or api_base when that is overridden */
    int timeout_ms;                 /* release query timeout (both routes together); 0 = 3000 */
    int allow_http;                 /* tests only: allow http:// api_base and download urls */
} L4d2UpdOptions;

typedef struct L4d2UpdReport {
    size_t size;                    /* set by caller: sizeof(L4d2UpdReport) */
    int status;                     /* L4d2UpdStatus */
    int restart_required;           /* 1 when new code was installed and the caller should restart */
    int used_cache_fallback;        /* 1 when the install dir was read-only: new mod lives in the cache */
    wchar_t latest_version[64];     /* newest release seen ("" if unknown) */
    wchar_t installed_version[64];  /* version now installed (new one after an update) */
    wchar_t active_mod_dir[520];    /* set when used_cache_fallback: load mod files from here */
    wchar_t message[512];           /* short human-readable summary (also in the log) */
} L4d2UpdReport;

/* The entry point. Returns report->status. Never throws. options/report must be non-NULL. */
int l4d2upd_run(const L4d2UpdOptions *options, L4d2UpdReport *report);

/* Update logic only for the cache-fallback case on later starts: if a previous run of THIS install
 * (same exe, same place) put a newer mod in the cache, copy its path to buf and return 1, else 0.
 * Repack mode compares with repack->get_mod_version, mod mode with current_version. */
int l4d2upd_active_overlay(const L4d2UpdOptions *options, wchar_t *buf, size_t cap);

/* True when "--no-update" / "-noupdate" / "--defer-updates" is present in the command line,
 * config\updater.cfg has defer_updates=1, or env L4D2_NO_UPDATE=1. */
int l4d2upd_updates_deferred(const L4d2UpdOptions *options);

/* Helper for repack ops: replace target with newfile in-place. The target is renamed to
 * target + ".old" (works for a running exe); newfile is moved onto target. On failure the
 * old file is restored. The ".old" is removed by the next l4d2upd_run (it deletes <exe>.old, <exe-base>.bin.old
 * and everything in cache\pending-cleanup.txt). Returns 1 on success, 0 on failure (GetLastError set). */
int l4d2upd_replace_file_inplace(const wchar_t *target, const wchar_t *newfile);

#ifdef __cplusplus
}
#endif
#endif
