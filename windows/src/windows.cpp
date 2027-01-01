#include "app.h"
#include <algorithm>
#include <appmodel.h>
#include <dwmapi.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace windows {
static VisitHistory history;

// MARK: Which windows count

/// Whether a window that Windows keeps out of sight is on another desktop. Store apps that are suspended or were opened
/// ahead of time are kept out of sight too, on this one.
static bool isOnOtherDesktop(HWND hwnd) {
    static Com<IVirtualDesktopManager> desktops = [] {
        Com<IVirtualDesktopManager> manager;
        CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_ALL, IID_IVirtualDesktopManager, manager.putVoid());
        return manager;
    }();
    BOOL isHere = TRUE;
    GUID desktop = {};
    return desktops && SUCCEEDED(desktops->IsWindowOnCurrentVirtualDesktop(hwnd, &isHere)) && !isHere
        && SUCCEEDED(desktops->GetWindowDesktopId(hwnd, &desktop)) && !IsEqualGUID(desktop, GUID{});
}

/// Alt+Tab's rules: windows of their own, not tool windows, or ones that ask to be in the taskbar.
bool isListed(HWND hwnd) {
    if (!IsWindowVisible(hwnd)) return false;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(style & WS_EX_APPWINDOW)) {
        if (style & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return false;
        const HWND owner = GetWindow(hwnd, GW_OWNER);
        RECT place = {};
        // A dialog, which comes forward with its window. Not if that has no size: older Delphi programs have one that owns them.
        if (owner && IsWindowVisible(owner) && GetWindowRect(owner, &place) && !IsRectEmpty(&place)) return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return false;
    wchar_t name[64] = {};
    GetClassNameW(hwnd, name, 64);
    for (const wchar_t* shell : {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"Windows.UI.Core.CoreWindow"})
        if (wcscmp(name, shell) == 0) return false;
    RECT frame = {};
    if (!IsIconic(hwnd) && (!GetWindowRect(hwnd, &frame) || IsRectEmpty(&frame))) return false;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    return !cloaked || isOnOtherDesktop(hwnd);
}

// MARK: Whose window it is

static std::wstring pathOf(HANDLE process) {
    wchar_t path[2048];
    DWORD size = 2048;
    return QueryFullProcessImageNameW(process, 0, path, &size) ? std::wstring(path, size) : L"";
}

/// The ID of a process's Store app, or nothing if it isn't one's.
static std::wstring storeAppOf(HANDLE process) {
    UINT32 size = 0;
    if (GetPackageFullName(process, &size, nullptr) == APPMODEL_ERROR_NO_PACKAGE) return L"";
    wchar_t id[256];
    size = 256;
    return GetApplicationUserModelId(process, &size, id) == ERROR_SUCCESS ? id : L"";
}

/// The app ID a window gives itself.
static std::wstring appIDOf(HWND hwnd) {
    Com<IPropertyStore> properties;
    if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_IPropertyStore, properties.putVoid())) || !properties) return L"";
    PROPVARIANT value;
    PropVariantInit(&value);
    std::wstring id;
    if (SUCCEEDED(properties->GetValue(PKEY_AppUserModel_ID, &value)) && value.vt == VT_LPWSTR && value.pwszVal) id = value.pwszVal;
    PropVariantClear(&value);
    return id;
}

static void setApp(Window& window) {
    const HWND hwnd = HWND(window.hwnd);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    window.pid = pid;
    std::wstring path; // as it's written
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        path = pathOf(process);
        window.app = storeAppOf(process);
        CloseHandle(process);
    }
    window.program = path;
    CharLowerBuffW(window.program.data(), DWORD(window.program.size()));
    const std::wstring id = appIDOf(hwnd);
    wchar_t name[64] = {};
    GetClassNameW(hwnd, name, 64);
    // One Windows process holds the frames of all Store apps. The frame has the ID of the app inside it.
    if (wcscmp(name, L"ApplicationFrameWindow") == 0 && !id.empty()) window.app = id;
    else if (window.app.empty()) window.app = apps::keyOf(id, window.program);
    if (window.app.empty()) window.app = window.program.empty() ? L"process " + std::to_wstring(pid) : window.program;
    window.appName = apps::name(window.app, path);
}

/// The title as Windows has it, so an app that hangs isn't waited for.
static std::wstring titleOf(HWND hwnd) {
    std::wstring title(size_t(GetWindowTextLengthW(hwnd)) + 1, L'\0');
    title.resize(size_t(GetWindowTextW(hwnd, title.data(), int(title.size()))));
    return title;
}

