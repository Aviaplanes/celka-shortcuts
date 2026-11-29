#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <cwchar>
#include <map>
#include <iterator>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#endif

namespace {

constexpr UINT WM_TRAY   = WM_APP + 1;
constexpr UINT WM_ACTION = WM_APP + 2;   
constexpr UINT WM_OP_END = WM_APP + 3;  
constexpr UINT_PTR TIMER_ID = 1;
constexpr wchar_t APP_NAME[]  = L"celkas";
constexpr wchar_t RUN_KEY[]   = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr BYTE    MASK_VK     = 0xE8;  

enum Action { ACT_TERMINAL, ACT_CLOSE, ACT_BROWSER, ACT_GRAB, ACT_RESIZE, ACT_DISCORD, ACT_FULLSCREEN, ACT_NONE = -1 };
enum class Op { None, Grab, Resize };

HWND  g_hwnd = nullptr;
HHOOK g_hook = nullptr;
UINT  g_msgTaskbarCreated = 0;
bool  g_swallowed[256] = {};

Op    g_op = Op::None;
HWND  g_target = nullptr;
POINT g_startPt{};
RECT  g_startRect{};
POINT g_grabOff{};
bool  g_left = false, g_top = false;
struct FsState { LONG_PTR style, exStyle; RECT rect; bool zoomed; };
std::map<HWND, FsState> g_fs;   // окна, которые сейчас в фуллскрине

int ActionForVk(DWORD vk) {
    switch (vk) {
        case 'T': return ACT_TERMINAL;
        case 'Q': return ACT_CLOSE;
        case 'W': return ACT_BROWSER;
        case 'Z': return ACT_GRAB;
        case 'X': return ACT_RESIZE;
        case 'D': return ACT_DISCORD;
        case 'F': return ACT_FULLSCREEN;
    }
    return ACT_NONE;
}

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
bool WinHeld()  { return KeyDown(VK_LWIN) || KeyDown(VK_RWIN); }
bool ModsHeld() { return KeyDown(VK_SHIFT) || KeyDown(VK_CONTROL) || KeyDown(VK_MENU); }

bool Shell(const wchar_t* file, const wchar_t* params = nullptr) {
    return (INT_PTR)ShellExecuteW(nullptr, L"open", file, params, nullptr, SW_SHOWNORMAL) > 32;
}

void MaskStartMenu() {
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = MASK_VK;
    in[1].type = INPUT_KEYBOARD; in[1].ki.wVk = MASK_VK; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

// Окно под курсором (ховер, не фокус)
HWND WindowUnderCursor() {
    POINT pt;
    if (!GetCursorPos(&pt)) return nullptr;
    HWND h = WindowFromPoint(pt);
    if (!h) return nullptr;
    h = GetAncestor(h, GA_ROOT);
    if (!h || h == g_hwnd || h == GetDesktopWindow() || h == GetShellWindow()) return nullptr;
    if (!IsWindowVisible(h)) return nullptr;

    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") ||
        !wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd"))
        return nullptr;
    return h;
}

void OpenTerminal() {
    if (!Shell(L"wt.exe") && !Shell(L"powershell.exe")) Shell(L"cmd.exe");
}

void OpenBrowser() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = (DWORD)(sizeof(buf) / sizeof(buf[0]));
    if (SUCCEEDED(AssocQueryStringW(ASSOCF_NONE, ASSOCSTR_EXECUTABLE, L"https", L"open", buf, &n)) && buf[0]) {
        if (Shell(buf)) return;
    }
    Shell(L"https://www.google.com");
}

void OpenDiscord() {
    wchar_t local[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
        wchar_t upd[MAX_PATH * 2];
        swprintf(upd, sizeof(upd) / sizeof(upd[0]), L"%s\\Discord\\Update.exe", local);
        if (PathFileExistsW(upd) && Shell(upd, L"--processStart Discord.exe")) return;
    }
    Shell(L"discord://");
}

void CloseWindowUnderCursor() {
    if (HWND w = WindowUnderCursor()) PostMessageW(w, WM_CLOSE, 0, 0);
}

void ToggleFullscreen() {
    // чистим записи про закрытые окна
    for (auto it = g_fs.begin(); it != g_fs.end();)
        it = IsWindow(it->first) ? std::next(it) : g_fs.erase(it);

    HWND w = WindowUnderCursor();
    if (!w) return;
    if (g_op != Op::None && g_target == w) { KillTimer(g_hwnd, TIMER_ID); g_op = Op::None; g_target = nullptr; }

    auto it = g_fs.find(w);
    if (it != g_fs.end()) {                       // выход из фуллскрина
        const FsState s = it->second;
        g_fs.erase(it);
        SetWindowLongPtrW(w, GWL_STYLE, s.style);
        SetWindowLongPtrW(w, GWL_EXSTYLE, s.exStyle);
        SetWindowPos(w, nullptr, s.rect.left, s.rect.top,
                     s.rect.right - s.rect.left, s.rect.bottom - s.rect.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        if (s.zoomed) ShowWindow(w, SW_MAXIMIZE);
        return;
    }

    // вход в фуллскрин
    FsState s{};
    s.zoomed = IsZoomed(w) != FALSE;
    if (s.zoomed) ShowWindow(w, SW_RESTORE);      // запоминаем нормальный размер
    GetWindowRect(w, &s.rect);
    s.style   = GetWindowLongPtrW(w, GWL_STYLE);
    s.exStyle = GetWindowLongPtrW(w, GWL_EXSTYLE);

    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) return;

    g_fs[w] = s;
    SetWindowLongPtrW(w, GWL_STYLE, s.style & ~(LONG_PTR)(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU |
                                                          WS_MINIMIZEBOX | WS_MAXIMIZEBOX));
    SetWindowLongPtrW(w, GWL_EXSTYLE, s.exStyle & ~(LONG_PTR)(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE |
                                                              WS_EX_STATICEDGE | WS_EX_WINDOWEDGE));
    SetWindowPos(w, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                 mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    SetForegroundWindow(w);                       // чтобы панель задач спряталась
}

void EndOp() {
    if (g_op != Op::None) KillTimer(g_hwnd, TIMER_ID);
    g_op = Op::None;
    g_target = nullptr;
}

void BeginOp(Op op) {
    EndOp();
    HWND w = WindowUnderCursor();
    if (!w) return;
    if (g_fs.count(w)) return;
    if (op == Op::Resize && !(GetWindowLongW(w, GWL_STYLE) & WS_THICKFRAME)) return;

    if (IsZoomed(w)) ShowWindow(w, SW_RESTORE);

    POINT pt; GetCursorPos(&pt);
    RECT r; GetWindowRect(w, &r);

    g_target = w; g_startPt = pt; g_startRect = r;

    if (op == Op::Grab) {
        if (PtInRect(&r, pt)) {
            g_grabOff = { pt.x - r.left, pt.y - r.top };
        } else { // после restore курсор мог оказаться вне окна
            g_grabOff = { (r.right - r.left) / 2, std::min<LONG>(20, (r.bottom - r.top) / 2) };
        }
    } else {
        g_left = pt.x < (r.left + r.right) / 2;
        g_top  = pt.y < (r.top + r.bottom) / 2;
    }
    g_op = op;
    SetTimer(g_hwnd, TIMER_ID, 8, nullptr);
}

void Tick() {
    if (g_op == Op::None) return;
    if (!WinHeld() || !IsWindow(g_target)) { EndOp(); return; }

    POINT pt; GetCursorPos(&pt);
    const UINT common = SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS;

    if (g_op == Op::Grab) {
        SetWindowPos(g_target, nullptr, pt.x - g_grabOff.x, pt.y - g_grabOff.y, 0, 0, common | SWP_NOSIZE);
    } else {
        constexpr LONG MIN_W = 160, MIN_H = 100;
        LONG dx = pt.x - g_startPt.x, dy = pt.y - g_startPt.y;
        RECT r = g_startRect;
        if (g_left) r.left += dx; else r.right += dx;
        if (g_top)  r.top  += dy; else r.bottom += dy;
        if (r.right - r.left < MIN_W) { if (g_left) r.left = r.right - MIN_W; else r.right = r.left + MIN_W; }
        if (r.bottom - r.top < MIN_H) { if (g_top)  r.top = r.bottom - MIN_H; else r.bottom = r.top + MIN_H; }
        SetWindowPos(g_target, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, common);
    }
}

LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wp, LPARAM lp) {
    if (code != HC_ACTION) return CallNextHookEx(g_hook, code, wp, lp);
    auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
    if (k->flags & LLKHF_INJECTED) return CallNextHookEx(g_hook, code, wp, lp);

    const bool down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
    const bool up   = (wp == WM_KEYUP   || wp == WM_SYSKEYUP);
    const DWORD vk  = k->vkCode;

    if (vk == VK_LWIN || vk == VK_RWIN) {
        if (up) PostMessageW(g_hwnd, WM_OP_END, (WPARAM)-1, 0);
        return CallNextHookEx(g_hook, code, wp, lp);
    }

    const int act = (vk < 256) ? ActionForVk(vk) : ACT_NONE;
    if (act == ACT_NONE) return CallNextHookEx(g_hook, code, wp, lp);

    if (down) {
        if (g_swallowed[vk]) return 1;    
        if (!WinHeld() || ModsHeld()) return CallNextHookEx(g_hook, code, wp, lp);
        g_swallowed[vk] = true;
        MaskStartMenu();    // защита от меню Пуск
        PostMessageW(g_hwnd, WM_ACTION, (WPARAM)act, 0);
        return 1;
    }
    if (up && g_swallowed[vk]) {
        g_swallowed[vk] = false;
        PostMessageW(g_hwnd, WM_OP_END, (WPARAM)act, 0);
        return 1;
    }
    return CallNextHookEx(g_hook, code, wp, lp);
}

bool IsAutostart() {
    HKEY h;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &h) != ERROR_SUCCESS) return false;
    bool ok = RegQueryValueExW(h, APP_NAME, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(h);
    return ok;
}

