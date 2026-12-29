#include "app.h"
#include <commctrl.h>
#include <shellapi.h>
#include <winhttp.h>

namespace about {
static const std::wstring project = L"https://github.com/aftab404/lightswitch";
static const std::wstring site = L"https://aftab404.github.io/lightswitch/";

void openLink(const std::wstring& address) { ShellExecuteW(nullptr, L"open", address.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

int ask(const std::wstring& heading, const std::wstring& text, const std::vector<std::wstring>& buttons) {
    constexpr int firstID = 100;
    std::vector<TASKDIALOG_BUTTON> list;
    for (size_t i = 0; i < buttons.size(); i++) list.push_back({firstID + int(i), buttons[i].c_str()});
    TASKDIALOGCONFIG dialog = {};
    dialog.cbSize = sizeof dialog;
    dialog.hInstance = instance;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_ENABLE_HYPERLINKS | TDF_SIZE_TO_CONTENT;
    dialog.pszWindowTitle = L"Lightswitch";
    dialog.pszMainIcon = MAKEINTRESOURCEW(appIconID);
    dialog.pszMainInstruction = heading.c_str();
    dialog.pszContent = text.c_str();
    dialog.cButtons = UINT(list.size());
    dialog.pButtons = list.data();
    dialog.pfCallback = [](HWND hwnd, UINT message, WPARAM, LPARAM lParam, LONG_PTR) -> HRESULT {
        if (message == TDN_CREATED) SetForegroundWindow(hwnd);
        if (message == TDN_HYPERLINK_CLICKED) openLink(reinterpret_cast<const wchar_t*>(lParam)); // only ever the ones written here
        return S_OK;
    };
    int pressed = 0;
    TaskDialogIndirect(&dialog, &pressed, nullptr, nullptr);
    return pressed >= firstID ? pressed - firstID : -1;
}

void show() {
    ask(L"Lightswitch " LIGHTSWITCH_VERSION_W, L"A fuzzy switcher for windows, browser tabs and apps.\n\nFree and open source under the MIT License.\n"
        L"\u00A9 2026 Aftab Khan\n\n<a href=\"" + site + L"\">aftab404.github.io/lightswitch</a>", {L"OK"});
}

// MARK: Report a Problem

/// "Windows 11 (10.0.26100)".
static std::wstring windowsVersion() {
    OSVERSIONINFOW version = {};
    version.dwOSVersionInfoSize = sizeof version;
    // The usual functions report the version an app was made for.
    using Get = LONG(WINAPI*)(OSVERSIONINFOW*);
    if (auto get = reinterpret_cast<Get>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")))) get(&version);
    const std::wstring number = std::to_wstring(version.dwMajorVersion) + L"." + std::to_wstring(version.dwMinorVersion) + L"." + std::to_wstring(version.dwBuildNumber);
    return (version.dwBuildNumber >= 22000 ? L"Windows 11 (" : L"Windows " + std::to_wstring(version.dwMajorVersion) + L" (") + number + L")";
}

static std::wstring processor() {
    USHORT process = 0, machine = 0;
    IsWow64Process2(GetCurrentProcess(), &process, &machine);
    return machine == IMAGE_FILE_MACHINE_ARM64 ? L"Arm PC" : L"x64 PC";
}

/// Opens a new GitHub issue in the browser with the versions filled in. Nothing is posted until the user submits it there,
/// and it says nothing about their windows, tabs or apps.
void reportProblem() {
    const std::wstring body = L"<!-- Thanks for reporting! Screenshots or a screen recording help: drag them in here. Leave out anything private, "
        L"such as window or tab titles you'd rather not share. -->\n\n### What happened?\n\n\n\n### What did you expect to happen?\n\n\n\n"
        L"### Steps to reproduce\n\n\n\n---\n- Lightswitch " LIGHTSWITCH_VERSION_W L" for Windows\n- " + windowsVersion() + L"\n- " + processor();
    std::wstring encoded;
    for (wchar_t c : body) { // ASCII throughout
        if (iswalnum(c) || c == L'-' || c == L'.' || c == L'_' || c == L'~') encoded += c;
        else {
            wchar_t code[8];
            wsprintfW(code, L"%%%02X", unsigned(c));
            encoded += code;
        }
    }
    openLink(project + L"/issues/new?body=" + encoded);
}

// MARK: Check for Updates

struct Handle {
    HINTERNET handle;
    ~Handle() { if (handle) WinHttpCloseHandle(handle); }
    operator HINTERNET() const { return handle; }
};

struct Answer {
    DWORD status = 0; // 0: GitHub couldn't be reached
    std::string text;
};

/// The only network request Lightswitch makes, and only when the user chooses the menu item. It says which version is asking,
/// which GitHub wants, and nothing else.
static Answer latestRelease() {
    Answer answer;
    Handle session{WinHttpOpen(L"Lightswitch/" LIGHTSWITCH_VERSION_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0)};
    if (!session) return answer;
    WinHttpSetTimeouts(session, 10'000, 10'000, 10'000, 10'000);
    Handle connection{WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0)};
    if (!connection) return answer;
    Handle request{WinHttpOpenRequest(connection, L"GET", L"/repos/aftab404/lightswitch/releases/latest", nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE)};
    if (!request) return answer;
    const wchar_t* headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28";
    if (!WinHttpSendRequest(request, headers, DWORD(-1), nullptr, 0, 0, 0) || !WinHttpReceiveResponse(request, nullptr)) return answer;
    DWORD status = 0, size = sizeof status;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr);
    char part[8192];
    for (DWORD count = 0; answer.text.size() < 4'000'000;) {
        if (!WinHttpReadData(request, part, sizeof part, &count)) return answer;
        if (!count) break;
        answer.text.append(part, count);
    }
    answer.status = status;
    return answer;
}

static void showResult(const Answer& answer) {
    const std::wstring releases = project + L"/releases";
    const Release release = parseRelease(answer.text);
    if (answer.status == 0) {
        ask(L"Couldn't check for updates", L"Lightswitch couldn't reach GitHub. Check your internet connection and try again.", {L"OK"});
    } else if (answer.status != 200 || release.version.empty()) {
        const std::wstring reason = answer.status == 403 || answer.status == 429
            ? L"GitHub only answers so many update checks from one network each hour, and that limit has been reached. Try again later, or look for a newer version on GitHub."
            : L"GitHub's answer couldn't be read. You can look for a newer version there instead.";
        if (ask(L"Couldn't check for updates", reason, {L"OK", L"View Releases"}) == 1) openLink(releases);
    } else if (release.hasInstaller && isNewer(release.version, parseVersion(LIGHTSWITCH_VERSION))) {
        std::wstring version;
        for (int number : release.version) version += (version.empty() ? L"" : L".") + std::to_wstring(number);
        const int pressed = ask(L"Lightswitch " + version + L" is available", L"You have " LIGHTSWITCH_VERSION_W L". Run the downloaded LightswitchSetup.exe to "
            L"update. It keeps your settings and pins.", {L"Download", L"View Release", L"Later"});
        if (pressed == 0) openLink(releases + L"/latest/download/LightswitchSetup.exe");
        if (pressed == 1) openLink(releases + L"/latest");
    } else {
        // The latest release can be for the Mac only.
        ask(L"You're up to date", L"Lightswitch " LIGHTSWITCH_VERSION_W L" is the latest version for Windows.", {L"OK"});
    }
}

void checkForUpdates() {
    static bool isChecking;
    if (isChecking) return;
    isChecking = true;
    inBackground([] {
        const Answer answer = latestRelease();
        onMain([answer] {
            isChecking = false;
            showResult(answer);
        });
    });
}
}
