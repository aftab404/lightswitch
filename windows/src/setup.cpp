#include "app.h"
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <initguid.h>
#include <oleacc.h>
#include <shellapi.h>
#include <windowsx.h>

// Both windows are made of ordinary controls, so the keyboard and screen readers work as anywhere else.

namespace setup {
static HWND welcome, recorder;
static bool hasOpenedSwitcher;

/// Fonts for one window, for the scale of the screen it's on.
struct Fonts {
    HFONT title = nullptr, heading = nullptr, text = nullptr, keys = nullptr;

    void make(UINT dpi) {
        for (HFONT* font : {&title, &heading, &text, &keys}) if (*font) DeleteObject(*font);
        auto font = [&](int size, int weight) {
            return CreateFontW(-MulDiv(size, int(dpi), 96), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        };
        title = font(24, FW_SEMIBOLD), heading = font(15, FW_SEMIBOLD), text = font(14, FW_NORMAL), keys = font(28, FW_SEMIBOLD);
    }
};

static HWND control(HWND parent, const wchar_t* type, DWORD style, int id) {
    return CreateWindowExW(0, type, L"", WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, parent, HMENU(INT_PTR(id)), instance, nullptr);
}

static void place(HWND parent, int id, HFONT font, int x, int y, int width, int height) {
    const int dpi = int(GetDpiForWindow(parent));
    HWND item = GetDlgItem(parent, id);
    SendMessageW(item, WM_SETFONT, WPARAM(font), TRUE);
    MoveWindow(item, MulDiv(x, dpi, 96), MulDiv(y, dpi, 96), MulDiv(width, dpi, 96), MulDiv(height, dpi, 96), TRUE);
}

/// Sets a control's text, but only when it's another one: setting it anew flickers.
static void setText(HWND parent, int id, const std::wstring& text) {
    HWND item = GetDlgItem(parent, id);
    std::wstring now(size_t(GetWindowTextLengthW(item)) + 1, L'\0');
    now.resize(size_t(GetWindowTextW(item, now.data(), int(now.size()))));
    if (now != text) SetWindowTextW(item, text.c_str());
}

/// A window of this size in the middle of the screen the mouse is on, for that screen's scale.
static HWND makeWindow(const wchar_t* type, WNDPROC procedure, const wchar_t* title, int width, int height, HWND owner) {
    WNDCLASSEXW look = {};
    look.cbSize = sizeof look;
    look.lpfnWndProc = procedure;
    look.hInstance = instance;
    look.lpszClassName = type;
    look.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    look.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(appIconID));
    look.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    RegisterClassExW(&look);
    POINT mouse;
    GetCursorPos(&mouse);
    MONITORINFO screen = {};
    screen.cbSize = sizeof screen;
    GetMonitorInfoW(MonitorFromPoint(mouse, MONITOR_DEFAULTTONEAREST), &screen);
    constexpr DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    HWND window = CreateWindowExW(0, type, title, style, screen.rcWork.left, screen.rcWork.top, 100, 100, owner, nullptr, instance, nullptr);
    const UINT dpi = GetDpiForWindow(window);
    RECT frame{0, 0, MulDiv(width, int(dpi), 96), MulDiv(height, int(dpi), 96)};
    AdjustWindowRectExForDpi(&frame, style, FALSE, 0, dpi);
    const int w = frame.right - frame.left, h = frame.bottom - frame.top;
    // shortcut: on a screen it's too tall for, its lower end is cut off, which takes six browsers at 150 % on a small one. Make it
    // scroll if that happens.
    const int y = std::max((screen.rcWork.top + screen.rcWork.bottom - h) / 2, screen.rcWork.top);
    SetWindowPos(window, nullptr, (screen.rcWork.left + screen.rcWork.right - w) / 2, y, w, h, SWP_NOZORDER);
    return window;
}

static LRESULT textColor(WPARAM context, COLORREF color) {
    SetTextColor(HDC(context), color);
    SetBkColor(HDC(context), GetSysColor(COLOR_WINDOW));
    return LRESULT(GetSysColorBrush(COLOR_WINDOW));
}

static bool hasHighContrast() {
    HIGHCONTRASTW contrast = {};
    contrast.cbSize = sizeof contrast;
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof contrast, &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON);
}

