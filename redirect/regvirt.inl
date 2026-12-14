// Included by redirect.cpp (inside its anonymous namespace).
//
// 1. Registry virtualisation: HKCU\Software\Valve\Source and everything below it lives in
//    <state>\config\registry.txt instead of the real registry. All other keys pass through.
// 2. -game fix for launcher.dll (build 26770911): see H_GetModuleFileNameA_Launcher.

// ---------------------------------------------------------------- registry store
struct RegVal { std::wstring name; DWORD type = REG_NONE; std::vector<BYTE> data; };  // strings: UTF-16 + NUL
struct RegKey { std::wstring path; std::vector<RegVal> vals; };
struct VKey { std::wstring path; HKEY real = nullptr; };   // a fake HKEY points to one of these (pointer | 1)
// Overlay key: HKCU\Software\Valve\Steam\Apps\<appid> (engine: "Cloud" = Steam Cloud choice).
// Reads: virtual value first, then the real key (Steam's own Installed/Running values).
// Writes: virtual only. Subkeys of it are not virtualised.
std::wstring g_overlayKey;

CRITICAL_SECTION g_regLock;
std::vector<RegKey> g_reg;            // small: a handful of keys
std::vector<VKey*> g_vkeys;
const wchar_t* kRegRoot = L"Software\\Valve\\Source";
std::wstring g_regFile;
bool g_regReady = false;

ORIG_FN(RegOpenKeyExA) ORIG_FN(RegOpenKeyExW) ORIG_FN(RegCreateKeyExA) ORIG_FN(RegCreateKeyExW)
ORIG_FN(RegOpenKeyA) ORIG_FN(RegOpenKeyW) ORIG_FN(RegCreateKeyA) ORIG_FN(RegCreateKeyW)
ORIG_FN(RegQueryValueExA) ORIG_FN(RegQueryValueExW) ORIG_FN(RegSetValueExA) ORIG_FN(RegSetValueExW)
ORIG_FN(RegDeleteValueA) ORIG_FN(RegDeleteValueW) ORIG_FN(RegDeleteKeyA) ORIG_FN(RegDeleteKeyW)
ORIG_FN(RegCloseKey) ORIG_FN(RegEnumValueA) ORIG_FN(RegEnumValueW) ORIG_FN(RegEnumKeyExA) ORIG_FN(RegEnumKeyExW)
ORIG_FN(RegQueryInfoKeyA) ORIG_FN(RegQueryInfoKeyW) ORIG_FN(RegFlushKey)
ORIG_FN(GetModuleFileNameA)

bool IsVKey(HKEY h) {
    if (((ULONG_PTR)h & 3) != 1) return false;
    VKey* v = (VKey*)((ULONG_PTR)h & ~(ULONG_PTR)3);
    for (auto* k : g_vkeys) if (k == v) return true;
    return false;
}
VKey* AsVKey(HKEY h) { return (VKey*)((ULONG_PTR)h & ~(ULONG_PTR)3); }

std::wstring TrimSlashes(std::wstring s) {
    while (!s.empty() && s.front() == L'\\') s.erase(0, 1);
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    return s;
}
// Full virtual path for (hKey, subKey), or "" if the key is not in the virtual subtree.
std::wstring VirtualPath(HKEY h, const wchar_t* sub) {
    std::wstring base;
    if (h == HKEY_CURRENT_USER) base = L"";
    else if (IsVKey(h)) base = AsVKey(h)->path;
    else return L"";
    std::wstring s = TrimSlashes(sub ? sub : L"");
    std::wstring full = TrimSlashes(base.empty() ? s : (s.empty() ? base : base + L"\\" + s));
    if (!g_overlayKey.empty() && l4d2mod::EqualsI(full, g_overlayKey.c_str())) return full;
    std::wstring root = kRegRoot;
    if (l4d2mod::EqualsI(full, root.c_str())) return full;
    if (full.size() > root.size() && full[root.size()] == L'\\' && StartsWithI(full, root)) return full;
    return L"";
}
RegKey* FindKey(const std::wstring& path) {
    for (auto& k : g_reg) if (l4d2mod::EqualsI(k.path, path.c_str())) return &k;
    return nullptr;
}
bool KeyExists(const std::wstring& path) {
    if (FindKey(path)) return true;
    std::wstring pre = path + L"\\";
    for (auto& k : g_reg) if (StartsWithI(k.path, pre)) return true;   // parent of a stored key
    return l4d2mod::EqualsI(path, kRegRoot);
}
RegKey& MakeKey(const std::wstring& path) {
    if (RegKey* k = FindKey(path)) return *k;
    g_reg.push_back(RegKey{ path, {} });
    return g_reg.back();
}
RegVal* FindVal(RegKey& k, const wchar_t* name) {
    std::wstring n = name ? name : L"";
    for (auto& v : k.vals) if (l4d2mod::EqualsI(v.name, n.c_str())) return &v;
    return nullptr;
}
HKEY NewVKey(const std::wstring& path) {
    VKey* v = new VKey{ path };
    g_vkeys.push_back(v);
    return (HKEY)((ULONG_PTR)v | 1);
}

