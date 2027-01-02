#include "app.h"
#include <algorithm>
#include <commctrl.h>
#include <shellapi.h>
#include <thread>
#include <utility>

HINSTANCE instance;

static constexpr UINT runMessage = WM_APP + 1, trayMessage = WM_APP + 2;
static UINT showMessage, taskbarMessage;
enum Timer : UINT_PTR { shortcutTimer = 1, holdTimer, watchTimer, tabTimer, unreadTimer };

static HWND mainWindow;
static Model model;
static Shortcut shortcut;
static bool hasShortcut;

/// Counts how often the panel was opened, so an answer that took long doesn't change a later opening's list.
static int opening;
/// The windows when the panel opened, while they wait for the tabs that go in their place.
static std::vector<Window> openedWith;
static bool isHolding;
static std::set<std::wstring> unreadBrowsers;
/// When each window was told to close, by row.
static std::map<std::wstring, ULONGLONG> closingSince;
/// What's left to do once a tab is selected, or if that takes too long.
static std::function<void()> finishTab;

void onMain(std::function<void()> work) { PostMessageW(mainWindow, runMessage, 0, LPARAM(new std::function(std::move(work)))); }

void inBackground(std::function<void()> work, bool usesShell) {
    std::thread([work = std::move(work), usesShell] {
        CoInitializeEx(nullptr, usesShell ? COINIT_APARTMENTTHREADED : COINIT_MULTITHREADED);
        work();
        CoUninitialize();
    }).detach();
}

static void beep() { MessageBeep(MB_OK); }

// MARK: The panel

static void showHeldWindows() {
    KillTimer(mainWindow, holdTimer);
    if (!isHolding) return;
    isHolding = false;
    model.setItems(openedWith);
}

#ifdef DEMO
#include "demo.h"
#endif

static void showSwitcher() {
    if (panel::isVisible()) return;
    opening++;
    closingSince.clear();
    model.prepareForShow();
#ifdef DEMO
    showDemo();
#else
    openedWith = windows::list();
    unreadBrowsers = tabs::refresh(openedWith);
    model.setApps(apps::launchable(openedWith));
    apps::refreshIfStale();
    model.setPages(history::pages());
    history::refresh();
    browsers::findIcons();
    // Browsers usually answer in a moment. The list waits for that, so it comes up with their windows already split into tabs
    // instead of rearranging itself just after.
    isHolding = true;
    if (unreadBrowsers.empty()) showHeldWindows();
    else SetTimer(mainWindow, holdTimer, 100, nullptr);
    model.setUnreadBrowsers(unreadBrowsers);
    SetTimer(mainWindow, watchTimer, 100, nullptr);
    SetTimer(mainWindow, unreadTimer, 2000, nullptr);
#endif
    panel::show();
    setup::switcherDidOpen();
}

/// Closing and minimizing take a moment, or don't happen at all if the app asks something first. So while the panel is open
/// this looks what has become of the windows on it.
static void watchWindows() {
    if (isHolding) return;
    const std::vector<Window> items = model.items();
    for (const Window& item : items) {
        const HWND hwnd = HWND(item.hwnd);
        if (!windows::isListed(hwnd)) model.windowClosed(item.hwnd);
        else model.setMinimized(item.hwnd, IsIconic(hwnd));
    }
    if (model.items().size() < items.size()) model.setApps(apps::launchable(model.items())); // to open one that quit again
    std::erase_if(closingSince, [](const auto& entry) {
        if (GetTickCount64() - entry.second < 700) return false;
        model.closeEnded(entry.first); // so it can be tried again
        return true;
    });
}

/// Before you leave a tab, notes which one it is. It's found by that even if its page changes its title meanwhile.
static void recordCurrentTab() {
    if (TabPtr tab = model.currentTab()) windows::visited(*tab);
}

/// Once, whichever comes first: the tab or the time limit.
static void finishSwitching() {
    KillTimer(mainWindow, tabTimer);
    if (auto finish = std::exchange(finishTab, nullptr)) finish();
}

static void switchTo(const Tab& tab) {
    recordCurrentTab();
    const HWND hwnd = HWND(tab.hwnd);
    // The panel goes at once, but stays the active window until the tab is there, so the one shown before doesn't flash up.
    panel::fadeOut();
    finishTab = [hwnd] {
        windows::focus(hwnd);
        panel::hide(false);
    };
    if (tab.active || IsIconic(hwnd)) finishSwitching();
    else SetTimer(mainWindow, tabTimer, 400, nullptr);
    if (tab.active) return;
    tabs::select(tab, [tab](bool selected) {
        if (selected) windows::visited(tab);
        else beep();
        finishSwitching();
    });
}