// MARK: Welcome

enum Item {
    iconItem = 10, titleItem, subtitleItem, shortcutHeading, shortcutText, changeButton, browsersHeading, browsersText,
    tryHeading, tryText, topLine, bottomLine, startupSwitch,
    doneButton = IDOK
};
static constexpr int welcomeWidth = 540, browsersTop = 304, browserHeight = 34;

/// A browser's row: its icon and name, what's turned on once it's attached, and the button for that.
enum BrowserItem { browserIcon, browserName, tabsSwitch, historySwitch, attachButton, browserItems };
static std::vector<browsers::Browser> listedBrowsers;
static int itemOf(size_t browser, BrowserItem item) { return 100 + int(browser) * browserItems + item; }
static int tryTop() { return browsersTop + browserHeight * int(listedBrowsers.size()) + 14; }

/// What a screen reader calls a control, where what it says on it isn't enough: every browser has an Attach button.
static void setSpokenName(HWND item, const std::wstring& name) {
    Com<IAccPropServices> properties;
    if (SUCCEEDED(CoCreateInstance(CLSID_AccPropServices, nullptr, CLSCTX_INPROC_SERVER, IID_IAccPropServices, properties.putVoid())))
        properties->SetHwndPropStr(item, DWORD(OBJID_CLIENT), CHILDID_SELF, PROPID_ACC_NAME, name.c_str());
}

static void updateBrowsers() {
    bool anyAttached = false;
    for (size_t i = 0; i < listedBrowsers.size(); i++) {
        const browsers::Browser& browser = listedBrowsers[i];
        const bool isAttached = browsers::isAttached(browser.id);
        anyAttached |= isAttached;
        for (const auto& [item, feature, name] : {std::tuple(tabsSwitch, browsers::tabs, L"Tabs"), std::tuple(historySwitch, browsers::history, L"History")}) {
            ShowWindow(GetDlgItem(welcome, itemOf(i, item)), isAttached && browser.features & feature ? SW_SHOW : SW_HIDE);
            CheckDlgButton(welcome, itemOf(i, item), browsers::isOn(feature, browser.id));
            setSpokenName(GetDlgItem(welcome, itemOf(i, item)), browser.name + L" " + name);
        }
        setText(welcome, itemOf(i, attachButton), isAttached ? L"Detach" : L"Attach");
        setSpokenName(GetDlgItem(welcome, itemOf(i, attachButton)), (isAttached ? L"Detach " : L"Attach ") + browser.name);
    }
    setText(welcome, browsersHeading, anyAttached ? L"\u2713  Browsers" : L"2.  Browsers");
}

/// A click on something in a browser's row.
static void changeBrowser(int id) {
    const size_t i = size_t(id - 100) / browserItems;
    if (i >= listedBrowsers.size()) return;
    const browsers::Browser& browser = listedBrowsers[i];
    switch ((id - 100) % browserItems) {
    case tabsSwitch: browsers::turn(browsers::tabs, IsDlgButtonChecked(welcome, id), browser.id); break;
    case historySwitch: browsers::turn(browsers::history, IsDlgButtonChecked(welcome, id), browser.id); break;
    case attachButton: browsers::isAttached(browser.id) ? browsers::detach(browser.id) : browsers::attach(browser); break;
    default: return;
    }
    updateBrowsers();
    history::refresh(); // so its pages are there when the panel opens
}

static void updateWelcome() {
    if (!welcome) return;
    const std::wstring name = lightswitch::shortcut().name();
    const bool isReady = lightswitch::hasShortcut();
    // A tick for what's done, like the numbers on the Mac.
    setText(welcome, shortcutHeading, (isReady ? L"\u2713  Your shortcut: " : L"1.  Your shortcut: ") + name);
    setText(welcome, shortcutText, isReady ? L"Press it anywhere to open Lightswitch."
        : L"Another app has it, maybe PowerToys Run or Copilot. Choose another, or turn it off there and Lightswitch takes it over.");
    setText(welcome, tryHeading, hasOpenedSwitcher ? L"\u2713  Try it" : L"3.  Try it");
    setText(welcome, tryText, hasOpenedSwitcher ? L"That's it. Tab or the arrow keys pick a row, Enter takes you there and Esc closes the panel."
        : isReady ? L"Press " + name + L" and type a few letters of a window, tab or app."
                  : L"Once your shortcut works, press it and type a few letters of a window, tab or app.");
}

