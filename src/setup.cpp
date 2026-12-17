// ============================================================================
// House of the Dead: Scarlet Dawn VR - installer
//
// Drop the game folder on the window (or on this exe). It then:
//   1. finds the game (any folder above it works too)
//   2. sets JConfig's keys / mouse mode the way the VR gun expects
//   3. puts the UEVR profile + gun plugin in %APPDATA%\UnrealVRMod
//   4. writes launcher.ini, a desktop shortcut and a Steam library entry
//      (marked as a VR game)
//
// Command line:  "Install HOTD VR.exe" [game folder] [--quiet] [--no-steam] [--no-desktop]
//                "Install HOTD VR.exe" --vdf-test in.vdf out.vdf   (Steam shortcut writer test)
// ============================================================================
#include "common.h"
#include <commctrl.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdint>
#include <thread>
#include <algorithm>
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

static std::wstring g_dir;
static HWND g_wnd, g_path_edit, g_log_edit, g_install_btn, g_browse_btn, g_steam_chk, g_desk_chk, g_status;
static bool g_quiet = false, g_busy = false;
static FILE* g_logf = nullptr;
static std::wstring g_game_input;

static std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static void say(const std::wstring& line) {
    if (g_logf) { fprintf(g_logf, "%s\n", utf8(line).c_str()); fflush(g_logf); }
    if (g_log_edit) {
        std::wstring t = line + L"\r\n";
        int len = GetWindowTextLengthW(g_log_edit);
        SendMessageW(g_log_edit, EM_SETSEL, len, len);
        SendMessageW(g_log_edit, EM_REPLACESEL, FALSE, (LPARAM)t.c_str());
    }
}
static int ask(const std::wstring& text, UINT flags) {
    if (g_quiet) return IDNO;
    return MessageBoxW(g_wnd, text.c_str(), APP_TITLE, flags);
}