static void setUpModel() {
    model.onCancel = [] { panel::hide(true); };
    model.onBeep = beep;
    model.onConfirm = [](const Window& window) {
        recordCurrentTab();
        windows::focus(HWND(window.hwnd));
        panel::hide(false);
    };
    model.onSwitchToTab = switchTo;
    model.onOpen = [](const App& app) {
        recordCurrentTab();
        const App opened = app;
        panel::fadeOut();
        apps::open(opened);
        panel::hide(false);
    };
    model.onOpenPage = [](const std::wstring& url, const std::wstring& browser) {
        recordCurrentTab();
        panel::fadeOut();
        if (!browsers::open(url, browser)) beep();
        panel::hide(false);
    };
    model.onRemovePage = history::remove;
    // The panel stays open while windows and tabs close or minimize, so several can be done in a row.
    model.onCloseWindow = [](const Window& window) {
        if (windows::close(HWND(window.hwnd))) {
            closingSince[window.rowID()] = GetTickCount64();
        } else {
            model.closeEnded(window.rowID());
            beep();
        }
    };
    model.onCloseTab = [](const Tab& tab) {
        std::vector<Window> its;
        for (const Window& item : model.items()) if (item.app == tab.app) its.push_back(item);
        tabs::close(tab, its, [tab, now = opening](bool isClosed, std::optional<Tabs> left) {
            if (isClosed) windows::closed(tab);
            else beep();
            if (now != opening || !panel::isVisible()) return;
            if (left || isClosed) model.tabClosed(tab, isClosed, left.value_or(Tabs()));
            else model.closeEnded(tab.rowID());
        });
    };
    model.onQuit = [](const std::wstring& app) {
        // An app on Windows quits when its last window closes, unless it means to stay in the background.
        bool any = false;
        for (const Window& item : model.items()) if (item.app == app) any |= windows::close(HWND(item.hwnd));
        if (!any) beep();
    };
    model.onMinimize = [](const Window& window) { if (!windows::minimize(HWND(window.hwnd))) beep(); };
    model.onMinimizeApp = [](const std::wstring& app) {
        bool any = false;
        for (const Window& item : model.items()) if (item.app == app && !item.isMinimized) any |= windows::minimize(HWND(item.hwnd));
        if (!any) beep();
    };
#ifndef DEMO
    model.setPins(settings::pins());
    model.onPinsChange = settings::setPins;
#endif

    panel::onHide = [] {
        KillTimer(mainWindow, watchTimer);
        KillTimer(mainWindow, holdTimer);
        KillTimer(mainWindow, unreadTimer);
        isHolding = false;
    };
    history::onUpdate = [] { if (panel::isVisible()) model.setPages(history::pages()); };
    apps::onIcon = panel::invalidate;
    apps::onUpdate = [] {
        // A list read while the panel is open, which opening it starts when it's old.
        if (panel::isVisible()) return model.setApps(apps::launchable(isHolding ? openedWith : model.items()));
        static bool isWarm;
        if (std::exchange(isWarm, true)) return;
        // Just after starting: gets the icons and the browsers' tab strips once, so they're there when the panel opens.
        const std::vector<Window> open = windows::list();
        const int size = MulDiv(30, int(GetDpiForSystem()), 96);
        for (const Window& window : open) apps::icon(window.app, size);
        apps::icon(browsers::iconKey(L""), size);
        tabs::refresh(open);
    };
    tabs::onUpdate = [](const std::wstring& app, std::optional<Tabs> tabs) {
        unreadBrowsers.erase(app);
        if (!panel::isVisible()) return;
        if (tabs) model.setTabs(app, std::move(*tabs));
        if (unreadBrowsers.empty()) showHeldWindows();
        model.setUnreadBrowsers(unreadBrowsers);
    };
}

// MARK: The shortcut

static bool registerShortcut() {
    UnregisterHotKey(mainWindow, 1);
    hasShortcut = RegisterHotKey(mainWindow, 1, shortcut.modifiers | MOD_NOREPEAT, shortcut.key);
    return hasShortcut;
}

/// Another app was first. Says so, and takes the shortcut over once it's free.
static void waitForShortcut() {
    SetTimer(mainWindow, shortcutTimer, 2000, nullptr);
    setup::refresh();
}