static void layOutWelcome(HWND window) {
    static Fonts fonts;
    fonts.make(GetDpiForWindow(window));
    const int left = 28, inner = 52, right = welcomeWidth - 28;
    place(window, iconItem, nullptr, left, 24, 64, 64);
    const int iconPixels = MulDiv(64, int(GetDpiForWindow(window)), 96);
    static HICON icon;
    if (icon) DestroyIcon(icon);
    icon = HICON(LoadImageW(instance, MAKEINTRESOURCEW(appIconID), IMAGE_ICON, iconPixels, iconPixels, 0));
    SendDlgItemMessageW(window, iconItem, STM_SETICON, WPARAM(icon), 0);
    place(window, titleItem, fonts.title, 108, 24, right - 108, 34);
    place(window, subtitleItem, fonts.text, 108, 60, right - 108, 48);
    place(window, topLine, nullptr, 0, 112, welcomeWidth, 1);
    place(window, shortcutHeading, fonts.heading, left, 128, right - left, 22);
    place(window, shortcutText, fonts.text, inner, 152, 300, 58);
    place(window, changeButton, fonts.text, right - 146, 152, 146, 30);
    place(window, browsersHeading, fonts.heading, left, 218, right - left, 22);
    place(window, browsersText, fonts.text, inner, 242, right - inner, 58);
    for (size_t i = 0; i < listedBrowsers.size(); i++) {
        const int y = browsersTop + browserHeight * int(i);
        place(window, itemOf(i, browserIcon), nullptr, inner, y + 4, 20, 20);
        place(window, itemOf(i, browserName), fonts.text, inner + 30, y + 4, 150, 22);
        place(window, itemOf(i, tabsSwitch), fonts.text, 250, y + 2, 66, 24);
        place(window, itemOf(i, historySwitch), fonts.text, 322, y + 2, 82, 24);
        place(window, itemOf(i, attachButton), fonts.text, right - 92, y, 92, 28);
    }
    const int y = tryTop();
    place(window, tryHeading, fonts.heading, left, y, right - left, 22);
    place(window, tryText, fonts.text, inner, y + 24, right - inner, 40);
    place(window, bottomLine, nullptr, 0, y + 76, welcomeWidth, 1);
    place(window, startupSwitch, fonts.text, left, y + 94, 330, 24);
    place(window, doneButton, fonts.text, right - 100, y + 91, 100, 30);
}