bool IsStringType(DWORD t) { return t == REG_SZ || t == REG_EXPAND_SZ || t == REG_MULTI_SZ; }

void SaveRegistry() {
    std::string out = "; Left 4 Dead 2 Online - virtual registry for HKCU\\Software\\Valve\\Source (written by the game)\r\n";
    for (auto& k : g_reg) {
        out += "[" + ToUtf8(k.path) + "]\r\n";
        for (auto& v : k.vals) {
            out += "\"" + ToUtf8(v.name) + "\"=";
            char hdr[32];
            if (v.type == REG_DWORD && v.data.size() == 4) {
                sprintf_s(hdr, "dword:%08lx", *(const DWORD*)v.data.data());
                out += hdr;
            } else {
                sprintf_s(hdr, "hex(%lx):", v.type);
                out += hdr;
                for (BYTE b : v.data) { char x[3]; sprintf_s(x, "%02x", b); out += x; }
            }
            out += "\r\n";
        }
    }
    std::wstring tmp = g_regFile + L".tmp";
    HANDLE h = o_CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w; WriteFile(h, out.data(), (DWORD)out.size(), &w, nullptr);
    CloseHandle(h);
    o_MoveFileExW(tmp.c_str(), g_regFile.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void LoadRegistry() {
    HANDLE h = o_CreateFileW(g_regFile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::string text; char buf[8192]; DWORD got;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got) text.append(buf, got);
    CloseHandle(h);
    RegKey* cur = nullptr;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        pos = e == std::string::npos ? text.size() : e + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == ';') continue;
        if (line[0] == '[' && line.back() == ']') { cur = &MakeKey(FromUtf8(line.substr(1, line.size() - 2))); continue; }
        if (!cur || line[0] != '"') continue;
        size_t q = line.find("\"=", 1);
        if (q == std::string::npos) continue;
        RegVal v; v.name = FromUtf8(line.substr(1, q - 1));
        std::string val = line.substr(q + 2);
        if (val.rfind("dword:", 0) == 0) {
            DWORD d = strtoul(val.c_str() + 6, nullptr, 16);
            v.type = REG_DWORD; v.data.assign((BYTE*)&d, (BYTE*)&d + 4);
        } else if (val.rfind("hex(", 0) == 0) {
            size_t c = val.find("):");
            if (c == std::string::npos) continue;
            v.type = strtoul(val.c_str() + 4, nullptr, 16);
            for (size_t i = c + 2; i + 1 < val.size(); i += 2) v.data.push_back((BYTE)strtoul(val.substr(i, 2).c_str(), nullptr, 16));
        } else continue;
        cur->vals.push_back(v);
    }
}

