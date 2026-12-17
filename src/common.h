// ============================================================================
// Shared by the installer and the launcher: where things are, and how the
// game / UEVR profile get set up.
//
// Install folder layout (the unzipped release):
//   Install HOTD VR.exe        the installer
//   HOTD Scarlet Dawn VR.exe   the launcher (Steam / desktop shortcut point here)
//   launcher.ini               written by the installer
//   Game\                      optional: put the game folder in here
//   files\UEVR\                praydog's UEVR (injector + backend)
//   files\profile\             UEVR profile for the game + the gun plugin
//   files\jconfig\             JConfig key / mouse settings the plugin expects
// ============================================================================
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <string>
#include <vector>
#include <functional>

static const wchar_t* GAME_PROCESS = L"Hodzero-Win64-Shipping";
static const wchar_t* LAUNCHER_EXE = L"HOTD Scarlet Dawn VR.exe";
static const wchar_t* APP_TITLE = L"House of the Dead: Scarlet Dawn VR";

static std::wstring dir_of(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}
static std::wstring file_of(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}
static bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
static bool is_dir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::wstring exe_dir() {
    wchar_t self[MAX_PATH]{};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    return dir_of(self);
}
static std::wstring full_path(const std::wstring& p) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetFullPathNameW(p.c_str(), MAX_PATH * 2, buf, nullptr);
    return n ? std::wstring(buf) : p;
}
// a path in launcher.ini may be relative to the install folder
static std::wstring resolve(const std::wstring& base, const std::wstring& p) {
    if (p.empty()) return p;
    if (p.size() > 1 && (p[1] == L':' || (p[0] == L'\\' && p[1] == L'\\'))) return p;
    return full_path(base + L"\\" + p);
}
// shorten to a path relative to base when it lies inside it
static std::wstring relative_to(const std::wstring& base, const std::wstring& p) {
    std::wstring b = base;
    if (!b.empty() && b.back() != L'\\') b += L'\\';
    if (p.size() > b.size() && _wcsnicmp(p.c_str(), b.c_str(), b.size()) == 0) return p.substr(b.size());
    return p;
}

