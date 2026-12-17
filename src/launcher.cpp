// ============================================================================
// HOTD Scarlet Dawn VR - one-click launcher (point the Steam shortcut here)
//
//  1. starts SteamVR if it is not running
//  2. closes leftovers of a previous (crashed) session
//  3. starts the game through JConfig (amdaemon.exe)
//  4. waits until the game is up, then injects UEVR automatically
//  5. stays alive until the game closes (so Steam shows "Playing"),
//     then cleans up the injector / loader
//
// Settings: launcher.ini next to this exe (created on first run).
// ============================================================================
#include "common.h"
#include <tlhelp32.h>
#include <shellapi.h>
#include <wbemidl.h>
#include <string>
#include <cstdio>
#include <cstdarg>
#include <vector>

static std::wstring g_dir;
static FILE* g_log = nullptr;

static void logf(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME st; GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fprintf(g_log, "\n");
    fflush(g_log);
}

static std::wstring ini_get(const std::wstring& ini, const wchar_t* key, const wchar_t* def) { return ini_read(ini, key, def); }
static int ini_int(const std::wstring& ini, const wchar_t* key, int def) {
    return (int)GetPrivateProfileIntW(L"launcher", key, def, ini.c_str());
}

static const char* DEFAULT_INI =
    "; HOTD Scarlet Dawn VR launcher settings\r\n"
    "[launcher]\r\n"
    "; the game: its JConfig loader (AMDaemon\\amdaemon.exe). Empty = look in the Game folder.\r\n"
    "; Paths may be relative to this folder. Install HOTD VR.exe fills this in.\r\n"
    "game=\r\n"
    "; game process name (no .exe)\r\n"
    "process=Hodzero-Win64-Shipping\r\n"
    "; UEVR injector\r\n"
    "injector=files\\UEVR\\UEVRInjector.exe\r\n"
    "; seconds to wait after the game window appears before injecting UEVR\r\n"
    "; (raise this if the game crashes right when VR kicks in)\r\n"
    "inject_delay=15\r\n"
    "; 1 = start SteamVR automatically if it is not running\r\n"
    "start_steamvr=1\r\n"
    "; 1 = close the UEVR injector once VR is running\r\n"
    "close_injector=1\r\n"
    "; 1 = keep the UEVR injector window hidden (feels like a native VR game)\r\n"
    "hide_injector=1\r\n";

static std::vector<DWORD> find_procs(const std::wstring& exe_name) {
    std::vector<DWORD> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{sizeof(pe)};
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name.c_str()) == 0) out.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return out;
}
static void kill_procs(const std::wstring& exe_name) {
    for (DWORD pid : find_procs(exe_name)) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (h) { TerminateProcess(h, 0); WaitForSingleObject(h, 5000); CloseHandle(h); }
    }
}

static HWND find_main_window(DWORD pid) {
    struct Ctx { DWORD pid; HWND best; LONG area; } c{pid, nullptr, 0};
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        auto c = (Ctx*)lp;
        DWORD p = 0; GetWindowThreadProcessId(h, &p);
        if (p != c->pid || !IsWindowVisible(h)) return TRUE;
        RECT r; GetWindowRect(h, &r);
        LONG a = (r.right - r.left) * (r.bottom - r.top);
        if (a > c->area) { c->area = a; c->best = h; }
        return TRUE;
    }, (LPARAM)&c);
    return c.best;
}

static void hide_windows_of(DWORD pid) {
    if (!pid) return;
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        if (p == (DWORD)lp && IsWindowVisible(h)) ShowWindow(h, SW_HIDE);
        return TRUE;
    }, (LPARAM)pid);
}

static void bring_to_front(HWND h) {
    if (!h) return;
    // tap ALT so Windows allows us to change the foreground window
    INPUT in[2]{};
    in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = VK_MENU;
    in[1].type = INPUT_KEYBOARD; in[1].ki.wVk = VK_MENU; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
}