// MARK: Where you've been

/// The window that's listed for the one you're in, which can be a dialog of it. Null for the desktop, the taskbar and
/// Lightswitch itself.
static HWND windowYoureIn() {
    HWND hwnd = GetForegroundWindow();
    while (hwnd && !isListed(hwnd)) hwnd = GetWindow(hwnd, GW_OWNER);
    return hwnd;
}

static HWINEVENTHOOK titleHook;
static DWORD titlePID;
static UINT_PTR settling;

static void recordVisit() {
    const HWND hwnd = windowYoureIn();
    if (!hwnd) return;
    Window window;
    window.hwnd = uintptr_t(hwnd);
    setApp(window);
    VisitHistory::Visit visit{window.hwnd, {}};
    const bool isBrowser = tabs::isBrowser(window);
    if (isBrowser) visit.tab = VisitedTab{titleOf(hwnd), L""};
    if (isBrowser && visit.tab->title.empty()) visit.tab.reset();
    history.record(std::move(visit));

    // A browser window's title follows its current tab, so a change there is you switching tabs, or the page changing its
    // own title, which the switcher sorts out.
    const DWORD pid = isBrowser ? window.pid : 0;
    if (pid == titlePID) return;
    if (titleHook) UnhookWinEvent(titleHook);
    titlePID = pid;
    titleHook = !pid ? nullptr : SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, nullptr,
        [](HWINEVENTHOOK, DWORD, HWND hwnd, LONG object, LONG child, DWORD, DWORD) {
            if (object != OBJID_WINDOW || child != CHILDID_SELF || hwnd != GetForegroundWindow()) return;
            recordVisit();
        }, pid, 0, WINEVENT_OUTOFCONTEXT);
}

void startTracking() {
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
        [](HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
            // Once a switch has settled, so its in-between states don't count.
            settling = SetTimer(nullptr, settling, 150, [](HWND, UINT, UINT_PTR id, DWORD) {
                KillTimer(nullptr, id);
                settling = 0;
                recordVisit();
            });
        }, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    recordVisit();
}

void visited(const Tab& tab) { history.record({tab.hwnd, VisitedTab{tab.title, tab.id}}); }
void closed(const Tab& tab) { history.forget(tab.hwnd, VisitedTab{tab.title, tab.id}); }

std::vector<Window> list() {
    recordVisit();
    std::vector<Window> found;
    // From front to back, so in about the order you were in them, also from before Lightswitch started.
    EnumWindows([](HWND hwnd, LPARAM parameter) -> BOOL {
        if (!isListed(hwnd)) return TRUE;
        Window window;
        window.hwnd = uintptr_t(hwnd);
        window.isMinimized = IsIconic(hwnd);
        setApp(window);
        window.title = titleWithoutApp(titleOf(hwnd), window.appName);
        reinterpret_cast<std::vector<Window>*>(parameter)->push_back(std::move(window));
        return TRUE;
    }, LPARAM(&found));
    const std::vector<VisitHistory::Visit> visits = history.visits();
    for (const auto& visit : visits) if (!IsWindow(HWND(visit.hwnd))) history.forget(visit.hwnd);
    history.arrange(found, uintptr_t(windowYoureIn()));
    return found;
}

// MARK: Switching, closing and minimizing

void focus(HWND hwnd) {
    // Asked, not told: an app that hangs would hang Lightswitch too.
    const bool isRestored = !IsIconic(hwnd) || ShowWindowAsync(hwnd, SW_RESTORE);
    HWND target = GetLastActivePopup(hwnd); // a dialog that has to be answered first
    if (!target || !IsWindowVisible(target)) target = hwnd;
    // Goes to the window's desktop if it's on another one.
    if (!SetForegroundWindow(target) || !isRestored) SwitchToThisWindow(target, TRUE);
    if (GetAsyncKeyState(VK_MENU) >= 0) return;
    // Alt is still down, and letting go of it would open the window's menu. A key that means nothing in between prevents it.
    INPUT input[2] = {};
    for (INPUT& key : input) key.type = INPUT_KEYBOARD, key.ki.wVk = 0xE8;
    input[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, input, sizeof(INPUT));
}

bool close(HWND hwnd) {
    // Not while it waits for an answer to a dialog. Refused for windows of apps that run as administrator.
    return IsWindowEnabled(hwnd) && PostMessageW(hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
}

bool minimize(HWND hwnd) {
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_MINIMIZEBOX) && ShowWindowAsync(hwnd, SW_SHOWMINNOACTIVE);
}
}