// ---- A/W helpers
std::wstring AtoW(LPCSTR s) { std::wstring w; if (s) ToWide(s, w); return w; }
std::vector<BYTE> StrDataAtoW(const BYTE* d, DWORD cb) {
    std::string s((const char*)d, cb);
    while (!s.empty() && s.back() == 0) s.pop_back();
    std::wstring w = AtoW(s.c_str());
    std::vector<BYTE> out((const BYTE*)w.c_str(), (const BYTE*)(w.c_str() + w.size() + 1));
    return out;
}
std::vector<BYTE> StrDataWtoA(const std::vector<BYTE>& d) {
    std::wstring w((const wchar_t*)d.data(), d.size() / sizeof(wchar_t));
    while (!w.empty() && w.back() == 0) w.pop_back();
    UINT cp = CP_ACP;
    int n = WideCharToMultiByte(cp, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::vector<BYTE> out(n > 0 ? n : 1, 0);
    if (n > 0) WideCharToMultiByte(cp, 0, w.c_str(), -1, (char*)out.data(), n, nullptr, nullptr);
    return out;
}

LSTATUS VOpen(const std::wstring& path, bool create, PHKEY out, LPDWORD disp) {
    HKEY real = nullptr;
    bool overlay = !g_overlayKey.empty() && l4d2mod::EqualsI(path, g_overlayKey.c_str());
    if (overlay && o_RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &real) != ERROR_SUCCESS) real = nullptr;
    EnterCriticalSection(&g_regLock);
    bool existed = KeyExists(path) || real;
    if (!existed && !create) { LeaveCriticalSection(&g_regLock); return ERROR_FILE_NOT_FOUND; }
    if (create) MakeKey(path);
    if (out) { *out = NewVKey(path); AsVKey(*out)->real = real; real = nullptr; }
    if (real) o_RegCloseKey(real);
    if (disp) *disp = existed ? REG_OPENED_EXISTING_KEY : REG_CREATED_NEW_KEY;
    if (create && !existed) SaveRegistry();
    LeaveCriticalSection(&g_regLock);
    Log(L"registry %s %s (virtual)", create ? L"create" : L"open", path.c_str());
    return ERROR_SUCCESS;
}

LSTATUS VQuery(HKEY h, const wchar_t* name, LPDWORD type, LPBYTE data, LPDWORD cb, bool ansi) {
    if (g_trace) Log(L"trace registry query %s\\%s", AsVKey(h)->path.c_str(), name ? name : L"");
    EnterCriticalSection(&g_regLock);
    RegKey* k = FindKey(AsVKey(h)->path);
    RegVal* v = k ? FindVal(*k, name) : nullptr;
    if (!v) {
        HKEY real = AsVKey(h)->real;
        LeaveCriticalSection(&g_regLock);
        if (!real) return ERROR_FILE_NOT_FOUND;
        if (ansi) { std::string a = ToUtf8(name ? name : L""); return o_RegQueryValueExA(real, a.c_str(), nullptr, type, data, cb); }
        return o_RegQueryValueExW(real, name, nullptr, type, data, cb);
    }
    std::vector<BYTE> d = (ansi && IsStringType(v->type)) ? StrDataWtoA(v->data) : v->data;
    if (type) *type = v->type;
    LSTATUS r = ERROR_SUCCESS;
    if (data) {
        if (!cb || *cb < d.size()) r = ERROR_MORE_DATA;
        else memcpy(data, d.data(), d.size());
    }
    if (cb) *cb = (DWORD)d.size();
    LeaveCriticalSection(&g_regLock);
    return r;
}

LSTATUS VSet(HKEY h, const wchar_t* name, DWORD type, const BYTE* data, DWORD cb, bool ansi) {
    EnterCriticalSection(&g_regLock);
    RegKey& k = MakeKey(AsVKey(h)->path);
    RegVal* v = FindVal(k, name);
    if (!v) { k.vals.push_back(RegVal{ name ? name : L"" }); v = &k.vals.back(); }
    v->type = type;
    if (ansi && IsStringType(type)) v->data = StrDataAtoW(data, cb);
    else v->data.assign(data, data + cb);
    SaveRegistry();
    LeaveCriticalSection(&g_regLock);
    Log(L"registry set %s\\%s (virtual)", AsVKey(h)->path.c_str(), name ? name : L"");
    return ERROR_SUCCESS;
}

LSTATUS VDeleteValue(HKEY h, const wchar_t* name) {
    EnterCriticalSection(&g_regLock);
    LSTATUS r = ERROR_FILE_NOT_FOUND;
    if (RegKey* k = FindKey(AsVKey(h)->path)) {
        for (size_t i = 0; i < k->vals.size(); ++i)
            if (l4d2mod::EqualsI(k->vals[i].name, name ? name : L"")) { k->vals.erase(k->vals.begin() + i); r = ERROR_SUCCESS; SaveRegistry(); break; }
    }
    LeaveCriticalSection(&g_regLock);
    return r;
}