// ---------------------------------------------------------------------------
// Steam library entry (userdata\<id>\config\shortcuts.vdf, binary KeyValues)
// ---------------------------------------------------------------------------
struct KV {
    uint8_t type = 0;          // 0 = object, 1 = string, 2 = int32, 3 = float, 7 = uint64
    std::string name, s;       // s: string value, or raw bytes for 3 / 7
    uint32_t i = 0;
    std::vector<KV> kids;
};
static bool kv_parse(const std::string& d, size_t& p, std::vector<KV>& out) {
    while (p < d.size()) {
        uint8_t t = (uint8_t)d[p++];
        if (t == 8) return true;
        KV k; k.type = t;
        size_t e = d.find('\0', p); if (e == std::string::npos) return false;
        k.name = d.substr(p, e - p); p = e + 1;
        if (t == 0) { if (!kv_parse(d, p, k.kids)) return false; }
        else if (t == 1) { e = d.find('\0', p); if (e == std::string::npos) return false; k.s = d.substr(p, e - p); p = e + 1; }
        else if (t == 2) { if (p + 4 > d.size()) return false; memcpy(&k.i, d.data() + p, 4); p += 4; }
        else if (t == 3) { if (p + 4 > d.size()) return false; k.s = d.substr(p, 4); p += 4; }
        else if (t == 7) { if (p + 8 > d.size()) return false; k.s = d.substr(p, 8); p += 8; }
        else return false;
        out.push_back(std::move(k));
    }
    return false;
}
static void kv_write(std::string& o, const std::vector<KV>& v) {
    for (auto& k : v) {
        o += (char)k.type; o += k.name; o += '\0';
        if (k.type == 0) kv_write(o, k.kids);
        else if (k.type == 1) { o += k.s; o += '\0'; }
        else if (k.type == 2) o.append((const char*)&k.i, 4);
        else o += k.s;
    }
    o += (char)8;
}
static KV* kv_find(std::vector<KV>& v, const char* name) {
    for (auto& k : v) if (!_stricmp(k.name.c_str(), name)) return &k;
    return nullptr;
}
static void kv_set_str(std::vector<KV>& v, const char* name, const std::string& s) {
    if (KV* k = kv_find(v, name)) { k->type = 1; k->s = s; return; }
    KV k; k.type = 1; k.name = name; k.s = s; v.push_back(k);
}
static void kv_set_int(std::vector<KV>& v, const char* name, uint32_t i) {
    if (KV* k = kv_find(v, name)) { k->type = 2; k->i = i; return; }
    KV k; k.type = 2; k.name = name; k.i = i; v.push_back(k);
}
static uint32_t crc32(const std::string& s) {
    uint32_t c = 0xFFFFFFFF;
    for (unsigned char ch : s) { c ^= ch; for (int b = 0; b < 8; ++b) c = (c >> 1) ^ (0xEDB88320 & (0 - (c & 1))); }
    return ~c;
}
static std::string lower8(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

// add or update our entry in one shortcuts.vdf; returns false on a file it cannot read
static bool vdf_update(const std::wstring& in, const std::wstring& out, const std::wstring& exe, const std::wstring& icon, std::wstring* what) {
    std::string d = read_all(in);
    std::vector<KV> root;
    if (!d.empty()) {
        size_t p = 0;
        if (!kv_parse(d, p, root)) return false;
    }
    KV* sc = kv_find(root, "shortcuts");
    if (!sc) { KV k; k.type = 0; k.name = "shortcuts"; root.push_back(k); sc = &root.back(); }
    const std::string q_exe = "\"" + utf8(exe) + "\"", q_dir = "\"" + utf8(dir_of(exe)) + "\"";
    const std::string mine = lower8(utf8(file_of(exe))), old_name = "hotd_sd_vr_launcher.exe";
    KV* entry = nullptr;
    int next = 0;
    for (auto& e : sc->kids) {
        next = std::max(next, atoi(e.name.c_str()) + 1);
        KV* x = kv_find(e.kids, "exe");
        if (!x) continue;
        std::string f = x->s;
        f.erase(std::remove(f.begin(), f.end(), '"'), f.end());
        size_t sl = f.find_last_of("\\/");
        std::string fn = lower8(sl == std::string::npos ? f : f.substr(sl + 1));
        if (fn == mine || fn == old_name) { entry = &e; break; }
    }
    if (entry) {
        KV* n = kv_find(entry->kids, "appname");
        if (what) *what = L"updated \"" + wide(n ? n->s : std::string("?")) + L"\"";
    } else {
        KV k; k.type = 0; k.name = std::to_string(next);
        const std::string name = utf8(APP_TITLE);
        kv_set_int(k.kids, "appid", crc32(q_exe + name) | 0x80000000u);
        kv_set_str(k.kids, "AppName", name);
        kv_set_str(k.kids, "Exe", q_exe);
        kv_set_str(k.kids, "StartDir", q_dir);
        kv_set_str(k.kids, "icon", "");
        kv_set_str(k.kids, "ShortcutPath", "");
        kv_set_str(k.kids, "LaunchOptions", "");
        kv_set_int(k.kids, "IsHidden", 0);
        kv_set_int(k.kids, "AllowDesktopConfig", 1);
        kv_set_int(k.kids, "AllowOverlay", 1);
        kv_set_int(k.kids, "OpenVR", 1);
        kv_set_int(k.kids, "Devkit", 0);
        kv_set_str(k.kids, "DevkitGameID", "");
        kv_set_int(k.kids, "DevkitOverrideAppID", 0);
        kv_set_int(k.kids, "LastPlayTime", 0);
        kv_set_str(k.kids, "FlatpakAppID", "");
        KV tags; tags.type = 0; tags.name = "tags";
        k.kids.push_back(tags);
        sc->kids.push_back(k);
        entry = &sc->kids.back();
        if (what) *what = L"added \"" + std::wstring(APP_TITLE) + L"\"";
    }
    // keep whatever capitalisation the entry already uses
    auto key = [&](const char* lc, const char* def) { KV* x = kv_find(entry->kids, lc); return std::string(x ? x->name : def); };
    kv_set_str(entry->kids, key("exe", "Exe").c_str(), q_exe);
    kv_set_str(entry->kids, key("startdir", "StartDir").c_str(), q_dir);
    kv_set_str(entry->kids, key("icon", "icon").c_str(), "\"" + utf8(icon) + "\"");
    kv_set_int(entry->kids, key("openvr", "OpenVR").c_str(), 1);
    std::string o;
    kv_write(o, root);
    if (in == out && exists(in)) CopyFileW(in.c_str(), (in + L".before_hotdvr").c_str(), FALSE);
    return write_all(out, o);
}

static std::vector<DWORD> procs_named(const wchar_t* name) {
    std::vector<DWORD> r;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return r;
    PROCESSENTRY32W pe{sizeof(pe)};
    if (Process32FirstW(snap, &pe)) do { if (!_wcsicmp(pe.szExeFile, name)) r.push_back(pe.th32ProcessID); } while (Process32NextW(snap, &pe));
    CloseHandle(snap);
    return r;
}
static std::wstring steam_dir() {
    wchar_t buf[MAX_PATH]{};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return {};
    std::wstring s = buf;
    for (auto& c : s) if (c == L'/') c = L'\\';
    return s;
}
// the Steam account to add the game to: the one logged in now, else the one
// that logged in last (loginusers.vdf "MostRecent"), else every account that
// already has non-Steam games
static std::vector<std::wstring> steam_accounts(const std::wstring& steam) {
    std::vector<std::wstring> r;
    DWORD id = 0, sz = sizeof(id);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"ActiveUser", RRF_RT_REG_DWORD, nullptr, &id, &sz) == ERROR_SUCCESS && id)
        r.push_back(std::to_wstring(id));
    if (r.empty()) {
        std::string lu = lower8(read_all(steam + L"\\config\\loginusers.vdf"));
        size_t p = 0;
        while ((p = lu.find("\"7656", p)) != std::string::npos) {
            size_t e = lu.find('"', p + 1);
            unsigned long long id64 = _strtoui64(lu.substr(p + 1, e - p - 1).c_str(), nullptr, 10);
            size_t close = lu.find('}', e);
            std::string block = lu.substr(e, close - e);
            size_t m = block.find("\"mostrecent\"");
            if (m != std::string::npos && block.find("\"1\"", m) != std::string::npos && block.find("\"1\"", m) < m + 20) {
                r.push_back(std::to_wstring((unsigned long long)(id64 - 76561197960265728ULL)));
                break;
            }
            p = e + 1;
        }
    }
    if (!r.empty() && is_dir(steam + L"\\userdata\\" + r[0] + L"\\config")) return r;
    r.clear();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((steam + L"\\userdata\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !iswdigit(fd.cFileName[0]) || !wcscmp(fd.cFileName, L"0")) continue;
            if (exists(steam + L"\\userdata\\" + fd.cFileName + L"\\config\\shortcuts.vdf")) r.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return r;
}
static void add_to_steam(const std::wstring& launcher, const std::wstring& icon) {
    std::wstring steam = steam_dir();
    if (steam.empty() || !exists(steam + L"\\steam.exe")) { say(L"  Steam not found - skipped (use the desktop shortcut)"); return; }
    std::vector<std::wstring> files;
    for (auto& a : steam_accounts(steam)) files.push_back(steam + L"\\userdata\\" + a + L"\\config\\shortcuts.vdf");
    if (files.empty()) { say(L"  no Steam account folder found - skipped"); return; }
    bool was_running = !procs_named(L"steam.exe").empty();
    if (was_running) {
        if (ask(L"To add the game to your Steam library, Steam has to close for a moment.\n\nClose Steam now and open it again afterwards?", MB_ICONQUESTION | MB_YESNO) != IDYES) {
            say(L"  Steam is open - skipped. Run the installer again with Steam closed to add it.");
            return;
        }
        say(L"  closing Steam...");
        ShellExecuteW(nullptr, L"open", (steam + L"\\steam.exe").c_str(), L"-shutdown", steam.c_str(), SW_SHOWNORMAL);
        for (int i = 0; i < 60 && !procs_named(L"steam.exe").empty(); ++i) Sleep(500);
        if (!procs_named(L"steam.exe").empty()) { say(L"  Steam did not close - skipped"); return; }
        Sleep(1000);
    }
    for (auto& f : files) {
        std::wstring what;
        if (vdf_update(f, f, launcher, icon, &what)) say(L"  Steam library: " + what + L" (shows under VR)");
        else say(L"  could not read " + f + L" - left alone");
    }
    if (was_running) {
        say(L"  starting Steam again");
        ShellExecuteW(nullptr, L"open", (steam + L"\\steam.exe").c_str(), nullptr, steam.c_str(), SW_SHOWNORMAL);
    }
}

// ---------------------------------------------------------------------------
static bool desktop_shortcut(const std::wstring& target, const std::wstring& icon) {
    wchar_t* desk = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk))) return false;
    std::wstring lnk = std::wstring(desk) + L"\\" + APP_TITLE + L".lnk";
    CoTaskMemFree(desk);
    for (auto& c : lnk) if (c == L':' && &c != &lnk[1]) c = L'-';
    IShellLinkW* sl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&sl))) return false;
    sl->SetPath(target.c_str());
    sl->SetWorkingDirectory(dir_of(target).c_str());
    sl->SetIconLocation(icon.c_str(), 0);
    sl->SetDescription(L"Play in VR (UEVR + light-gun plugin)");
    IPersistFile* pf = nullptr;
    bool ok = SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void**)&pf)) && SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
    if (pf) pf->Release();
    sl->Release();
    return ok;
}