static void explainShortcut() {
    const std::wstring name = shortcut.name();
    const int pressed = about::ask(name + L" is used by another app", L"Lightswitch can't open with it yet. PowerToys Run and Copilot use Alt+Space, for example. "
        L"Turn it off there and Lightswitch takes it over, or give Lightswitch another shortcut.", {L"Change Shortcut\u2026", L"Not Now"});
    if (pressed == 0) setup::recordShortcut();
}

namespace lightswitch {
Shortcut shortcut() { return ::shortcut; }
bool hasShortcut() { return ::hasShortcut; }

std::wstring useShortcut(const Shortcut& wanted) {
    const Shortcut old = ::shortcut;
    ::shortcut = wanted;
    if (!registerShortcut()) {
        ::shortcut = old;
        if (!registerShortcut()) waitForShortcut();
        return L"Another app or Windows uses " + wanted.name() + L". Pick another, or turn it off there first.";
    }
    settings::setShortcut(wanted);
    if (::hasShortcut) KillTimer(mainWindow, shortcutTimer);
    setup::refresh();
    return L"";
}
}

// MARK: The icon in the taskbar's corner

enum Command { showCommand = 1, explainCommand, setupCommand, recordCommand, startupCommand, aboutCommand, updatesCommand, reportCommand, quitCommand };

static NOTIFYICONDATAW trayIcon() {
    NOTIFYICONDATAW icon = {};
    icon.cbSize = sizeof icon;
    icon.hWnd = mainWindow;
    icon.uID = 1;
    return icon;
}

static void addTrayIcon() {
    NOTIFYICONDATAW icon = trayIcon();
    icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    icon.uCallbackMessage = trayMessage;
    LoadIconMetric(instance, MAKEINTRESOURCEW(appIconID), LIM_SMALL, &icon.hIcon);
    wcscpy(icon.szTip, L"Lightswitch");
    Shell_NotifyIconW(NIM_ADD, &icon);
    if (icon.hIcon) DestroyIcon(icon.hIcon);
    icon.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &icon);
}