static HANDLE start_process(const std::wstring& exe, const std::wstring& args, const std::wstring& cwd, bool hidden = false) {
    std::wstring cmd = L"\"" + exe + L"\"";
    if (!args.empty()) cmd += L" " + args;
    STARTUPINFOW si{sizeof(si)};
    if (hidden) { si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE; }
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd.c_str(), &si, &pi)) {
        logf("failed to start %ls (error %lu)", exe.c_str(), GetLastError());
        return nullptr;
    }
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

// Start a process through WMI (Win32_Process.Create). The new process is
// created by the WMI service, not by us, so Steam's overlay (which hooks our
// CreateProcess) is NOT injected into it. The arcade loader crashes when the
// overlay is inside it.
static DWORD start_process_clean(const std::wstring& exe, const std::wstring& cwd) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool co = SUCCEEDED(hr);
    CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE, nullptr);
    DWORD pid = 0;
    IWbemLocator* loc = nullptr;
    IWbemServices* svc = nullptr;
    IWbemClassObject *cls = nullptr, *inDef = nullptr, *inst = nullptr, *out = nullptr;
    do {
        if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator, (void**)&loc))) break;
        BSTR ns = SysAllocString(L"ROOT\\CIMV2");
        hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc);
        SysFreeString(ns);
        if (FAILED(hr)) break;
        CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
        BSTR clsName = SysAllocString(L"Win32_Process");
        BSTR method = SysAllocString(L"Create");
        hr = svc->GetObject(clsName, 0, nullptr, &cls, nullptr);
        if (SUCCEEDED(hr)) hr = cls->GetMethod(method, 0, &inDef, nullptr);
        if (SUCCEEDED(hr)) hr = inDef->SpawnInstance(0, &inst);
        if (SUCCEEDED(hr)) {
            std::wstring cmd = L"\"" + exe + L"\"";
            VARIANT v; VariantInit(&v);
            v.vt = VT_BSTR; v.bstrVal = SysAllocString(cmd.c_str());
            inst->Put(L"CommandLine", 0, &v, 0); VariantClear(&v);
            v.vt = VT_BSTR; v.bstrVal = SysAllocString(cwd.c_str());
            inst->Put(L"CurrentDirectory", 0, &v, 0); VariantClear(&v);
            hr = svc->ExecMethod(clsName, method, 0, nullptr, inst, &out, nullptr);
            if (SUCCEEDED(hr) && out) {
                VARIANT r; VariantInit(&r);
                VARIANT p; VariantInit(&p);
                out->Get(L"ReturnValue", 0, &r, nullptr, nullptr);
                out->Get(L"ProcessId", 0, &p, nullptr, nullptr);
                if (r.vt != VT_NULL && r.lVal == 0) pid = (DWORD)p.lVal;
                else logf("WMI Create returned %ld", r.lVal);
                VariantClear(&r); VariantClear(&p);
            }
        }
        SysFreeString(clsName); SysFreeString(method);
    } while (false);
    if (out) out->Release();
    if (inst) inst->Release();
    if (inDef) inDef->Release();
    if (cls) cls->Release();
    if (svc) svc->Release();
    if (loc) loc->Release();
    if (co) CoUninitialize();
    return pid;
}

