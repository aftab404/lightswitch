#include "app.h"
#include <algorithm>
#include <map>
#include <mutex>
#include <propsys.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

namespace apps {
std::function<void()> onUpdate = [] {}, onIcon = [] {};

/// An app in the Start menu's list, and what its key is.
struct Entry {
    AppPtr app;
    /// Whether that's its program. Not for one that starts a program with arguments: a web app, a profile of a browser, a
    /// prompt set up for something.
    bool hasProgram = false;
};
static std::vector<Entry> all;
static std::map<std::wstring, AppPtr> byKey;
static ULONGLONG lastRead;
static bool isReading;

static const std::wstring folderPrefix = L"shell:AppsFolder\\";

static std::wstring lowered(std::wstring text) {
    CharLowerBuffW(text.data(), DWORD(text.size()));
    return text;
}
static std::wstring textOf(IShellItem* item, SIGDN form) {
    PWSTR text = nullptr;
    if (FAILED(item->GetDisplayName(form, &text)) || !text) return L"";
    std::wstring result = text;
    CoTaskMemFree(text);
    return result;
}
static std::wstring textOf(IShellItem2* item, const wchar_t* property) {
    PWSTR text = nullptr;
    PROPERTYKEY key;
    if (!item || FAILED(PSGetPropertyKeyFromName(property, &key)) || FAILED(item->GetString(key, &text)) || !text) return L"";
    std::wstring result = text;
    CoTaskMemFree(text);
    return result;
}

/// "Google Chrome" for chrome.exe, from the file's version details.
static std::wstring describe(const std::wstring& path) {
    DWORD handle = 0;
    std::vector<BYTE> data(GetFileVersionInfoSizeW(path.c_str(), &handle));
    if (!data.empty() && GetFileVersionInfoW(path.c_str(), 0, DWORD(data.size()), data.data())) {
        struct { WORD language, codePage; }* translation = nullptr;
        UINT size = 0;
        if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &size) && size >= 4) {
            wchar_t block[64];
            wsprintfW(block, L"\\StringFileInfo\\%04x%04x\\FileDescription", translation->language, translation->codePage);
            wchar_t* text = nullptr;
            if (VerQueryValueW(data.data(), block, reinterpret_cast<void**>(&text), &size) && size > 1 && *text) return text;
        }
    }
    std::wstring name = PathFindFileNameW(path.c_str());
    if (lowered(name).ends_with(L".exe")) name.erase(name.size() - 4);
    return name.empty() ? L"App" : name;
}

// MARK: The list

static const std::wstring explorerID = L"Microsoft.Windows.Explorer";

static Entry entry(const std::wstring& name, const std::wstring& id, const std::wstring& launch, const std::wstring& target, bool hasProgram) {
    auto app = std::make_shared<App>();
    app->key = hasProgram ? lowered(target) : id;
    app->launch = launch;
    app->name = name;
    const size_t slash = target.starts_with(L"::") ? std::wstring::npos : target.rfind(L'\\');
    app->detail = slash == std::wstring::npos ? L"App" : target.substr(0, slash);
    std::wstring search = name;
    if (hasProgram) {
        const std::wstring program = target.substr(slash + 1, target.size() - slash - 5); // without ".exe"
        if (lowered(program) != lowered(name)) search += L" " + program;
    }
    app->searchText = fuzzy::Text(chars::decode(search));
    return {app, hasProgram};
}