static void write_launcher_ini(const std::wstring& game_loader) {
    const std::wstring ini = g_dir + L"\\launcher.ini";
    std::wstring delay = exists(ini) ? ini_read(ini, L"inject_delay", L"15") : L"15";
    std::wstring svr = exists(ini) ? ini_read(ini, L"start_steamvr", L"1") : L"1";
    std::wstring body =
        L"; House of the Dead: Scarlet Dawn VR - launcher settings (written by Install HOTD VR.exe)\r\n"
        L"[launcher]\r\n"
        L"; the game's JConfig loader; paths may be relative to this folder\r\n"
        L"game=" + relative_to(g_dir, game_loader) + L"\r\n"
        L"process=Hodzero-Win64-Shipping\r\n"
        L"; praydog's UEVR\r\n"
        L"injector=files\\UEVR\\UEVRInjector.exe\r\n"
        L"; seconds to wait after the game window appears before VR starts\r\n"
        L"; (raise this if the game crashes right when VR kicks in)\r\n"
        L"inject_delay=" + delay + L"\r\n"
        L"; 1 = start SteamVR automatically\r\n"
        L"start_steamvr=" + svr + L"\r\n"
        L"; 1 = close the UEVR window once VR is running, and keep it hidden\r\n"
        L"close_injector=1\r\n"
        L"hide_injector=1\r\n";
    // UTF-16 with BOM so folder names in any language survive
    std::string raw("\xFF\xFE", 2);
    raw.append((const char*)body.data(), body.size() * 2);
    write_all(ini, raw);
}