static int count_dumps(const std::wstring& dir) {
    int n = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\SDEE\\*.dmp").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do { ++n; } while (FindNextFileW(h, &fd));
    FindClose(h);
    return n;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    g_dir = exe_dir();
    std::wstring ini = g_dir + L"\\launcher.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = _wfopen(ini.c_str(), L"wb");
        if (f) { fputs(DEFAULT_INI, f); fclose(f); }
    }
    g_log = _wfopen((g_dir + L"\\launcher.log").c_str(), L"w");

    std::wstring game = resolve(g_dir, ini_get(ini, L"game", L""));
    std::wstring proc = ini_get(ini, L"process", GAME_PROCESS);
    std::wstring injector = resolve(g_dir, ini_get(ini, L"injector", L"files\\UEVR\\UEVRInjector.exe"));
    int inject_delay = ini_int(ini, L"inject_delay", 15);
    bool start_vr = ini_int(ini, L"start_steamvr", 1) != 0;
    bool close_injector = ini_int(ini, L"close_injector", 1) != 0;
    bool hide_injector = ini_int(ini, L"hide_injector", 1) != 0;
    bool clean_start = ini_int(ini, L"no_steam_overlay", 1) != 0;

    // ---- 0. find the game, check UEVR, refresh the profile ----
    GameDirs gd;
    if (game.empty() || !exists(game)) {
        if (find_game(g_dir + L"\\Game", &gd)) { game = gd.loader; logf("game found in the Game folder: %ls", game.c_str()); }
        else {
            logf("game not found (%ls)", game.c_str());
            MessageBoxW(nullptr, L"The game was not found.\n\nRun \"Install HOTD VR.exe\" and drop your game folder on it.", APP_TITLE, MB_ICONERROR);
            return 1;
        }
    } else {
        gd.loader = game;
        gd.root = dir_of(dir_of(game));
    }
    if (!exists(injector)) {
        logf("UEVR injector not found: %ls", injector.c_str());
        MessageBoxW(nullptr, (L"UEVR was not found:\n" + injector + L"\n\nKeep the files folder next to this program.").c_str(), APP_TITLE, MB_ICONERROR);
        return 1;
    }
    if (!dotnet6_desktop_installed()) {
        logf(".NET 6 desktop runtime missing");
        if (MessageBoxW(nullptr, L"UEVR needs the Microsoft .NET 6 Desktop Runtime, which is not installed.\n\nDownload it now? (run the file, then start the game again)",
                        APP_TITLE, MB_ICONWARNING | MB_YESNO) == IDYES)
            ShellExecuteW(nullptr, L"open", DOTNET6_URL, nullptr, nullptr, SW_SHOWNORMAL);
        return 1;
    }
    {
        std::wstring files = g_dir + L"\\files", err;
        bool changed = false;
        if (exists(files + L"\\profile")) {
            if (!install_profile(files, &err, &changed)) logf("profile: %ls", err.c_str());
            else if (changed) logf("UEVR profile updated");
            if (!apply_jconfig(gd, files, &err)) logf("jconfig: %ls", err.c_str());
        }
    }
    std::wstring proc_exe = proc + L".exe";
    std::wstring game_exe_name = file_of(game);
    if (wcsstr(GetCommandLineW(), L"--check")) { // dry run: report what would start
        logf("check: game %ls", game.c_str());
        logf("check: injector %ls", injector.c_str());
        logf("check: profile %ls", profile_dir().c_str());
        return 0;
    }

    // ---- 1. SteamVR ----
    if (start_vr && find_procs(L"vrserver.exe").empty()) {
        logf("starting SteamVR");
        ShellExecuteW(nullptr, L"open", L"steam://rungameid/250820", nullptr, nullptr, SW_SHOWNORMAL);
        for (int i = 0; i < 90 && find_procs(L"vrserver.exe").empty(); ++i) Sleep(1000);
        Sleep(5000); // let the compositor settle
    }

    // ---- 2. leftovers from a crashed run ----
    if (!find_procs(proc_exe).empty() || !find_procs(game_exe_name).empty()) {
        logf("closing leftover game processes");
        kill_procs(proc_exe);
        kill_procs(game_exe_name);
        Sleep(1000);
    }
    kill_procs(L"UEVRInjector.exe");

    // ---- 3+4. start the game (without the Steam overlay) and make sure the
    //           arcade loader survives its startup; retry if it crashes ----
    std::wstring loader_dir = dir_of(game);
    HANDLE loader = nullptr;
    DWORD game_pid = 0;
    bool started = false;
    for (int attempt = 1; attempt <= 3 && !started; ++attempt) {
        if (attempt > 1) {
            logf("loader crashed - retrying (attempt %d)", attempt);
            kill_procs(proc_exe);
            kill_procs(game_exe_name);
            if (loader) { CloseHandle(loader); loader = nullptr; }
            Sleep(2000);
        }
        int dumps_before = count_dumps(loader_dir);
        logf("starting %ls", game.c_str());
        DWORD lpid = clean_start ? start_process_clean(game, loader_dir) : 0;
        if (lpid) {
            loader = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, lpid);
            logf("loader started without Steam overlay (pid %lu)", lpid);
        } else {
            if (clean_start) logf("clean start failed, falling back to normal start");
            loader = start_process(game, L"", loader_dir);
        }
        if (!loader) {
            MessageBoxW(nullptr, (L"Could not start:\n" + game + L"\n\nCheck launcher.ini").c_str(), APP_TITLE, MB_ICONERROR);
            return 1;
        }

        // wait for the game window; the loader must stay alive the whole time
        game_pid = 0;
        bool loader_died = false;
        for (int i = 0; i < 240; ++i) {
            if (WaitForSingleObject(loader, 0) == WAIT_OBJECT_0 || count_dumps(loader_dir) > dumps_before) { loader_died = true; break; }
            auto pids = find_procs(proc_exe);
            if (!pids.empty()) {
                game_pid = pids[0];
                if (find_main_window(game_pid)) break;
            }
            Sleep(500);
        }
        if (loader_died) continue;
        if (!game_pid) { logf("game process never appeared"); continue; }

        // loader crashes happen in the first seconds: watch it for a while
        if (WaitForSingleObject(loader, 8000) == WAIT_OBJECT_0 || count_dumps(loader_dir) > dumps_before) continue;
        started = true;
    }
    if (!started) {
        logf("giving up after 3 attempts");
        kill_procs(proc_exe);
        MessageBoxW(nullptr, L"The arcade loader (amdaemon) keeps crashing on start.\n\nTry turning off the Steam Overlay for this shortcut\n(Steam > Properties > General).", APP_TITLE, MB_ICONERROR);
        return 1;
    }
    HANDLE game_h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game_pid);
    logf("game is up (pid %lu), injecting UEVR in %d s", game_pid, inject_delay);

    // wait, but bail out if the game dies meanwhile
    if (game_h && WaitForSingleObject(game_h, inject_delay * 1000) == WAIT_OBJECT_0) {
        logf("game closed before injection");
        CloseHandle(game_h); CloseHandle(loader);
        return 0;
    }

    // ---- 5. inject UEVR ----
    // hidden: no UEVR window pops up, it should feel like a native VR game
    HANDLE inj = start_process(injector, L"--attach=" + proc, dir_of(injector), hide_injector);
    if (inj) logf("UEVR injector started%s", hide_injector ? " (hidden)" : "");
    for (int i = 0; i < 40; ++i) { // 8 s: keep its window hidden even if it shows itself
        if (inj && hide_injector) hide_windows_of(GetProcessId(inj));
        Sleep(200);
    }
    bring_to_front(find_main_window(game_pid));
    if (close_injector && inj) {
        for (int i = 0; i < 35; ++i) { if (hide_injector) hide_windows_of(GetProcessId(inj)); Sleep(200); }
        TerminateProcess(inj, 0);
        CloseHandle(inj);
        inj = nullptr;
        bring_to_front(find_main_window(game_pid));
    }

    // ---- 6. wait for the game to end ----
    if (game_h) WaitForSingleObject(game_h, INFINITE);
    logf("game closed, cleaning up");
    Sleep(1500);
    if (WaitForSingleObject(loader, 3000) == WAIT_TIMEOUT) TerminateProcess(loader, 0);
    if (inj) { TerminateProcess(inj, 0); CloseHandle(inj); }
    kill_procs(L"UEVRInjector.exe");
    if (game_h) CloseHandle(game_h);
    CloseHandle(loader);
    logf("done");
    return 0;
}
