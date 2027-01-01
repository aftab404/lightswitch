// The browsers Lightswitch can be attached to. Until the user attaches one in Setup, nothing of it is read: its windows are
// listed like any other app's.
#include "app.h"
#include <algorithm>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>

namespace browsers {
struct Known {
    const wchar_t *id, *name, *program;
    /// Where its profiles are, if it keeps its history the way Chrome does. Firefox doesn't.
    const wchar_t* data;
    DWORD features;
};
/// Vivaldi's tab strip is a web page itself, which Lightswitch keeps out of.
static constexpr Known known[] = {
    {L"chromium", L"Chromium", L"\\chrome.exe", L"Chromium\\User Data", tabs | history}, // before Chrome, whose program has the same name
    {L"chrome", L"Google Chrome", L"\\chrome.exe", L"Google\\Chrome\\User Data", tabs | history},
    {L"edge", L"Microsoft Edge", L"\\msedge.exe", L"Microsoft\\Edge\\User Data", tabs | history},
    {L"brave", L"Brave", L"\\brave.exe", L"BraveSoftware\\Brave-Browser\\User Data", tabs | history},
    {L"vivaldi", L"Vivaldi", L"\\vivaldi.exe", L"Vivaldi\\User Data", history},
    {L"firefox", L"Firefox", L"\\firefox.exe", nullptr, tabs},
};

static std::wstring lowered(std::wstring text) {
    CharLowerBuffW(text.data(), DWORD(text.size()));
    return text;
}

static const Known* knownBy(const std::wstring& program) {
    for (const Known& it : known)
        if (program.ends_with(it.program) && (it.id != std::wstring_view(L"chromium") || program.find(L"\\chromium\\") != std::wstring::npos)) return &it;
    return nullptr;
}

std::wstring idOf(const std::wstring& program) {
    const Known* its = knownBy(program);
    return its ? its->id : L"";
}

// MARK: What's installed

static std::wstring defaultProgram() {
    wchar_t path[2048] = {};
    DWORD size = 2048;
    return SUCCEEDED(AssocQueryStringW(ASSOCF(0x1000) /* ASSOCF_IS_PROTOCOL */, ASSOCSTR_EXECUTABLE, L"https", nullptr, path, &size)) ? path : L"";
}

/// The programs registered as browsers, for everyone on this PC and for this user.
static std::vector<std::wstring> registered() {
    std::vector<std::wstring> programs;
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        HKEY clients;
        if (RegOpenKeyExW(root, L"Software\\Clients\\StartMenuInternet", 0, KEY_READ, &clients)) continue;
        wchar_t name[256];
        for (DWORD i = 0, size = 256; !RegEnumKeyExW(clients, i, name, &size, nullptr, nullptr, nullptr, nullptr); i++, size = 256) {
            wchar_t command[2048];
            DWORD bytes = sizeof command;
            if (RegGetValueW(clients, (std::wstring(name) + L"\\shell\\open\\command").c_str(), nullptr, RRF_RT_REG_SZ, nullptr, command, &bytes)) continue;
            PathRemoveArgsW(command);
            PathUnquoteSpacesW(command);
            if (PathFileExistsW(command)) programs.push_back(command);
        }
        RegCloseKey(clients);
    }
    return programs;
}

std::vector<Browser> installed(const std::vector<Window>& running) {
    std::vector<std::wstring> programs = registered();
    // One that runs without being registered, like a copy that was only unpacked.
    for (const Window& window : running) programs.push_back(window.program);
    std::vector<Browser> found;
    for (const std::wstring& program : programs) {
        const Known* its = knownBy(lowered(program));
        if (!its || std::any_of(found.begin(), found.end(), [&](const Browser& other) { return other.id == its->id; })) continue;
        found.push_back({its->id, its->name, program, its->features});
    }
    const std::wstring first = idOf(lowered(defaultProgram()));
    std::sort(found.begin(), found.end(), [&](const Browser& a, const Browser& b) {
        return (a.id == first) != (b.id == first) ? a.id == first : a.name < b.name;
    });
    return found;
}

static std::wstring programOf(const std::wstring& id) {
    for (const Browser& browser : installed()) if (browser.id == id) return browser.program;
    return L"";
}

static std::map<std::wstring, std::wstring> iconKeys;

