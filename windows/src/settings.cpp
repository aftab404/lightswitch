#include "app.h"
#include <algorithm>

static constexpr wchar_t settingsKey[] = L"Software\\Lightswitch";
static constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
/// Where Task Manager and Settings note that a startup app is turned off.
static constexpr wchar_t approvedKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
static constexpr wchar_t uninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Lightswitch";
static constexpr wchar_t appName[] = L"Lightswitch";

static std::vector<BYTE> read(const wchar_t* key, const wchar_t* name, DWORD type) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, type, nullptr, nullptr, &size)) return {};
    std::vector<BYTE> data(size);
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, type, nullptr, data.data(), &size)) return {};
    data.resize(size);
    return data;
}
static std::wstring readText(const wchar_t* key, const wchar_t* name, DWORD type = RRF_RT_REG_SZ) {
    const std::vector<BYTE> data = read(key, name, type);
    std::wstring text(reinterpret_cast<const wchar_t*>(data.data()), data.size() / sizeof(wchar_t));
    while (!text.empty() && !text.back()) text.pop_back();
    return text;
}
static void write(const wchar_t* key, const wchar_t* name, DWORD type, const std::wstring& text) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name, type, text.c_str(), DWORD((text.size() + 1) * sizeof(wchar_t)));
}
static DWORD number(const wchar_t* name, DWORD standard = 0) {
    const std::vector<BYTE> data = read(settingsKey, name, RRF_RT_REG_DWORD);
    return data.size() == sizeof(DWORD) ? *reinterpret_cast<const DWORD*>(data.data()) : standard;
}
static void setNumber(const wchar_t* name, DWORD value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, name, REG_DWORD, &value, sizeof value);
}

// MARK: Shortcut

UINT Shortcut::heldModifiers() {
    auto held = [](int key, UINT flag) { return GetKeyState(key) < 0 ? flag : 0; };
    return held(VK_CONTROL, MOD_CONTROL) | held(VK_MENU, MOD_ALT) | held(VK_SHIFT, MOD_SHIFT);
}

std::wstring Shortcut::modifierNames(UINT modifiers) {
    std::wstring names;
    if (modifiers & MOD_CONTROL) names += L"Ctrl+";
    if (modifiers & MOD_ALT) names += L"Alt+";
    if (modifiers & MOD_SHIFT) names += L"Shift+";
    return names;
}

std::wstring Shortcut::name() const {
    std::wstring keyName;
    const UINT character = MapVirtualKeyW(key, MAPVK_VK_TO_CHAR) & 0xFFFF; // the top bit marks a dead key
    if (key == VK_SPACE) {
        keyName = L"Space";
    } else if (character > ' ') {
        keyName = wchar_t(character);
    } else {
        wchar_t text[64] = {};
        const UINT code = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
        const LONG parameter = LONG((code & 0xFF) << 16 | ((code & 0xFF00) ? 1 << 24 : 0));
        GetKeyNameTextW(parameter, text, 64);
        keyName = *text ? text : L"Key " + std::to_wstring(key);
    }
    return modifierNames(modifiers) + keyName;
}

