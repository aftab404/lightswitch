#include "app.h"
#include <cmath>
#include <commctrl.h>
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
    SetWindowPos(window, nullptr, (screen.rcWork.left + screen.rcWork.right - w) / 2, (screen.rcWork.top + screen.rcWork.bottom - h) / 2, w, h, SWP_NOZORDER);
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
    iconItem = 10, titleItem, subtitleItem, shortcutHeading, shortcutText, changeButton, tabsHeading, tabsSwitch, tabsText,
    tryHeading, tryText, topLine, bottomLine, startupSwitch,
    doneButton = IDOK
};
static constexpr int welcomeWidth = 540, welcomeHeight = 470;

static void updateWelcome() {
    if (!welcome) return;
    const std::wstring name = lightswitch::shortcut().name();
    const bool isReady = lightswitch::hasShortcut();
    // A tick for what's done, like the numbers on the Mac.
    setText(welcome, shortcutHeading, (isReady ? L"\u2713  Your shortcut: " : L"1.  Your shortcut: ") + name);
    setText(welcome, shortcutText, isReady ? L"Press it anywhere to open Lightswitch."
        : L"Another app has " + name + L". PowerToys Run and Copilot use it, for example. Choose another here, or turn it off "
          L"there: Lightswitch takes it over as soon as it's free.");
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
    place(window, subtitleItem, fonts.text, 108, 60, right - 108, 40);
    place(window, topLine, nullptr, 0, 112, welcomeWidth, 1);
    place(window, shortcutHeading, fonts.heading, left, 128, right - left, 22);
    place(window, shortcutText, fonts.text, inner, 152, 300, 58);
    place(window, changeButton, fonts.text, right - 146, 152, 146, 30);
    place(window, tabsHeading, fonts.heading, left, 218, right - left, 22);
    place(window, tabsSwitch, fonts.text, inner, 242, right - inner, 24);
    place(window, tabsText, fonts.text, inner, 268, right - inner, 58);
    place(window, tryHeading, fonts.heading, left, 332, right - left, 22);
    place(window, tryText, fonts.text, inner, 356, right - inner, 40);
    place(window, bottomLine, nullptr, 0, 408, welcomeWidth, 1);
    place(window, startupSwitch, fonts.text, left, 426, 330, 24);
    place(window, doneButton, fonts.text, right - 100, 423, 100, 30);
}

static LRESULT CALLBACK welcomeProcedure(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case changeButton: recordShortcut(); break;
        case tabsSwitch: settings::setSearchesTabs(IsDlgButtonChecked(hwnd, tabsSwitch)); break;
        case startupSwitch: settings::setStartsWithWindows(IsDlgButtonChecked(hwnd, startupSwitch)); break;
        case IDOK:
        case IDCANCEL: DestroyWindow(hwnd); break;
        }
        return 0;
    case WM_CTLCOLORSTATIC: {
        const int id = GetDlgCtrlID(HWND(lParam));
        const bool isDetail = id == subtitleItem || id == shortcutText || id == tabsText || id == tryText;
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
        welcome = makeWindow(L"LightswitchWelcome", welcomeProcedure, isFirst ? L"Welcome to Lightswitch" : L"Lightswitch Setup", welcomeWidth, welcomeHeight, nullptr);
        control(welcome, L"STATIC", SS_ICON | SS_REALSIZECONTROL, iconItem);
        for (int id : {titleItem, subtitleItem}) control(welcome, L"STATIC", SS_NOPREFIX, id);
        for (int id : {topLine, bottomLine}) control(welcome, L"STATIC", SS_ETCHEDHORZ, id);
        for (int id : {shortcutHeading, shortcutText}) control(welcome, L"STATIC", SS_NOPREFIX, id);
        control(welcome, L"BUTTON", WS_TABSTOP | BS_PUSHBUTTON, changeButton);
        control(welcome, L"STATIC", SS_NOPREFIX, tabsHeading);
        control(welcome, L"BUTTON", WS_TABSTOP | BS_AUTOCHECKBOX, tabsSwitch);
        for (int id : {tabsText, tryHeading, tryText}) control(welcome, L"STATIC", SS_NOPREFIX, id);
        control(welcome, L"BUTTON", WS_TABSTOP | BS_AUTOCHECKBOX, startupSwitch);
        control(welcome, L"BUTTON", WS_TABSTOP | BS_DEFPUSHBUTTON, doneButton);
        setText(welcome, titleItem, isFirst ? L"Welcome to Lightswitch" : L"Lightswitch Setup");
        setText(welcome, subtitleItem, L"Jump to any window, browser tab or app by typing a few letters of it. It stays in the background, "
                                       L"with its icon at the right end of the taskbar.");
        setText(welcome, changeButton, L"&Change Shortcut\u2026");
        setText(welcome, tabsHeading, L"2.  Browser tabs");
        setText(welcome, tabsSwitch, L"&Search the tabs of Chrome, Edge, Brave and Firefox");
        setText(welcome, tabsText, L"Lightswitch reads their titles from the browser's window. They never leave your PC. When this is off, "
                                   L"browser windows are listed by the page they show.");
        setText(welcome, startupSwitch, L"S&tart Lightswitch when you sign in");
        setText(welcome, doneButton, L"Done");
        CheckDlgButton(welcome, tabsSwitch, settings::searchesTabs());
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

bool isRecording() { return recorder; }
void keepShortcut() { if (recorder) DestroyWindow(recorder); }
}