static std::vector<Entry> read() {
    std::vector<Entry> found;
    Com<IShellItem> folder, item;
    Com<IEnumShellItems> items;
    if (SUCCEEDED(SHCreateItemFromParsingName(L"shell:AppsFolder", nullptr, IID_IShellItem, folder.putVoid())))
        folder->BindToHandler(nullptr, BHID_EnumItems, IID_IEnumShellItems, items.putVoid());
    while (items && items->Next(1, item.put(), nullptr) == S_OK) {
        Com<IShellItem2> details;
        item->QueryInterface(IID_IShellItem2, details.putVoid());
        const std::wstring name = textOf(item.p, SIGDN_NORMALDISPLAY), id = textOf(item.p, SIGDN_PARENTRELATIVEPARSING);
        const std::wstring target = textOf(details.p, L"System.Link.TargetParsingPath");
        if (!isApp(name, id, target)) continue;
        const bool hasProgram = lowered(target).ends_with(L".exe") && textOf(details.p, L"System.Link.Arguments").empty();
        found.push_back(entry(name, id, folderPrefix + id, target, hasProgram));
    }
    // Always there, like the Finder on the Mac, even if its shortcut isn't.
    wchar_t windows[MAX_PATH] = {};
    GetWindowsDirectoryW(windows, MAX_PATH);
    const std::wstring explorer = std::wstring(windows) + L"\\explorer.exe";
    if (std::none_of(found.begin(), found.end(), [&](const Entry& entry) { return entry.app->key == explorerID || entry.app->key == lowered(explorer); }))
        found.push_back(entry(L"File Explorer", L"", explorer, explorer, true));
    std::sort(found.begin(), found.end(), [](const Entry& a, const Entry& b) {
        return StrCmpLogicalW(a.app->name.c_str(), b.app->name.c_str()) < 0;
    });
    return found;
}