static LRESULT CALLBACK welcomeProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case changeButton: recordShortcut(); break;
        case startupSwitch: settings::setStartsWithWindows(IsDlgButtonChecked(hwnd, startupSwitch)); break;
        case IDOK:
        case IDCANCEL: DestroyWindow(hwnd); break;
        default: if (LOWORD(wParam) >= 100) changeBrowser(LOWORD(wParam));
        }
        return 0;
    case WM_CTLCOLORSTATIC: {
        const int id = GetDlgCtrlID(HWND(lParam));
        const bool isDetail = id == subtitleItem || id == shortcutText || id == browsersText || id == tryText;
        return textColor(wParam, isDetail && !hasHighContrast() ? RGB(92, 92, 96) : GetSysColor(COLOR_WINDOWTEXT));
    }
    case WM_DPICHANGED: {
        const RECT* frame = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, frame->left, frame->top, frame->right - frame->left, frame->bottom - frame->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layOutWelcome(hwnd);
        return 0;
    }
    case WM_DESTROY:
        settings::setWelcomed();
        welcome = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void show() {
    if (!welcome) {
        hasOpenedSwitcher = false;
        const bool isFirst = !settings::isWelcomed();
        listedBrowsers = browsers::installed(windows::list());
        welcome = makeWindow(L"LightswitchWelcome", welcomeProcedure, isFirst ? L"Welcome to Lightswitch" : L"Lightswitch Setup", welcomeWidth, tryTop() + 138, nullptr);
        control(welcome, L"STATIC", SS_ICON | SS_REALSIZECONTROL, iconItem);
        for (int id : {titleItem, subtitleItem}) control(welcome, L"STATIC", SS_NOPREFIX, id);
        for (int id : {topLine, bottomLine}) control(welcome, L"STATIC", SS_ETCHEDHORZ, id);
        for (int id : {shortcutHeading, shortcutText}) control(welcome, L"STATIC", SS_NOPREFIX, id);
        control(welcome, L"BUTTON", WS_TABSTOP | BS_PUSHBUTTON, changeButton);
        for (int id : {browsersHeading, browsersText}) control(welcome, L"STATIC", SS_NOPREFIX, id);
        for (size_t i = 0; i < listedBrowsers.size(); i++) {
            SHFILEINFOW icon = {};
            SHGetFileInfoW(listedBrowsers[i].program.c_str(), 0, &icon, sizeof icon, SHGFI_ICON | SHGFI_LARGEICON);
            SendMessageW(control(welcome, L"STATIC", SS_ICON | SS_REALSIZECONTROL, itemOf(i, browserIcon)), STM_SETICON, WPARAM(icon.hIcon), 0);
            SetWindowTextW(control(welcome, L"STATIC", SS_NOPREFIX, itemOf(i, browserName)), listedBrowsers[i].name.c_str());
            SetWindowTextW(control(welcome, L"BUTTON", WS_TABSTOP | BS_AUTOCHECKBOX, itemOf(i, tabsSwitch)), L"Tabs");
            SetWindowTextW(control(welcome, L"BUTTON", WS_TABSTOP | BS_AUTOCHECKBOX, itemOf(i, historySwitch)), L"History");
            control(welcome, L"BUTTON", WS_TABSTOP | BS_PUSHBUTTON, itemOf(i, attachButton));
        }
        for (int id : {tryHeading, tryText}) control(welcome, L"STATIC", SS_NOPREFIX, id);
        control(welcome, L"BUTTON", WS_TABSTOP | BS_AUTOCHECKBOX, startupSwitch);
        control(welcome, L"BUTTON", WS_TABSTOP | BS_DEFPUSHBUTTON, doneButton);
        setText(welcome, titleItem, isFirst ? L"Welcome to Lightswitch" : L"Lightswitch Setup");
        setText(welcome, subtitleItem, L"Jump to any window, browser tab or app by typing a few letters of it. Its icon is at the right end "
                                       L"of the taskbar.");
        setText(welcome, changeButton, L"&Change Shortcut\u2026");
        setText(welcome, browsersText, listedBrowsers.empty() ? L"Lightswitch works with Chrome, Edge, Brave, Vivaldi, Chromium and Firefox. None of them is on this PC."
            : L"Attach a browser to find its open tabs and the websites you visit. Lightswitch reads them when you open it and saves only "
              L"what you pin or remove. What it reads never leaves your PC.");
        setText(welcome, startupSwitch, L"S&tart Lightswitch when you sign in");
        setText(welcome, doneButton, L"Done");
        updateBrowsers();
        CheckDlgButton(welcome, startupSwitch, settings::startsWithWindows());
        EnableWindow(GetDlgItem(welcome, startupSwitch), settings::isInstalled()); // a copy that isn't may be about to go
        updateWelcome();
        layOutWelcome(welcome);
        SetFocus(GetDlgItem(welcome, doneButton));
    }
    ShowWindow(welcome, SW_SHOW);
    SetForegroundWindow(welcome);
}

bool isVisible() { return welcome; }
void refresh() { updateWelcome(); }
void switcherDidOpen() {
    hasOpenedSwitcher = true;
    updateWelcome();
}

// MARK: Recording a shortcut

enum RecorderItem { keysItem = 10, messageItem, resetButton };
static bool isError;

static void setMessage(const std::wstring& message, bool error) {
    isError = error;
    setText(recorder, messageItem, message);
    InvalidateRect(GetDlgItem(recorder, messageItem), nullptr, TRUE);
}