LSTATUS VDeleteKey(const std::wstring& path) {
    EnterCriticalSection(&g_regLock);
    LSTATUS r = ERROR_FILE_NOT_FOUND;
    for (size_t i = 0; i < g_reg.size(); ++i)
        if (l4d2mod::EqualsI(g_reg[i].path, path.c_str())) { g_reg.erase(g_reg.begin() + i); r = ERROR_SUCCESS; SaveRegistry(); break; }
    LeaveCriticalSection(&g_regLock);
    return r;
}

// ---- hooks
LSTATUS APIENTRY H_RegOpenKeyExW(HKEY h, LPCWSTR sub, DWORD o, REGSAM s, PHKEY out) {
    std::wstring p = g_regReady ? VirtualPath(h, sub) : L"";
    return p.empty() ? o_RegOpenKeyExW(h, sub, o, s, out) : VOpen(p, false, out, nullptr);
}
LSTATUS APIENTRY H_RegOpenKeyExA(HKEY h, LPCSTR sub, DWORD o, REGSAM s, PHKEY out) {
    std::wstring p = g_regReady ? VirtualPath(h, AtoW(sub).c_str()) : L"";
    return p.empty() ? o_RegOpenKeyExA(h, sub, o, s, out) : VOpen(p, false, out, nullptr);
}
LSTATUS APIENTRY H_RegOpenKeyW(HKEY h, LPCWSTR sub, PHKEY out) {
    std::wstring p = g_regReady ? VirtualPath(h, sub) : L"";
    return p.empty() ? o_RegOpenKeyW(h, sub, out) : VOpen(p, false, out, nullptr);
}
LSTATUS APIENTRY H_RegOpenKeyA(HKEY h, LPCSTR sub, PHKEY out) {
    std::wstring p = g_regReady ? VirtualPath(h, AtoW(sub).c_str()) : L"";
    return p.empty() ? o_RegOpenKeyA(h, sub, out) : VOpen(p, false, out, nullptr);
}
LSTATUS APIENTRY H_RegCreateKeyExW(HKEY h, LPCWSTR sub, DWORD r, LPWSTR c, DWORD o, REGSAM s, const LPSECURITY_ATTRIBUTES sa, PHKEY out, LPDWORD d) {
    std::wstring p = g_regReady ? VirtualPath(h, sub) : L"";
    return p.empty() ? o_RegCreateKeyExW(h, sub, r, c, o, s, sa, out, d) : VOpen(p, true, out, d);
}
LSTATUS APIENTRY H_RegCreateKeyExA(HKEY h, LPCSTR sub, DWORD r, LPSTR c, DWORD o, REGSAM s, const LPSECURITY_ATTRIBUTES sa, PHKEY out, LPDWORD d) {
    std::wstring p = g_regReady ? VirtualPath(h, AtoW(sub).c_str()) : L"";
    return p.empty() ? o_RegCreateKeyExA(h, sub, r, c, o, s, sa, out, d) : VOpen(p, true, out, d);
}
LSTATUS APIENTRY H_RegCreateKeyW(HKEY h, LPCWSTR sub, PHKEY out) {
    std::wstring p = g_regReady ? VirtualPath(h, sub) : L"";
    return p.empty() ? o_RegCreateKeyW(h, sub, out) : VOpen(p, true, out, nullptr);
}
LSTATUS APIENTRY H_RegCreateKeyA(HKEY h, LPCSTR sub, PHKEY out) {
    std::wstring p = g_regReady ? VirtualPath(h, AtoW(sub).c_str()) : L"";
    return p.empty() ? o_RegCreateKeyA(h, sub, out) : VOpen(p, true, out, nullptr);
}
LSTATUS APIENTRY H_RegQueryValueExW(HKEY h, LPCWSTR n, LPDWORD r, LPDWORD t, LPBYTE d, LPDWORD cb) {
    return IsVKey(h) ? VQuery(h, n, t, d, cb, false) : o_RegQueryValueExW(h, n, r, t, d, cb);
}
LSTATUS APIENTRY H_RegQueryValueExA(HKEY h, LPCSTR n, LPDWORD r, LPDWORD t, LPBYTE d, LPDWORD cb) {
    return IsVKey(h) ? VQuery(h, AtoW(n).c_str(), t, d, cb, true) : o_RegQueryValueExA(h, n, r, t, d, cb);
}
LSTATUS APIENTRY H_RegSetValueExW(HKEY h, LPCWSTR n, DWORD r, DWORD t, const BYTE* d, DWORD cb) {
    return IsVKey(h) ? VSet(h, n, t, d, cb, false) : o_RegSetValueExW(h, n, r, t, d, cb);
}
LSTATUS APIENTRY H_RegSetValueExA(HKEY h, LPCSTR n, DWORD r, DWORD t, const BYTE* d, DWORD cb) {
    return IsVKey(h) ? VSet(h, AtoW(n).c_str(), t, d, cb, true) : o_RegSetValueExA(h, n, r, t, d, cb);
}
LSTATUS APIENTRY H_RegDeleteValueW(HKEY h, LPCWSTR n) { return IsVKey(h) ? VDeleteValue(h, n) : o_RegDeleteValueW(h, n); }
LSTATUS APIENTRY H_RegDeleteValueA(HKEY h, LPCSTR n) { return IsVKey(h) ? VDeleteValue(h, AtoW(n).c_str()) : o_RegDeleteValueA(h, n); }
LSTATUS APIENTRY H_RegDeleteKeyW(HKEY h, LPCWSTR sub) {
    std::wstring p = g_regReady ? VirtualPath(h, sub) : L"";
    return p.empty() ? o_RegDeleteKeyW(h, sub) : VDeleteKey(p);
}
LSTATUS APIENTRY H_RegDeleteKeyA(HKEY h, LPCSTR sub) {
    std::wstring p = g_regReady ? VirtualPath(h, AtoW(sub).c_str()) : L"";
    return p.empty() ? o_RegDeleteKeyA(h, sub) : VDeleteKey(p);
}
LSTATUS APIENTRY H_RegCloseKey(HKEY h) {
    if (!IsVKey(h)) return o_RegCloseKey(h);
    EnterCriticalSection(&g_regLock);
    VKey* v = AsVKey(h);
    for (size_t i = 0; i < g_vkeys.size(); ++i) if (g_vkeys[i] == v) { g_vkeys.erase(g_vkeys.begin() + i); if (v->real) o_RegCloseKey(v->real); delete v; break; }
    LeaveCriticalSection(&g_regLock);
    return ERROR_SUCCESS;
}
LSTATUS APIENTRY H_RegFlushKey(HKEY h) { return IsVKey(h) ? ERROR_SUCCESS : o_RegFlushKey(h); }