static void showMenu(int x, int y) {
    HMENU menu = CreatePopupMenu();
    auto add = [&](Command command, const std::wstring& title, UINT flags = 0) { AppendMenuW(menu, MF_STRING | flags, command, title.c_str()); };
    auto separate = [&] { AppendMenuW(menu, MF_SEPARATOR, 0, nullptr); };
    add(showCommand, L"Show Switcher\t" + (hasShortcut ? shortcut.name() : L""));
    separate();
    if (!hasShortcut) add(explainCommand, shortcut.name() + L" Is Used by Another App\u2026");
    add(setupCommand, L"Setup\u2026");
    add(recordCommand, L"Change Shortcut\u2026");
    add(startupCommand, L"Start with Windows", (settings::startsWithWindows() ? MF_CHECKED : 0) | (settings::isInstalled() ? 0 : MF_GRAYED));
    separate();
    add(aboutCommand, L"About Lightswitch");
    add(updatesCommand, L"Check for Updates\u2026");
    add(reportCommand, L"Report a Problem\u2026");
    separate();
    add(quitCommand, L"Quit Lightswitch");
    SetMenuDefaultItem(menu, showCommand, FALSE);
    SetForegroundWindow(mainWindow); // or it stays open after a click elsewhere
    TrackPopupMenuEx(menu, TPM_RIGHTBUTTON | (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : 0), x, y, mainWindow, nullptr);
    PostMessageW(mainWindow, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

static void run(Command command) {
    switch (command) {
    case showCommand: showSwitcher(); break;
    case explainCommand: explainShortcut(); break;
    case setupCommand: setup::show(); break;
    case recordCommand: setup::recordShortcut(); break;
    case startupCommand: settings::setStartsWithWindows(!settings::startsWithWindows()); break;
    case aboutCommand: about::show(); break;
    case updatesCommand: about::checkForUpdates(); break;
    case reportCommand: about::reportProblem(); break;
    case quitCommand: DestroyWindow(mainWindow); break;
    }
}

// MARK: The app

static LRESULT CALLBACK procedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == showMessage && showMessage) {
        // Lightswitch was started again: shows the switcher, or the welcome window if that's open.
        setup::isVisible() ? setup::show() : showSwitcher();
        return 0;
    }
    if (message == taskbarMessage && taskbarMessage) {
        addTrayIcon(); // Explorer has restarted
        return 0;
    }
    switch (message) {
    case runMessage: {
        std::unique_ptr<std::function<void()>> work(reinterpret_cast<std::function<void()>*>(lParam));
        (*work)();
        return 0;
    }
    case WM_HOTKEY:
        if (setup::isRecording()) setup::keepShortcut();
        else if (panel::isVisible()) panel::hide(true);
        else showSwitcher();
        return 0;
    case WM_TIMER:
        if (wParam == holdTimer) showHeldWindows();
        if (wParam == watchTimer) watchWindows();
        if (wParam == unreadTimer) { // a browser that hangs: what waits for its tabs goes ahead without them
            KillTimer(hwnd, unreadTimer);
            unreadBrowsers.clear();
            showHeldWindows();
            model.setUnreadBrowsers({});
        }
        if (wParam == tabTimer) finishSwitching();
        if (wParam == shortcutTimer && registerShortcut()) {
            KillTimer(hwnd, shortcutTimer);
            setup::refresh();
        }
        return 0;
    case trayMessage:
        if (LOWORD(lParam) == NIN_SELECT || LOWORD(lParam) == NIN_KEYSELECT) showSwitcher();
        if (LOWORD(lParam) == WM_CONTEXTMENU) showMenu(short(LOWORD(wParam)), short(HIWORD(wParam)));
        return 0;
    case WM_COMMAND:
        run(Command(LOWORD(wParam)));
        return 0;
    case WM_DESTROY: {
        NOTIFYICONDATAW icon = trayIcon();
        Shell_NotifyIconW(NIM_DELETE, &icon);
        PostQuitMessage(0);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

/// Hands over to a copy that's running, if there is one: with --quit it quits, which the installer waits for, and otherwise it
/// shows itself.
static bool handOver(bool quits) {
    HWND other = nullptr;
    // It may be starting up.
    for (int i = 0; !other && i < (quits ? 1 : 20); i++) {
        if (i) Sleep(100);
        other = FindWindowW(L"LightswitchMain", nullptr);
    }
    if (!other) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    if (!quits) {
        AllowSetForegroundWindow(pid);
        return PostMessageW(other, showMessage, 0, 0);
    }
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    PostMessageW(other, WM_CLOSE, 0, 0);
    if (process) {
        WaitForSingleObject(process, 5000);
        CloseHandle(process);
    }
    return true;
}

int WINAPI wWinMain(HINSTANCE its, HINSTANCE, LPWSTR arguments, int) {
    instance = its;
    showMessage = RegisterWindowMessageW(L"LightswitchShow");
    taskbarMessage = RegisterWindowMessageW(L"TaskbarCreated");
    if (wcsstr(arguments, L"--quit")) return handOver(true), 0;
    CreateMutexW(nullptr, FALSE, L"Local\\Lightswitch");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return handOver(false), 0;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    CO_MTA_USAGE_COOKIE cookie;
    CoIncrementMTAUsage(&cookie); // keeps what background threads know about browsers from one read to the next
    INITCOMMONCONTROLSEX controls{sizeof controls, ICC_STANDARD_CLASSES | ICC_LINK_CLASS};
    InitCommonControlsEx(&controls);

    WNDCLASSEXW type = {};
    type.cbSize = sizeof type;
    type.lpfnWndProc = procedure;
    type.hInstance = instance;
    type.lpszClassName = L"LightswitchMain";
    RegisterClassExW(&type);
    mainWindow = CreateWindowExW(0, type.lpszClassName, L"Lightswitch", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);

    shortcut = settings::shortcut();
    panel::create(model);
    setUpModel();
    addTrayIcon();
#ifndef DEMO
    browsers::carryOver(settings::isWelcomed());
    windows::startTracking();
    apps::refreshIfStale();
    history::refresh();
    browsers::findIcons();
    settings::syncStartup();
#endif
    if (!registerShortcut()) waitForShortcut();
    if (!settings::isWelcomed()) setup::show();
    else if (!hasShortcut) onMain(explainShortcut);
    if (wcsstr(arguments, L"--show")) showSwitcher();

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        HWND root = GetAncestor(message.hwnd, GA_ROOT);
        wchar_t name[32] = {};
        if (root) GetClassNameW(root, name, 32);
        if (wcscmp(name, L"LightswitchWelcome") == 0 && IsDialogMessageW(root, &message)) continue; // Tab, Enter and Esc
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    ExitProcess(0); // without taking down what background threads may still be using
}