void findIcons() {
    inBackground([] {
        auto found = std::make_shared<std::map<std::wstring, std::wstring>>();
        (*found)[L""] = lowered(defaultProgram());
        for (const Browser& browser : installed()) (*found)[browser.id] = lowered(browser.program);
        onMain([found] { iconKeys = std::move(*found); });
    }, true);
}

std::wstring iconKey(const std::wstring& id) {
    auto found = iconKeys.find(id);
    return found == iconKeys.end() ? L"" : found->second;
}

// MARK: What's turned on

static constexpr wchar_t key[] = L"Software\\Lightswitch\\Browsers";

static std::optional<DWORD> attached(const std::wstring& id) {
    DWORD value = 0, size = sizeof value;
    if (id.empty() || RegGetValueW(HKEY_CURRENT_USER, key, id.c_str(), RRF_RT_REG_DWORD, nullptr, &value, &size)) return std::nullopt;
    return value;
}

bool isAttached(const std::wstring& id) { return attached(id).has_value(); }
bool isOn(Feature feature, const std::wstring& id) { return attached(id).value_or(0) & feature; }

static void set(const std::wstring& id, DWORD features) { RegSetKeyValueW(HKEY_CURRENT_USER, key, id.c_str(), REG_DWORD, &features, sizeof features); }
void attach(const Browser& browser) { set(browser.id, browser.features); }
void detach(const std::wstring& id) { RegDeleteKeyValueW(HKEY_CURRENT_USER, key, id.c_str()); }
void turn(Feature feature, bool on, const std::wstring& id) {
    const DWORD features = attached(id).value_or(0);
    set(id, on ? features | feature : features & ~DWORD(feature));
}

void carryOver(bool hasRunBefore) {
    HKEY browsers;
    DWORD isNew = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &browsers, &isNew)) return;
    RegCloseKey(browsers);
    if (isNew != REG_CREATED_NEW_KEY) return;
    DWORD isOff = 0, size = sizeof isOff;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Lightswitch", L"BrowserTabsOff", RRF_RT_REG_DWORD, nullptr, &isOff, &size);
    if (hasRunBefore && !isOff) for (const Browser& browser : installed()) if (browser.features & tabs) set(browser.id, tabs);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Lightswitch", L"BrowserTabsOff");
}

// MARK: Opening