// ---------------------------------------------------------------------------
static bool do_install(const std::wstring& input, bool steam, bool desktop) {
    say(L"");
    say(L"Looking for the game in: " + input);
    GameDirs g;
    if (input.empty() || !find_game(input, &g)) {
        say(L"  Not found. The game folder is the one with AMDaemon and Hodzero inside");
        say(L"  (any folder above it is fine too).");
        ask(L"The game was not found in that folder.\n\nPick the folder that has AMDaemon and Hodzero inside it (or any folder above it).", MB_ICONWARNING);
        return false;
    }
    say(L"  found: " + g.root);
    const std::wstring files = g_dir + L"\\files", launcher = g_dir + L"\\" + LAUNCHER_EXE;
    if (!exists(files + L"\\UEVR\\UEVRInjector.exe") || !exists(files + L"\\profile\\plugins\\hotd_gun.dll") || !exists(launcher)) {
        say(L"  The files folder or the launcher is missing next to the installer. Unzip the whole download again.");
        ask(L"Some files are missing next to the installer.\n\nUnzip the whole download again (keep the files folder next to it).", MB_ICONERROR);
        return false;
    }
    std::wstring err;
    say(L"Setting JConfig keys and mouse mode...");
    if (!apply_jconfig(g, files, &err)) { say(L"  failed: " + err); ask(L"Could not change the game's settings:\n" + err + L"\n\nIs the game folder read-only, or the game running?", MB_ICONERROR); return false; }
    say(L"  done (the game's originals are kept as *.before_vr)");
    say(L"Installing the UEVR profile and the VR gun plugin...");
    if (!install_profile(files, &err)) { say(L"  failed: " + err); ask(L"Could not install the UEVR profile:\n" + err, MB_ICONERROR); return false; }
    say(L"  " + profile_dir());
    write_launcher_ini(g.loader);
    say(L"Launcher set up: " + launcher);
    const std::wstring icon = g.root + L"\\Hodzero\\Binaries\\Win64\\Hodzero-Win64-Shipping.exe";
    if (desktop) say(desktop_shortcut(launcher, icon) ? L"Desktop shortcut made" : L"Desktop shortcut: failed (start the launcher directly)");
    if (steam) { say(L"Adding to Steam..."); add_to_steam(launcher, icon); }

    bool dotnet = dotnet6_desktop_installed();
    if (!steamvr_installed()) say(L"NOTE: SteamVR does not look installed. Install SteamVR from Steam first.");
    if (!dotnet) {
        say(L"NOTE: UEVR needs the Microsoft .NET 6 Desktop Runtime (not installed).");
        if (ask(L"One more thing: UEVR needs the free Microsoft .NET 6 Desktop Runtime, which is not installed.\n\nDownload it now? Run the downloaded file once.", MB_ICONQUESTION | MB_YESNO) == IDYES)
            ShellExecuteW(nullptr, L"open", DOTNET6_URL, nullptr, nullptr, SW_SHOWNORMAL);
    }
    say(L"");
    say(L"ALL SET! Start \"" + std::wstring(APP_TITLE) + L"\" from Steam or the desktop,");
    say(L"then put the headset on. Right hand = gun, left grip = graphics preset.");
    if (g_status) SetWindowTextW(g_status, L"Installed. Start the game from Steam or the desktop shortcut.");
    return true;
}

