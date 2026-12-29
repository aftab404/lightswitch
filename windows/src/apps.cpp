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

/// Start menu folders also have manuals, websites and uninstallers in them.
static bool isApp(const std::wstring& name, const std::wstring& id, const std::wstring& target) {
    if (name.empty() || id.empty() || lowered(name).starts_with(L"uninstall ")) return false;
    if (id.starts_with(L"http:") || id.starts_with(L"https:")) return false;
    if (target.empty()) return true;
    const std::wstring type = lowered(PathFindExtensionW(target.c_str())), file = lowered(PathFindFileNameW(target.c_str()));
    if (file.starts_with(L"unins")) return false;
    return type == L".exe" || type == L".msc" || type == L".bat" || type == L".cmd" || type == L".cpl";
}

static std::vector<Entry> read() {
    std::vector<Entry> found;
    Com<IShellItem> folder;
    Com<IEnumShellItems> items;
    if (FAILED(SHCreateItemFromParsingName(L"shell:AppsFolder", nullptr, IID_IShellItem, folder.putVoid()))) return found;
    if (FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_IEnumShellItems, items.putVoid()))) return found;
    for (Com<IShellItem> item; items->Next(1, item.put(), nullptr) == S_OK;) {
        Com<IShellItem2> details;
        item->QueryInterface(IID_IShellItem2, details.putVoid());
        const std::wstring name = textOf(item.p, SIGDN_NORMALDISPLAY), id = textOf(item.p, SIGDN_PARENTRELATIVEPARSING);
        const std::wstring target = textOf(details.p, L"System.Link.TargetParsingPath");
        if (!isApp(name, id, target)) continue;

        Entry entry;
        entry.hasProgram = lowered(target).ends_with(L".exe") && textOf(details.p, L"System.Link.Arguments").empty();
        auto app = std::make_shared<App>();
        app->key = entry.hasProgram ? lowered(target) : id;
        app->launchID = id;
        app->name = name;
        wchar_t place[MAX_PATH] = {};
        wcsncpy(place, target.c_str(), MAX_PATH - 1);
        PathRemoveFileSpecW(place);
        app->detail = *place ? place : L"App";
        std::wstring search = name;
        if (entry.hasProgram) {
            wchar_t program[MAX_PATH] = {};
            wcsncpy(program, PathFindFileNameW(target.c_str()), MAX_PATH - 1);
            PathRemoveExtensionW(program);
            if (lowered(program) != lowered(name)) search += std::wstring(L" ") + program;
        }
        app->searchText = fuzzy::Text(chars::decode(search));
        entry.app = app;
        found.push_back(std::move(entry));
    }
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
    for (const Entry& entry : all) if (!id.empty() && entry.app->launchID == id) return entry.app->key;
    // File Explorer's entry doesn't say which program it is.
    const std::wstring explorer = L"Microsoft.Windows.Explorer";
    return program.ends_with(L"\\explorer.exe") && byKey.count(explorer) ? explorer : L"";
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
    std::wstring target = app.launchID.empty() ? app.key : folderPrefix + app.launchID;
    auto known = byKey.find(app.key);
    if (app.launchID.empty() && known != byKey.end()) target = folderPrefix + known->second->launchID;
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
    static std::map<std::wstring, Icon> icons;
    static int iconSize;
    if (size != iconSize) icons.clear(); // a screen with another scale
    iconSize = size;
    auto known = icons.find(key);
    if (known != icons.end()) return known->second.pixels.empty() ? nullptr : &known->second;
    icons[key]; // it's being read
    auto app = byKey.find(key);
    const std::wstring source = app != byKey.end() ? folderPrefix + app->second->launchID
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