bool open(const std::wstring& url, const std::wstring& id) {
    // It was typed, or comes from a file, and goes to another program.
    const auto address = web::safeAddress(url);
    if (!address) return false;
    AllowSetForegroundWindow(ASFW_ANY);
    const std::wstring program = id.empty() ? L"" : programOf(id);
    const HINSTANCE result = program.empty() ? ShellExecuteW(nullptr, L"open", address->c_str(), nullptr, nullptr, SW_SHOWNORMAL)
        : ShellExecuteW(nullptr, L"open", program.c_str(), (L"\"" + *address + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    return INT_PTR(result) > 32;
}

std::wstring dataFolder(const std::wstring& id) {
    for (const Known& it : known) {
        PWSTR local = nullptr;
        if (id != it.id || !it.data || FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) continue;
        const std::wstring folder = std::wstring(local) + L"\\" + it.data;
        CoTaskMemFree(local);
        return folder;
    }
    return L"";
}
}

// MARK: Their histories

/// The pages visited most in the attached browsers, which their address bars suggest too. They're read from their histories when
/// the panel opens, if that's turned on, and only ever kept in memory.
namespace history {
std::function<void()> onUpdate = [] {};

/// What was read from each browser, and when its history had last changed then.
struct Read {
    ULONGLONG changed = 0;
    Pages pages;
};
static std::map<std::wstring, Read> histories;
static Pages all;
static std::set<std::wstring> reading;

static void merge() {
    std::vector<Pages> each;
    for (const auto& [id, read] : histories) each.push_back(read.pages);
    all = web::merged(each);
}

const Pages& pages() { return all; }

/// Windows' own copy of SQLite, or nothing if it isn't there.
static const web::Sqlite* sqlite() {
    static const auto loaded = [] {
        web::Sqlite functions = {};
        const HMODULE library = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        bool isComplete = library;
        auto load = [&](auto& function, const char* name) {
            function = library ? reinterpret_cast<std::remove_reference_t<decltype(function)>>(reinterpret_cast<void*>(GetProcAddress(library, name))) : nullptr;
            isComplete = isComplete && function;
        };
        load(functions.open, "sqlite3_open_v2");
        load(functions.prepare, "sqlite3_prepare_v2");
        load(functions.bindInteger, "sqlite3_bind_int64");
        load(functions.step, "sqlite3_step");
        load(functions.text, "sqlite3_column_text");
        load(functions.integer, "sqlite3_column_int64");
        load(functions.finalize, "sqlite3_finalize");
        load(functions.close, "sqlite3_close");
        return std::pair(functions, isComplete);
    }();
    return loaded.second ? &loaded.first : nullptr;
}

static std::string contents(const std::wstring& path) {
    std::string text;
    // The browser may be writing it.
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return text;
    char part[65536];
    for (DWORD count = 0; text.size() < 50'000'000 && ReadFile(file, part, sizeof part, &count, nullptr) && count;) text.append(part, count);
    CloseHandle(file);
    return text;
}

static double now() {
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    return double(ULONGLONG(time.dwHighDateTime) << 32 | time.dwLowDateTime) / 1e7 - 11'644'473'600;
}

/// What's saved of a removed page, so its address isn't written down. It's the same whatever comes after "#", which in Gmail,
/// say, is the message that's open.
std::wstring fingerprint(const std::wstring& url) {
    static const BCRYPT_ALG_HANDLE algorithm = [] {
        BCRYPT_ALG_HANDLE handle = nullptr;
        BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        return handle;
    }();
    std::string text = web::toUTF8(url.substr(0, url.find(L'#')));
    UCHAR hash[32] = {};
    BCryptHash(algorithm, nullptr, 0, reinterpret_cast<PUCHAR>(text.data()), ULONG(text.size()), hash, sizeof hash);
    std::wstring result;
    for (UCHAR byte : hash) result += {L"0123456789abcdef"[byte >> 4], L"0123456789abcdef"[byte & 15]};
    return result;
}

void refresh() {
    if (std::erase_if(histories, [](const auto& entry) { return !browsers::isOn(browsers::history, entry.first); })) merge();
    for (const wchar_t* name : {L"chrome", L"edge", L"brave", L"vivaldi", L"chromium"}) {
        const std::wstring id = name;
        if (!browsers::isOn(browsers::history, id) || !reading.insert(id).second) continue;
        inBackground([id, last = histories.count(id) ? histories[id].changed : 0] {
            // The profile that was used last, which is where pages open.
            const std::wstring folder = browsers::dataFolder(id) + L"\\";
            const std::wstring file = folder + web::fromUTF8(web::lastUsedProfile(contents(folder + L"Local State"))) + L"\\History";
            WIN32_FILE_ATTRIBUTE_DATA details = {};
            const bool exists = GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &details);
            const ULONGLONG changed = ULONGLONG(details.ftLastWriteTime.dwHighDateTime) << 32 | details.ftLastWriteTime.dwLowDateTime;
            auto read = std::make_shared<std::optional<Pages>>();
            if (exists && changed != last && sqlite()) *read = web::readHistory(*sqlite(), web::toUTF8(file), id, now());
            onMain([id, read, changed, exists] {
                reading.erase(id);
                if (!browsers::isOn(browsers::history, id)) return; // turned off meanwhile
                if (*read) {
                    const auto removed = settings::removedPages();
                    std::erase_if(**read, [&](const PagePtr& page) { return web::isRemoved(*page, removed, fingerprint); });
                    histories[id] = {changed, std::move(**read)};
                } else if (exists || !histories.erase(id)) {
                    return; // as before, or the browser was just writing it: next time, then
                }
                merge();
                onUpdate();
            });
        });
    }
}

void remove(const std::wstring& url) {
    for (auto& [id, read] : histories) {
        for (const PagePtr& page : read.pages) {
            if (page->url != url) continue;
            // With the ones that are listed as this one: any of them can be the likeliest the next time.
            for (const std::wstring& twin : page->twins) settings::addRemovedPage(fingerprint(twin), now());
        }
        std::erase_if(read.pages, [&](const PagePtr& page) { return page->url == url; });
    }
    settings::addRemovedPage(fingerprint(url), now());
    merge();
}
}