static bool make_dirs(const std::wstring& p) {
    if (p.empty() || is_dir(p)) return true;
    make_dirs(dir_of(p));
    return CreateDirectoryW(p.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}
static void clear_readonly(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(p.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
}
static void set_readonly(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES) SetFileAttributesW(p.c_str(), a | FILE_ATTRIBUTE_READONLY);
}
static std::string read_all(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string s;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    s.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    if (!s.empty()) ReadFile(h, &s[0], (DWORD)s.size(), &got, nullptr);
    CloseHandle(h);
    s.resize(got);
    return s;
}
static bool write_all(const std::wstring& p, const std::string& s) {
    clear_readonly(p);
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = s.empty() || (WriteFile(h, s.data(), (DWORD)s.size(), &put, nullptr) && put == s.size());
    CloseHandle(h);
    return ok;
}
// copy only when the content differs; true = file is now in place
static bool sync_file(const std::wstring& from, const std::wstring& to, bool* changed = nullptr) {
    std::string a = read_all(from);
    if (a.empty() && !exists(from)) return false;
    if (exists(to) && read_all(to) == a) return true;
    make_dirs(dir_of(to));
    bool ok = write_all(to, a);
    if (ok && changed) *changed = true;
    return ok;
}

// ---- the game ----
struct GameDirs {
    std::wstring root;      // folder with AMDaemon\ and Hodzero\ (the "WindowsNoEditor" folder)
    std::wstring loader;    // AMDaemon\amdaemon.exe (JConfig)
};
static bool check_game_root(const std::wstring& d, GameDirs* out) {
    std::wstring loader = d + L"\\AMDaemon\\amdaemon.exe";
    std::wstring game = d + L"\\Hodzero\\Binaries\\Win64\\Hodzero-Win64-Shipping.exe";
    if (!exists(loader) || !exists(game)) return false;
    if (out) { out->root = d; out->loader = loader; }
    return true;
}
// find the game below a folder (people drop all kinds of parent folders)
static bool find_game(const std::wstring& start, GameDirs* out, int depth = 5) {
    std::wstring d = start;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    if (!is_dir(d)) {
        // a file was dropped (e.g. amdaemon.exe or the game exe): walk up from it
        std::wstring p = dir_of(d);
        for (int i = 0; i < 5 && p.size() > 3; ++i, p = dir_of(p))
            if (check_game_root(p, out)) return true;
        return false;
    }
    if (check_game_root(d, out)) return true;
    if (depth <= 0) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<std::wstring> subs;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        // skip the big content folders, the game is never inside them
        if (!_wcsicmp(fd.cFileName, L"Content") || !_wcsicmp(fd.cFileName, L"Engine") || !_wcsicmp(fd.cFileName, L"Saved")) continue;
        subs.push_back(d + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (auto& s : subs) if (find_game(s, out, depth - 1)) return true;
    return false;
}

// JConfig settings the plugin relies on: keys 1/2/3/Z/X/C/V/arrows, mouse via the
// Windows API (follows the cursor the plugin sets), native cursor hidden.
// The game's own files are kept once as *.before_vr.
static bool apply_jconfig(const GameDirs& g, const std::wstring& files, std::wstring* err) {
    const wchar_t* names[] = {L"monitor_input.bin", L"monitor_misc.bin"};
    std::wstring am = dir_of(g.loader);
    for (auto n : names) {
        std::wstring dst = am + L"\\" + n, src = files + L"\\jconfig\\" + n;
        if (exists(dst) && !exists(dst + L".before_vr")) CopyFileW(dst.c_str(), (dst + L".before_vr").c_str(), TRUE);
        if (!sync_file(src, dst)) { if (err) *err = L"could not write " + dst; return false; }
    }
    return true;
}

// ---- UEVR profile (%APPDATA%\UnrealVRMod\Hodzero-Win64-Shipping) ----
static std::wstring profile_dir() {
    wchar_t* p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) r = p;
    CoTaskMemFree(p);
    return r + L"\\UnrealVRMod\\" + GAME_PROCESS;
}
// copy the profile; hotd_gun.ini is only written when there is none yet (keeps
// your own settings). The binding files are made read-only so UEVR does not put
// its own defaults back.
static bool install_profile(const std::wstring& files, std::wstring* err, bool* changed = nullptr) {
    const std::wstring src = files + L"\\profile", dst = profile_dir();
    if (!make_dirs(dst + L"\\plugins")) { if (err) *err = L"could not create " + dst; return false; }
    const wchar_t* ro[] = {L"actions.json", L"bindings_frame_controller.json", L"bindings_oculus_touch.json",
                           L"bindings_knuckles.json", L"bindings_vive_controller.json"};
    const wchar_t* rw[] = {L"binding_rift.json", L"binding_vive.json", L"plugins\\hotd_gun.dll"};
    for (auto n : ro) {
        if (!sync_file(src + L"\\" + n, dst + L"\\" + n, changed)) { if (err) *err = std::wstring(L"could not write ") + n; return false; }
        set_readonly(dst + L"\\" + n);
    }
    for (auto n : rw)
        if (!sync_file(src + L"\\" + n, dst + L"\\" + n, changed)) { if (err) *err = std::wstring(L"could not write ") + n; return false; }
    // UEVR settings: only the first time (UEVR rewrites this file itself)
    if (!exists(dst + L"\\config.txt")) sync_file(src + L"\\config.txt", dst + L"\\config.txt", changed);
    if (!exists(dst + L"\\plugins\\hotd_gun.ini")) sync_file(src + L"\\plugins\\hotd_gun.ini", dst + L"\\plugins\\hotd_gun.ini", changed);
    return true;
}

// UEVR's injector is a .NET 6 desktop app
static bool dotnet6_desktop_installed() {
    wchar_t pf[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH)) wcscpy_s(pf, L"C:\\Program Files");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((std::wstring(pf) + L"\\dotnet\\shared\\Microsoft.WindowsDesktop.App\\6.*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    FindClose(h);
    return true;
}
static const wchar_t* DOTNET6_URL = L"https://aka.ms/dotnet/6.0/windowsdesktop-runtime-win-x64.exe";

static bool steamvr_installed() {
    wchar_t* p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) r = p;
    CoTaskMemFree(p);
    return exists(r + L"\\openvr\\openvrpaths.vrpath");
}

static std::wstring ini_read(const std::wstring& ini, const wchar_t* key, const wchar_t* def = L"") {
    wchar_t buf[2048]{};
    GetPrivateProfileStringW(L"launcher", key, def, buf, 2048, ini.c_str());
    return buf;
}