void refreshIfStale() {
    if (isReading || (lastRead && GetTickCount64() - lastRead < 60'000)) return;
    isReading = true;
    inBackground([] {
        auto found = std::make_shared<std::vector<Entry>>(read());
        onMain([found] {
            all = std::move(*found);
            byKey.clear();
            for (const Entry& entry : all) {
                // Several shortcuts can lead to one program. The one named like it stands for it.
                AppPtr& known = byKey[entry.app->key];
                if (!known || (entry.hasProgram && entry.app->name == describe(entry.app->key))) known = entry.app;
            }
            lastRead = GetTickCount64();
            isReading = false;
            onUpdate();
        });
    }, true);
}

std::vector<AppPtr> launchable(const std::vector<Window>& windows) {
    // By name too: many programs start through an updater, so the Start menu has another file than the one that runs.
    std::set<std::wstring> running;
    for (const Window& window : windows) running.insert({window.app, lowered(window.appName)});
    std::vector<AppPtr> result;
    std::set<std::wstring> seen;
    for (const Entry& entry : all) {
        const std::wstring name = lowered(entry.app->name);
        if (running.count(entry.app->key) || running.count(name) || name == L"lightswitch") continue;
        if (seen.insert(entry.app->key).second) result.push_back(entry.app);
    }
    return result;
}

std::wstring keyOf(const std::wstring& id, const std::wstring& program) {
    for (const Entry& entry : all) if (!id.empty() && entry.app->launch == folderPrefix + id) return entry.app->key;
    // File Explorer's entry doesn't say which program it is.
    return program.ends_with(L"\\explorer.exe") && byKey.count(explorerID) ? explorerID : L"";
}

// MARK: Names

std::wstring name(const std::wstring& key, const std::wstring& path) {
    auto known = byKey.find(key);
    if (known != byKey.end()) return known->second->name;
    static std::map<std::wstring, std::wstring> described;
    auto found = described.find(path);
    if (found == described.end()) found = described.emplace(path, describe(path)).first;
    return found->second;
}

// MARK: Opening

void open(const App& app) {
    auto known = byKey.find(app.key);
    const std::wstring target = !app.launch.empty() ? app.launch : known != byKey.end() ? known->second->launch : app.key;
    AllowSetForegroundWindow(ASFW_ANY);
    if (INT_PTR(ShellExecuteW(nullptr, nullptr, target.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) MessageBeep(MB_ICONWARNING);
}

// MARK: Icons

/// The pixels of `bitmap`, with their colours multiplied by their alpha whichever way it has them.
static Icon pixelsOf(HBITMAP bitmap) {
    BITMAP info = {};
    Icon icon;
    if (!GetObjectW(bitmap, sizeof info, &info) || info.bmWidth <= 0 || info.bmHeight == 0) return icon;
    icon.width = UINT32(info.bmWidth), icon.height = UINT32(std::abs(info.bmHeight));
    icon.pixels.resize(size_t(icon.width) * icon.height);
    BITMAPINFO format = {};
    format.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(icon.width), -LONG(icon.height), 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    HDC screen = GetDC(nullptr);
    const int lines = GetDIBits(screen, bitmap, 0, icon.height, icon.pixels.data(), &format, DIB_RGB_COLORS);
    ReleaseDC(nullptr, screen);
    if (!lines) return {};
    bool hasAlpha = false, isStraight = false;
    for (UINT32 pixel : icon.pixels) {
        const UINT32 a = pixel >> 24;
        hasAlpha |= a > 0;
        isStraight |= (pixel & 0xFF) > a || (pixel >> 8 & 0xFF) > a || (pixel >> 16 & 0xFF) > a;
    }
    for (UINT32& pixel : icon.pixels) {
        if (!hasAlpha) pixel |= 0xFF000000;
        if (!hasAlpha || !isStraight) continue;
        const UINT32 a = pixel >> 24;
        auto part = [&](int shift) { return ((pixel >> shift & 0xFF) * a / 255) << shift; };
        pixel = a << 24 | part(0) | part(8) | part(16);
    }
    return icon;
}

static Icon pixelsOf(HICON source, int size) {
    // Drawn on black and on white: what differs is how see-through it is, for icons with and without an alpha channel.
    BITMAPINFO format = {};
    format.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    Icon icon;
    icon.width = icon.height = UINT32(size);
    icon.pixels.resize(size_t(size) * size);
    std::vector<UINT32> drawn[2];
    HDC context = CreateCompatibleDC(nullptr);
    for (int i = 0; i < 2; i++) {
        UINT32* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(context, &format, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
        if (!bitmap) break;
        HGDIOBJ before = SelectObject(context, bitmap);
        std::fill_n(bits, icon.pixels.size(), i ? 0xFFFFFF : 0);
        DrawIconEx(context, 0, 0, source, size, size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        drawn[i].assign(bits, bits + icon.pixels.size());
        SelectObject(context, before);
        DeleteObject(bitmap);
    }
    DeleteDC(context);
    if (drawn[1].empty()) return {};
    for (size_t i = 0; i < icon.pixels.size(); i++) {
        const UINT32 black = drawn[0][i] & 0xFFFFFF, white = drawn[1][i] & 0xFFFFFF;
        const UINT32 alpha = 255 - std::min(255u, (white >> 8 & 0xFF) - std::min(white >> 8 & 0xFF, black >> 8 & 0xFF));
        icon.pixels[i] = alpha << 24 | black;
    }
    return icon;
}

static Icon readIcon(const std::wstring& source, int size) {
    static std::mutex reading; // one at a time: several at once can come back black
    std::lock_guard guard(reading);
    Com<IShellItemImageFactory> images;
    HBITMAP bitmap = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(source.c_str(), nullptr, IID_IShellItemImageFactory, images.putVoid()))
        && SUCCEEDED(images->GetImage({size, size}, SIIGBF_ICONONLY, &bitmap)) && bitmap) {
        Icon icon = pixelsOf(bitmap);
        DeleteObject(bitmap);
        if (icon.width >= 8) return icon; // not just an empty dot
    }
    SHFILEINFOW file = {};
    if (!SHGetFileInfoW(source.c_str(), 0, &file, sizeof file, SHGFI_ICON | SHGFI_LARGEICON) || !file.hIcon) {
        SHSTOCKICONINFO stock = {};
        stock.cbSize = sizeof stock;
        SHGetStockIconInfo(SIID_APPLICATION, SHGSI_ICON | SHGSI_LARGEICON, &stock);
        file.hIcon = stock.hIcon;
    }
    if (!file.hIcon) return {};
    Icon icon = pixelsOf(file.hIcon, size);
    DestroyIcon(file.hIcon);
    return icon;
}

const Icon* icon(const std::wstring& key, int size) {
    if (key.empty()) return nullptr; // a browser that isn't found (yet): with no name, it'd be the icon of the apps folder
    static std::map<std::wstring, Icon> icons;
    static int iconSize;
    if (size != iconSize) icons.clear(); // a screen with another scale
    iconSize = size;
    auto known = icons.find(key);
    if (known != icons.end()) return known->second.pixels.empty() ? nullptr : &known->second;
    icons[key]; // it's being read
    auto app = byKey.find(key);
    const std::wstring source = app != byKey.end() ? app->second->launch
        : key.find(L'\\') == std::wstring::npos ? folderPrefix + key : key;
    inBackground([key, source, size] {
        auto icon = std::make_shared<Icon>(readIcon(source, size));
        onMain([key, icon, size] {
            if (size != iconSize) return;
            icons[key] = std::move(*icon);
            onIcon();
        });
    }, true);
    return nullptr;
}
}
