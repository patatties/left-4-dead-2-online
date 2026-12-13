// Small test host: runs the updater like the launcher would. For manual/CI runs against a mock server.
//   updater_host.exe --current 0.1.0 [--api-base http://127.0.0.1:8080 --allow-http]
//                    [--data-dir D] [--root R] [--exe E] [--relaunch] [--no-update] [--timeout-ms N]
#include "../include/l4d2_updater.h"
#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <string>

int wmain(int argc, wchar_t **argv) {
    L4d2UpdOptions o = {};
    o.size = sizeof o;
    o.current_version = L"0.1.0";
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t * { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--current") o.current_version = next();
        else if (a == L"--api-base") o.api_base = next();
        else if (a == L"--repo") o.repo = next();
        else if (a == L"--data-dir") o.data_dir = next();
        else if (a == L"--root") o.install_root = next();
        else if (a == L"--exe") o.exe_path = next();
        else if (a == L"--timeout-ms") o.timeout_ms = _wtoi(next());
        else if (a == L"--allow-http") o.allow_http = 1;
        else if (a == L"--relaunch") o.relaunch = 1;
    }
    L4d2UpdReport r = {};
    r.size = sizeof r;
    int st = l4d2upd_run(&o, &r);
    wprintf(L"status=%d restart_required=%d cache_fallback=%d latest=%ls installed=%ls\nmessage=%ls\n", st,
            r.restart_required, r.used_cache_fallback, r.latest_version, r.installed_version, r.message);
    if (st == L4D2UPD_RESTARTING) return 0;
    return 0; // the host never fails: like the launcher it just continues
}