// Enumeration of virtual keys: values are enumerable, subkeys are reported as none.
LSTATUS VEnumValue(HKEY h, DWORD i, std::wstring& name, DWORD& type, std::vector<BYTE>& data) {
    if (g_trace) Log(L"trace registry enumvalue %s #%lu", AsVKey(h)->path.c_str(), i);
    EnterCriticalSection(&g_regLock);
    RegKey* k = FindKey(AsVKey(h)->path);
    LSTATUS r = ERROR_NO_MORE_ITEMS;
    if (k && i < k->vals.size()) { name = k->vals[i].name; type = k->vals[i].type; data = k->vals[i].data; r = ERROR_SUCCESS; }
    LeaveCriticalSection(&g_regLock);
    return r;
}
LSTATUS APIENTRY H_RegEnumValueW(HKEY h, DWORD i, LPWSTR n, LPDWORD nc, LPDWORD r, LPDWORD t, LPBYTE d, LPDWORD cb) {
    if (!IsVKey(h)) return o_RegEnumValueW(h, i, n, nc, r, t, d, cb);
    std::wstring name; DWORD type; std::vector<BYTE> data;
    LSTATUS s = VEnumValue(h, i, name, type, data);
    if (s) return s;
    if (!nc || *nc <= name.size()) { if (nc) *nc = (DWORD)name.size() + 1; return ERROR_MORE_DATA; }
    wcscpy_s(n, *nc, name.c_str()); *nc = (DWORD)name.size();
    if (t) *t = type;
    if (d) { if (!cb || *cb < data.size()) { if (cb) *cb = (DWORD)data.size(); return ERROR_MORE_DATA; } memcpy(d, data.data(), data.size()); }
    if (cb) *cb = (DWORD)data.size();
    return ERROR_SUCCESS;
}
LSTATUS APIENTRY H_RegEnumValueA(HKEY h, DWORD i, LPSTR n, LPDWORD nc, LPDWORD r, LPDWORD t, LPBYTE d, LPDWORD cb) {
    if (!IsVKey(h)) return o_RegEnumValueA(h, i, n, nc, r, t, d, cb);
    std::wstring name; DWORD type; std::vector<BYTE> data;
    LSTATUS s = VEnumValue(h, i, name, type, data);
    if (s) return s;
    std::string an = ToUtf8(name);
    if (IsStringType(type)) data = StrDataWtoA(data);
    if (!nc || *nc <= an.size()) { if (nc) *nc = (DWORD)an.size() + 1; return ERROR_MORE_DATA; }
    strcpy_s(n, *nc, an.c_str()); *nc = (DWORD)an.size();
    if (t) *t = type;
    if (d) { if (!cb || *cb < data.size()) { if (cb) *cb = (DWORD)data.size(); return ERROR_MORE_DATA; } memcpy(d, data.data(), data.size()); }
    if (cb) *cb = (DWORD)data.size();
    return ERROR_SUCCESS;
}
LSTATUS APIENTRY H_RegEnumKeyExW(HKEY h, DWORD i, LPWSTR n, LPDWORD nc, LPDWORD r, LPWSTR c, LPDWORD cc, PFILETIME ft) {
    if (IsVKey(h)) { if (g_trace) Log(L"trace registry enumkey %s #%lu", AsVKey(h)->path.c_str(), i); return ERROR_NO_MORE_ITEMS; }
    return o_RegEnumKeyExW(h, i, n, nc, r, c, cc, ft);
}
LSTATUS APIENTRY H_RegEnumKeyExA(HKEY h, DWORD i, LPSTR n, LPDWORD nc, LPDWORD r, LPSTR c, LPDWORD cc, PFILETIME ft) {
    if (IsVKey(h)) { if (g_trace) Log(L"trace registry enumkey %s #%lu", AsVKey(h)->path.c_str(), i); return ERROR_NO_MORE_ITEMS; }
    return o_RegEnumKeyExA(h, i, n, nc, r, c, cc, ft);
}
LSTATUS VInfo(HKEY h, LPDWORD sub, LPDWORD vals, LPDWORD maxName, LPDWORD maxData) {
    if (g_trace) Log(L"trace registry queryinfo %s", AsVKey(h)->path.c_str());
    EnterCriticalSection(&g_regLock);
    RegKey* k = FindKey(AsVKey(h)->path);
    DWORD nv = 0, mn = 0, md = 0;
    if (k) for (auto& v : k->vals) { ++nv; mn = std::max<DWORD>(mn, (DWORD)v.name.size()); md = std::max<DWORD>(md, (DWORD)v.data.size()); }
    LeaveCriticalSection(&g_regLock);
    if (sub) *sub = 0;
    if (vals) *vals = nv;
    if (maxName) *maxName = mn;
    if (maxData) *maxData = md;
    return ERROR_SUCCESS;
}
LSTATUS APIENTRY H_RegQueryInfoKeyW(HKEY h, LPWSTR c, LPDWORD cc, LPDWORD r, LPDWORD sk, LPDWORD msk, LPDWORD mc, LPDWORD v, LPDWORD mvn, LPDWORD mvd, LPDWORD sd, PFILETIME ft) {
    if (!IsVKey(h)) return o_RegQueryInfoKeyW(h, c, cc, r, sk, msk, mc, v, mvn, mvd, sd, ft);
    if (cc) *cc = 0; if (msk) *msk = 0; if (mc) *mc = 0; if (sd) *sd = 0; if (ft) GetSystemTimeAsFileTime(ft);
    return VInfo(h, sk, v, mvn, mvd);
}
LSTATUS APIENTRY H_RegQueryInfoKeyA(HKEY h, LPSTR c, LPDWORD cc, LPDWORD r, LPDWORD sk, LPDWORD msk, LPDWORD mc, LPDWORD v, LPDWORD mvn, LPDWORD mvd, LPDWORD sd, PFILETIME ft) {
    if (!IsVKey(h)) return o_RegQueryInfoKeyA(h, c, cc, r, sk, msk, mc, v, mvn, mvd, sd, ft);
    if (cc) *cc = 0; if (msk) *msk = 0; if (mc) *mc = 0; if (sd) *sd = 0; if (ft) GetSystemTimeAsFileTime(ft);
    return VInfo(h, sk, v, mvn, mvd);
}