// ---------------------------------------------------------------------------
// window
// ---------------------------------------------------------------------------
enum { ID_BROWSE = 101, ID_INSTALL, ID_STEAM, ID_DESK };
static HFONT g_font, g_big, g_title;
static int S(int v) { static int dpi = 0; if (!dpi) { HDC dc = GetDC(nullptr); dpi = GetDeviceCaps(dc, LOGPIXELSY); ReleaseDC(nullptr, dc); } return MulDiv(v, dpi, 96); }

static void set_game(const std::wstring& p) {
    g_game_input = p;
    SetWindowTextW(g_path_edit, p.c_str());
    GameDirs g;
    bool ok = find_game(p, &g);
    SetWindowTextW(g_status, ok ? (L"Game found: " + g.root + L"   Now press INSTALL.").c_str() : L"No game found in that folder - drop the folder with AMDaemon and Hodzero inside.");
    EnableWindow(g_install_btn, ok);
}
static void start_install() {
    if (g_busy) return;
    g_busy = true;
    EnableWindow(g_install_btn, FALSE); EnableWindow(g_browse_btn, FALSE);
    bool steam = SendMessageW(g_steam_chk, BM_GETCHECK, 0, 0) == BST_CHECKED;
    bool desk = SendMessageW(g_desk_chk, BM_GETCHECK, 0, 0) == BST_CHECKED;
    std::wstring in = g_game_input;
    std::thread([in, steam, desk] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        do_install(in, steam, desk);
        CoUninitialize();
        g_busy = false;
        EnableWindow(g_install_btn, TRUE); EnableWindow(g_browse_btn, TRUE);
    }).detach();
}
static void browse() {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    DWORD o = 0; dlg->GetOptions(&o); dlg->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Pick the game folder (the one with AMDaemon and Hodzero inside)");
    if (SUCCEEDED(dlg->Show(g_wnd))) {
        IShellItem* it = nullptr;
        if (SUCCEEDED(dlg->GetResult(&it))) {
            wchar_t* p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { set_game(p); CoTaskMemFree(p); }
            it->Release();
        }
    }
    dlg->Release();
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD st, int x, int y, int cw, int ch, int id, HFONT f) {
            HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st, S(x), S(y), S(cw), S(ch), h, (HMENU)(INT_PTR)id, nullptr, nullptr);
            SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
            return c;
        };
        mk(L"STATIC", APP_TITLE, 0, 20, 14, 600, 32, 0, g_title);
        mk(L"STATIC", L"1.  Drop your game folder anywhere on this window, or press Choose folder.\n"
                      L"     (It is the folder with AMDaemon and Hodzero inside. A folder above it is fine too,\n"
                      L"      or put it in the Game folder next to this installer.)\n"
                      L"2.  Press INSTALL.\n3.  Start the game from Steam or the desktop. That's it!",
           0, 20, 54, 620, 112, 0, g_font);
        g_path_edit = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | ES_READONLY, 20, 172, 480, 26, 0, g_font);
        g_browse_btn = mk(L"BUTTON", L"Choose folder...", BS_PUSHBUTTON, 510, 171, 130, 28, ID_BROWSE, g_font);
        g_steam_chk = mk(L"BUTTON", L"Add to my Steam library (as a VR game)", BS_AUTOCHECKBOX, 20, 208, 330, 24, ID_STEAM, g_font);
        g_desk_chk = mk(L"BUTTON", L"Desktop shortcut", BS_AUTOCHECKBOX, 360, 208, 200, 24, ID_DESK, g_font);
        SendMessageW(g_steam_chk, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(g_desk_chk, BM_SETCHECK, BST_CHECKED, 0);
        g_install_btn = mk(L"BUTTON", L"INSTALL", BS_DEFPUSHBUTTON, 20, 242, 620, 44, ID_INSTALL, g_big);
        EnableWindow(g_install_btn, FALSE);
        g_status = mk(L"STATIC", L"Waiting for the game folder...", SS_LEFTNOWORDWRAP | SS_PATHELLIPSIS, 20, 294, 620, 22, 0, g_font);
        g_log_edit = mk(L"EDIT", L"", WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 20, 320, 620, 170, 0, g_font);
        DragAcceptFiles(h, TRUE);
        return 0;
    }
    case WM_DROPFILES: {
        wchar_t p[MAX_PATH * 2]{};
        DragQueryFileW((HDROP)w, 0, p, MAX_PATH * 2);
        DragFinish((HDROP)w);
        if (!g_busy) set_game(p);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(w) == ID_BROWSE) browse();
        else if (LOWORD(w) == ID_INSTALL) start_install();
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)w, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_dir = exe_dir();
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring arg_game;
    bool steam = true, desktop = true;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--quiet") g_quiet = true;
        else if (a == L"--no-steam") steam = false;
        else if (a == L"--no-desktop") desktop = false;
        else if (a == L"--vdf-test" && i + 2 < argc) {
            std::wstring what;
            bool ok = vdf_update(argv[i + 1], argv[i + 2], g_dir + L"\\" + LAUNCHER_EXE, L"C:\\game.exe", &what);
            FILE* f = _wfopen((g_dir + L"\\vdf-test.log").c_str(), L"w");
            if (f) { fprintf(f, "%s %s\n", ok ? "ok" : "FAILED", utf8(what).c_str()); fclose(f); }
            return ok ? 0 : 1;
        } else arg_game = a;
    }
    g_logf = _wfopen((g_dir + L"\\setup.log").c_str(), L"w");

    if (g_quiet) return do_install(arg_game.empty() ? g_dir + L"\\Game" : arg_game, steam, desktop) ? 0 : 1;

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    g_font = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_big = CreateFontW(-S(20), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_title = CreateFontW(-S(24), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"HOTDVRSetup";
    RegisterClassW(&wc);
    RECT r{0, 0, S(660), S(508)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    g_wnd = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, (std::wstring(APP_TITLE) + L" - Setup").c_str(), style,
                            CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    ShowWindow(g_wnd, show);

    // pre-fill: dropped on the exe > Game folder > last install
    std::wstring pre = arg_game;
    if (pre.empty() && find_game(g_dir + L"\\Game", nullptr)) pre = g_dir + L"\\Game";
    if (pre.empty() && exists(g_dir + L"\\launcher.ini")) {
        std::wstring last = resolve(g_dir, ini_read(g_dir + L"\\launcher.ini", L"game"));
        if (!last.empty() && exists(last)) pre = dir_of(dir_of(last));
    }
    if (!pre.empty()) set_game(pre);
    if (!arg_game.empty() && IsWindowEnabled(g_install_btn)) start_install(); // dropped onto the exe: just do it

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsDialogMessageW(g_wnd, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    return 0;
}