static void record(const Shortcut& shortcut) {
    setText(recorder, keysItem, shortcut.name());
    const std::wstring problem = lightswitch::useShortcut(shortcut);
    if (problem.empty()) DestroyWindow(recorder);
    else setMessage(problem, true);
}

static bool recordKey(UINT key, bool isRepeat) {
    const UINT held = Shortcut::heldModifiers();
    if (key == VK_ESCAPE && !held) return DestroyWindow(recorder), true;
    if (key == VK_F4 && held == MOD_ALT) return false; // closes the window, as anywhere
    if (key == VK_CONTROL || key == VK_MENU || key == VK_SHIFT) {
        setText(recorder, keysItem, Shortcut::modifierNames(held));
    } else if (key == VK_LWIN || key == VK_RWIN || GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) {
        setMessage(L"Windows keeps shortcuts with the Windows key for itself. Use Ctrl or Alt.", true);
    } else if (!isRepeat && !(held & (MOD_CONTROL | MOD_ALT))) {
        setText(recorder, keysItem, Shortcut{key, held}.name());
        setMessage(L"Add Ctrl or Alt, so the shortcut doesn't get in the way of typing.", true);
    } else if (!isRepeat) {
        record({key, held});
    }
    return true;
}

static LRESULT CALLBACK recorderProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (recordKey(UINT(wParam), lParam & (1 << 30))) return 0;
        break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (const UINT held = Shortcut::heldModifiers()) setText(hwnd, keysItem, Shortcut::modifierNames(held));
        else if (!isError) setText(hwnd, keysItem, lightswitch::shortcut().name());
        return 0;
    case WM_SYSCHAR: return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xFFF0) == SC_KEYMENU) return 0;
        break;
    case WM_COMMAND:
        if (LOWORD(wParam) == IDCANCEL) return DestroyWindow(hwnd), 0;
        if (LOWORD(wParam) == resetButton) record({});
        if (recorder) SetFocus(hwnd); // keys go to the window, not to the button
        return 0;
    case WM_CTLCOLORSTATIC: {
        const bool isMessage = GetDlgCtrlID(HWND(lParam)) == messageItem;
        return textColor(wParam, isMessage && isError && !hasHighContrast() ? RGB(196, 43, 28) : GetSysColor(COLOR_WINDOWTEXT));
    }
    case WM_DESTROY:
        recorder = nullptr;
        if (welcome) SetForegroundWindow(welcome);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void recordShortcut() {
    if (!recorder) {
        recorder = makeWindow(L"LightswitchRecorder", recorderProcedure, L"Lightswitch Shortcut", 380, 190, welcome);
        control(recorder, L"STATIC", SS_CENTER | SS_NOPREFIX, keysItem);
        control(recorder, L"STATIC", SS_CENTER | SS_NOPREFIX, messageItem);
        control(recorder, L"BUTTON", BS_PUSHBUTTON, resetButton);
        control(recorder, L"BUTTON", BS_PUSHBUTTON, IDCANCEL);
        static Fonts fonts;
        fonts.make(GetDpiForWindow(recorder));
        place(recorder, keysItem, fonts.keys, 20, 20, 340, 42);
        place(recorder, messageItem, fonts.text, 20, 72, 340, 58);
        place(recorder, resetButton, fonts.text, 62, 142, 150, 30);
        place(recorder, IDCANCEL, fonts.text, 222, 142, 96, 30);
        setText(recorder, resetButton, L"Reset to " + Shortcut{}.name());
        setText(recorder, IDCANCEL, L"Cancel");
        setText(recorder, keysItem, lightswitch::shortcut().name());
        setMessage(L"Press the new shortcut, with Ctrl or Alt. If nothing happens, another app has it. Esc cancels.", false);
    }
    ShowWindow(recorder, SW_SHOW);
    SetForegroundWindow(recorder);
    SetFocus(recorder);
}

bool isRecording() { return recorder && GetForegroundWindow() == recorder; }
void keepShortcut() { if (recorder) DestroyWindow(recorder); }
}