void SetAutostart(bool on) {
    HKEY h;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_WRITE, &h) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t path[MAX_PATH], val[MAX_PATH + 4];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        swprintf(val, sizeof(val) / sizeof(val[0]), L"\"%s\"", path);
        RegSetValueExW(h, APP_NAME, 0, REG_SZ, (const BYTE*)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(h, APP_NAME);
    }
    RegCloseKey(h);
}

void AddTrayIcon() {
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"celka shortcuts");
    Shell_NotifyIconW(NIM_ADD, &nid);
}

void RemoveTrayIcon() {
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void ShowTrayMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"celka shortcuts");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (IsAutostart() ? MF_CHECKED : 0), 1, L"Autostart");
    AppendMenuW(m, MF_STRING, 2, L"Exit");
    POINT pt; GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (cmd == 1) SetAutostart(!IsAutostart());
    else if (cmd == 2) DestroyWindow(g_hwnd);
}

LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ACTION:
            switch ((int)wp) {
                case ACT_TERMINAL: OpenTerminal(); break;
                case ACT_CLOSE:    CloseWindowUnderCursor(); break;
                case ACT_BROWSER:  OpenBrowser(); break;
                case ACT_DISCORD:  OpenDiscord(); break;
                case ACT_GRAB:     BeginOp(Op::Grab); break;
                case ACT_RESIZE:   BeginOp(Op::Resize); break;
            }
            return 0;
        case WM_OP_END: {
            int a = (int)wp;
            if (a == -1 ||
                (a == ACT_GRAB   && g_op == Op::Grab) ||
                (a == ACT_RESIZE && g_op == Op::Resize))
                EndOp();
            return 0;
        }
        case ACT_FULLSCREEN: ToggleFullscreen(); break;
        case WM_TIMER:
            if (wp == TIMER_ID) Tick();
            return 0;
        case WM_TRAY:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowTrayMenu();
            return 0;
        case WM_DESTROY:
            EndOp();
            RemoveTrayIcon();
            PostQuitMessage(0);
            return 0;
        default:
            if (msg == g_msgTaskbarCreated) { AddTrayIcon(); return 0; }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

} 

int WINAPI wInWinMainPlaceholder();
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\celkas_single_instance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    SetProcessDPIAware();   // координаты курсора и окон в одних пикселях

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"celkas_hidden_window";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, APP_NAME, WS_POPUP,
                             0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) return 1;

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();

    g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);
    if (!g_hook) {
        MessageBoxW(nullptr, L"Не удалось установить клавиатурный хук", APP_NAME, MB_ICONERROR);
        DestroyWindow(g_hwnd);
        return 1;
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(g_hook);
    if (mutex) CloseHandle(mutex);
    return 0;
}