namespace settings {
Shortcut shortcut() {
    const Shortcut standard;
    const Shortcut saved{UINT(number(L"ShortcutKey", standard.key)), UINT(number(L"ShortcutModifiers", standard.modifiers))};
    const bool isUsable = saved.key > 0 && saved.key < 0xFF && (saved.modifiers & (MOD_ALT | MOD_CONTROL))
        && !(saved.modifiers & ~UINT(MOD_ALT | MOD_CONTROL | MOD_SHIFT));
    return isUsable ? saved : standard;
}
void setShortcut(const Shortcut& shortcut) {
    setNumber(L"ShortcutKey", shortcut.key);
    setNumber(L"ShortcutModifiers", shortcut.modifiers);
}
bool isWelcomed() { return number(L"Welcomed"); }
void setWelcomed() { setNumber(L"Welcomed", 1); }

// MARK: Pins

// One line per pin, its fields with tabs between them. IDs of windows aren't kept: they mean nothing after a restart, and
// a window is found by its title then.

std::vector<Pin> pins() {
    std::vector<Pin> pins;
    const std::wstring text = readText(settingsKey, L"Pins", RRF_RT_REG_MULTI_SZ);
    for (size_t start = 0; start < text.size() && pins.size() < Pin::limit;) {
        const size_t end = std::min(text.find(L'\0', start), text.size());
        std::vector<std::wstring> fields(1);
        for (wchar_t c : text.substr(start, end - start)) {
            if (c == L'\t') fields.emplace_back();
            else fields.back() += c;
        }
        start = end + 1;
        if (fields.size() != 4 || fields[1].empty()) continue;
        Pin pin;
        pin.kind = fields[0] == L"tab" ? Pin::Kind::Tab : fields[0] == L"window" ? Pin::Kind::Window : Pin::Kind::App;
        pin.app = fields[1], pin.appName = fields[2], pin.title = fields[3];
        pins.push_back(pin);
    }
    return pins;
}

void setPins(const std::vector<Pin>& pins) {
    std::wstring text;
    for (const Pin& pin : pins) {
        std::wstring fields[] = {pin.kind == Pin::Kind::Tab ? L"tab" : pin.kind == Pin::Kind::Window ? L"window" : L"app",
                                 pin.app, pin.appName, pin.title};
        for (std::wstring& field : fields) {
            for (wchar_t& c : field) if (c < L' ') c = L' ';
            text += (&field == fields ? L"" : L"\t") + field;
        }
        text += L'\0';
    }
    if (pins.empty()) RegDeleteKeyValueW(HKEY_CURRENT_USER, settingsKey, L"Pins");
    else write(settingsKey, L"Pins", REG_MULTI_SZ, text);
}

// MARK: Removed pages

static constexpr wchar_t removedKey[] = L"Software\\Lightswitch\\RemovedWebsites";

std::map<std::wstring, double> removedPages() {
    std::map<std::wstring, double> removed;
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, removedKey, 0, KEY_READ, &key)) return removed;
    wchar_t name[128];
    ULONGLONG time = 0;
    for (DWORD i = 0, length = 128, type = 0, size = sizeof time; !RegEnumValueW(key, i, name, &length, nullptr, &type, reinterpret_cast<BYTE*>(&time), &size);
         i++, length = 128, size = sizeof time)
        if (type == REG_QWORD) removed[name] = double(time);
    RegCloseKey(key);
    return removed;
}

void addRemovedPage(const std::wstring& fingerprint, double time) {
    const ULONGLONG value = ULONGLONG(time) + 1; // not before a visit in the same second
    RegSetKeyValueW(HKEY_CURRENT_USER, removedKey, fingerprint.c_str(), REG_QWORD, &value, sizeof value);
}

// MARK: Starting with Windows

static std::wstring ownPath() {
    wchar_t path[MAX_PATH * 4] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH * 4);
    return path;
}
static std::wstring startCommand() { return L"\"" + ownPath() + L"\""; }

bool isInstalled() {
    const std::wstring folder = readText(uninstallKey, L"InstallLocation");
    return !folder.empty() && _wcsicmp((folder + L"\\Lightswitch.exe").c_str(), ownPath().c_str()) == 0;
}

bool startsWithWindows() {
    if (_wcsicmp(readText(runKey, appName).c_str(), startCommand().c_str()) != 0) return false;
    const std::vector<BYTE> approved = read(approvedKey, appName, RRF_RT_REG_BINARY);
    return approved.empty() || !(approved[0] & 1);
}

void setStartsWithWindows(bool on) {
    setNumber(L"StartupOff", !on);
    if (on) {
        write(runKey, appName, REG_SZ, startCommand());
        RegDeleteKeyValueW(HKEY_CURRENT_USER, approvedKey, appName);
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, runKey, appName);
    }
}

void syncStartup() {
    if (isInstalled() && !number(L"StartupOff")) write(runKey, appName, REG_SZ, startCommand());
}
}