// ---------------------------------------------------------------- -game fix (launcher.dll)
// bin\launcher.dll derives the game name from the exe file name (GetModuleFileNameA(NULL) +
// _splitpath -> "left4dead2") and, unless that name is "hl2", replaces any -game on the command
// line with "-game left4dead2". That is why our -game was ignored.
// Fix: for that ONE call site only (verified by its opcode bytes), report the exe as "hl2.exe".
// The launcher then keeps our -game. Every other caller sees the real path.
HMODULE g_launcherDll = nullptr;
DWORD g_launcherNameCallRva = 0;   // return address RVA of the name call, 0 = not verified

bool VerifyLauncherNameSite(HMODULE mod) {
    // build 26770911: 10002858: FF 15 <GetModuleHandleA> 50 FF 15 <GetModuleFileNameA> 85 C0
    const DWORD rva = 0x2858;
    const BYTE* p = (const BYTE*)mod + rva;
    __try {
        if (p[0] == 0xFF && p[1] == 0x15 && p[6] == 0x50 && p[7] == 0xFF && p[8] == 0x15 && p[13] == 0x85 && p[14] == 0xC0) {
            g_launcherNameCallRva = rva + 13;   // return address of the GetModuleFileNameA call
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

DWORD WINAPI H_GetModuleFileNameA_Launcher(HMODULE m, LPSTR buf, DWORD size) {
    DWORD n = o_GetModuleFileNameA(m, buf, size);
    ULONG_PTR ret = (ULONG_PTR)_ReturnAddress();
    if (g_launcherDll && g_launcherNameCallRva && ret == (ULONG_PTR)g_launcherDll + g_launcherNameCallRva &&
        (m == nullptr || m == GetModuleHandleW(nullptr)) && n && n < size) {
        char* slash = strrchr(buf, '\\');
        size_t dir = slash ? (size_t)(slash - buf + 1) : 0;
        if (dir + 8 < size) {
            strcpy_s(buf + dir, size - dir, "hl2.exe");
            n = (DWORD)strlen(buf);
            static LONG once = 0;
            if (InterlockedExchange(&once, 1) == 0) Log(L"-game fix: launcher.dll game-name lookup answered with hl2.exe; -game from the command line is kept");
        }
    }
    return n;
}

// Called from PatchModule for every module: patches launcher.dll's GetModuleFileNameA import.
void PatchLauncherDll(HMODULE mod) {
    if (g_launcherDll) return;
    static const bool disabled = GetEnvironmentVariableW(L"L4D2MOD_NO_GAMEFIX", nullptr, 0) != 0;   // diagnostics only
    if (disabled) return;
    wchar_t path[MAX_PATH * 2];
    if (!GetModuleFileNameW(mod, path, MAX_PATH * 2)) return;
    std::wstring want = g.steamdir + L"bin\\launcher.dll";
    if (!l4d2mod::EqualsI(path, want.c_str())) return;
    g_launcherDll = mod;
    if (!VerifyLauncherNameSite(mod)) {
        Log(L"-game fix: launcher.dll layout not recognised (other build?); -game will be overridden by the game");
        return;
    }
    BYTE* base = (BYTE*)mod;
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (!IsKernelImport((const char*)(base + imp->Name)) || !imp->OriginalFirstThunk) continue;
        auto iat = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        auto names = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        for (size_t i = 0; iat[i].u1.Function; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names[i].u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, "GetModuleFileNameA") != 0) continue;
            DWORD old;
            if (VirtualProtect(&iat[i].u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                iat[i].u1.Function = (decltype(iat[i].u1.Function))(ULONG_PTR)&H_GetModuleFileNameA_Launcher;
                VirtualProtect(&iat[i].u1.Function, sizeof(void*), old, &old);
                Log(L"-game fix: launcher.dll GetModuleFileNameA hooked (call site rva %lx)", g_launcherNameCallRva);
            }
        }
    }
}
