// Checks the search, pins, selection and history with made-up windows, tabs and apps. build.sh runs it; it needs no Windows:
//   c++ -std=c++20 -Isrc -o /tmp/check check.cpp src/fuzzy.cpp src/model.cpp && /tmp/check
#include "model.h"
#include <clocale>
#include <cstdio>
#include <random>

static int failed = 0;
static void check(const char* what, bool ok) {
    if (!ok) failed++;
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

static Window window(uintptr_t hwnd, const std::wstring& app, const std::wstring& title) {
    Window window;
    window.hwnd = hwnd, window.pid = 1, window.app = window.appName = app, window.title = title;
    return window;
}
static Tabs tabs(uintptr_t hwnd, const std::vector<std::wstring>& titles, size_t active = 0, uint32_t pid = 1, std::wstring idPrefix = L"t") {
    Tabs result;
    for (size_t i = 0; i < titles.size(); i++) {
        auto tab = std::make_shared<Tab>();
        tab->app = tab->browserName = L"Chrome", tab->pid = pid, tab->hwnd = hwnd, tab->index = int(i);
        tab->id = idPrefix + titles[i], tab->active = i == active, tab->title = titles[i];
        tab->prepare();
        result.push_back(tab);
    }
    return result;
}
static AppPtr app(const std::wstring& name) {
    auto app = std::make_shared<App>();
    app->key = app->name = name, app->searchText = fuzzy::Text(chars::decode(name));
    return app;
}

static Model model;
static std::vector<std::wstring> went;
static std::vector<std::wstring> titles() {
    std::vector<std::wstring> titles;
    for (const Row& row : model.results()) titles.push_back(row.title);
    return titles;
}
static std::wstring selected() { return model.results().empty() ? L"-" : model.results()[model.selection()].title; }
static std::wstring first(const std::wstring& query) {
    model.setQuery(query);
    return model.results().empty() ? L"-" : model.results()[0].title;
}
static void select(const std::wstring& title) {
    for (size_t i = 0; i < model.results().size(); i++) if (model.results()[i].title == title) return model.select(int(i));
    check("the row to select is there", false);
}
static void open(std::vector<Window> windows, Tabs tabs = {}) {
    model.prepareForShow();
    model.setItems(std::move(windows));
    if (!tabs.empty()) model.setTabs(L"Chrome", tabs);
}

static void checkSearch() {
    model.setApps({app(L"Calculator"), app(L"Calendar"), app(L"Spotify")});
    open({window(1, L"Cursor", L"webshop"), window(2, L"Cursor", L"api-server"), window(3, L"Notepad", L"Q4 roadmap"),
          window(4, L"Chrome", L"Sprint board"), window(5, L"Outlook", L"Inbox"), window(6, L"Terminal", L"")},
         tabs(4, {L"Sprint board", L"Jira issues", L"Coffee near me"}));
    check("a word start", first(L"road") == L"Q4 roadmap");
    check("initials", first(L"qr") == L"Q4 roadmap");
    check("title and app", first(L"api cursor") == L"api-server");
    check("app name run into the title", first(L"crweb") == L"webshop" && first(L"cursorapi") == L"api-server");
    check("browser name run into a tab's title", first(L"chromejira") == L"Jira issues");
    check("a typo", first(L"webhsop") == L"webshop" && first(L"jria") == L"Jira issues" && first(L"spotfy") == L"Spotify");
    check("a typo in an app name run into a title", first(L"cfrwebshop") == L"webshop");
    check("a typo in one word ranks above looser guesses", first(L"cusror") == L"webshop" && titles()[1] == L"api-server");
    check("a match as typed ranks above one with a typo", first(L"cal") == L"Calendar" && first(L"calc") == L"Calculator");
    check("no match", first(L"zzzz") == L"-" && model.noMatches() == L"No matching windows, tabs or apps");
    model.setQuery(L"web cur");
    check("both lines' hits", model.results()[0].titleHits == std::set{0, 1, 2} && model.results()[0].subtitleHits == std::set{0, 1, 2});
    first(L"term");
    check("a window without a title matches its app's name once", titles()[0] == L"Terminal" && first(L"terminalterm") == L"-");
    model.setQuery(L"ca");
    check("apps come after windows and tabs", model.firstAppIndex() >= 0 && model.results().back().kind == Row::Kind::App);

    std::vector<std::wstring> many;
    for (int i = 0; i < 40; i++) many.push_back(L"Page " + std::to_wstring(i));
    open({window(4, L"Chrome", L"Page 0")}, tabs(4, many));
    model.setQuery(L"page");
    check("at most ten tabs that aren't their window's current one", model.results().size() == 11);
    open({window(1, L"Notepad", L"Co gi moi")});
    check("an accent typed as a character of its own", first(L"co\u0301") == L"Co gi moi");
    check("an invisible space that was pasted along", first(L"\u200Bmoi") == L"Co gi moi");
#ifdef _WIN32
    open({window(1, L"Notepad", L"Übersicht Café")});
    check("accents", first(L"uber cafe") == L"Übersicht Café");
#endif
    model.setApps({});
}

static void checkSelection() {
    std::vector<Window> windows{window(1, L"Chrome", L"Inbox - Chrome"), window(2, L"Terminal", L"zsh"), window(3, L"Cursor", L"webshop")};
    windows[0].isCurrent = true, windows[1].isPrevious = true;
    open(windows);
    check("the window you came from is selected", selected() == L"zsh");
    model.setTabs(L"Chrome", tabs(1, {L"Docs", L"Inbox", L"Jira"}, 1));
    check("still, once the tabs are in, the current one first", selected() == L"zsh" && titles()[0] == L"Inbox");
    windows[0].visitedTabs = {{L"Inbox - Chrome", L""}, {L"Jira - Chrome", L""}};
    open(windows, tabs(1, {L"Docs", L"Inbox", L"Jira"}, 1));
    check("or the tab you were on before in the same window", selected() == L"Jira" && titles()[1] == L"Jira");
    model.move(-1);
    model.move(-1);
    check("moving wraps around", selected() == L"webshop");
    model.setTabs(L"Chrome", tabs(1, {L"Docs", L"Inbox"}, 1));
    check("a list that changes keeps the row you're on", selected() == L"webshop");
    model.setQuery(L"doc");
    model.cancel();
    check("Esc clears the query first", model.query().empty() && !model.results().empty());
}

static void checkPins() {
    std::vector<std::wstring> pages{L"Home", L"Jira", L"Docs"};
    const std::vector<Window> base{window(9, L"Chrome", L"Home"), window(1, L"Terminal", L"zsh"), window(2, L"Notes", L"Ideas"),
                                   window(3, L"Cursor", L"webshop"), window(4, L"Cursor", L"api")};
    std::vector<Pin> saved;
    model.onPinsChange = [&](const std::vector<Pin>& pins) { saved = pins; };
    model.onConfirm = [&](const Window& window) { went.push_back(L"window " + window.title); };
    model.onSwitchToTab = [&](const Tab& tab) { went.push_back(L"tab " + tab.title); };
    model.onOpen = [&](const App& app) { went.push_back(L"open " + app.name); };
    auto pick = [&](int number) { went.clear(); model.pick(number); return went.empty() ? L"" : went.back(); };
    auto starts = [&](std::vector<std::wstring> expected) {
        auto all = titles();
        return all.size() >= expected.size() && std::equal(expected.begin(), expected.end(), all.begin());
    };

    open(base, tabs(9, pages));
    const auto plain = titles();
    for (const wchar_t* title : {L"Ideas", L"zsh", L"Jira"}) select(title), model.togglePin();
    check("pinned rows go first, in the order they were pinned, and nothing is lost",
          starts({L"Ideas", L"zsh", L"Jira"}) && titles().size() == plain.size() && selected() == L"Jira");
    check("pinned rows show their numbers", model.numberOfRow(2, false) == 3 && model.numberOfRow(3, false) == 0 && model.numberOfRow(3, true) == 4);
    open(base, tabs(9, pages));
    check("numbers go to their rows", pick(1) == L"window Ideas" && pick(3) == L"tab Jira" && pick(4) == L"tab Home");

    went.clear();
    model.prepareForShow();
    model.setUnreadBrowsers({L"Chrome"});
    model.pick(3);
    model.setItems(base);
    check("a pinned tab's number waits for the browser", went.empty());
    model.setTabs(L"Chrome", tabs(9, pages));
    model.setUnreadBrowsers({});
    check("and then goes to it, once", went == std::vector<std::wstring>{L"tab Jira"});

    open({window(9, L"Chrome", L"Home"), window(1, L"Terminal", L"vim"), window(2, L"Notes", L"Ideas")}, tabs(9, pages));
    check("a pin follows its window to another title", starts({L"Ideas", L"vim", L"Jira"}) && saved[1].title == L"vim");
    auto restarted = window(77, L"Terminal", L"vim");
    restarted.pid = 2;
    open({window(9, L"Chrome", L"Home"), window(76, L"Terminal", L"other"), restarted}, tabs(9, pages, 0, 2, L"new"));
    check("after a restart it's found by title, tabs too", starts({L"Notes", L"vim", L"Jira"}) && saved[1].hwnd == 77 && saved[2].tabID == L"newJira");
    check("an app that isn't running keeps its number and opens", pick(1) == L"open Notes");
    open(base, tabs(9, {L"Home"}, 0, 2, L"new"));
    check("a tab that's gone: its browser", starts({L"Ideas", L"zsh", L"Home"}));

    // Closing
    open(base, tabs(9, pages));
    std::vector<uintptr_t> closing;
    model.onCloseWindow = [&](const Window& window) { closing.push_back(window.hwnd); };
    select(L"zsh");
    model.closeSelected();
    model.closeSelected();
    check("closing twice closes once", closing.size() == 1);
    model.windowClosed(1);
    check("a closed window is unpinned, and the next row takes its place", saved.size() == 2 && starts({L"Ideas", L"Jira"}) && selected() == L"Jira");
    model.windowClosed(2);
    check("one that closed by itself stays pinned", saved.size() == 2 && starts({L"Notes", L"Jira"}) && selected() == L"Jira");
    model.onCloseTab = [&](const Tab& tab) { model.tabClosed(tab, true, tabs(9, {L"Home", L"Docs"})); };
    model.closeSelected();
    check("a closed tab is unpinned", saved.size() == 1 && titles()[1] == L"Home" && selected() == L"Home");
    model.select(0);
    model.togglePin();
    check("unpinning", saved.empty());

    // Before the list is there
    went.clear();
    model.prepareForShow(), model.move(1), model.confirm(), model.setItems(base);
    check("moving and Enter wait for the list", went == std::vector<std::wstring>{L"window zsh"});
    went.clear();
    model.prepareForShow(), model.move(1), model.setQuery(L"cursor"), model.setItems(base);
    check("moving before typing doesn't leave the best match", model.selection() == 0);
    auto early = [&](auto press) {
        went.clear();
        model.prepareForShow(), press(), model.setItems(base), model.setUnreadBrowsers({});
        return went;
    };
    using Went = std::vector<std::wstring>;
    check("a number pressed after moving still counts", early([&] { model.move(1), model.pick(3); }) == Went{L"window Ideas"});
    check("of a number and Enter only the first goes", early([&] { model.pick(3), model.confirm(); }) == Went{L"window Ideas"}
          && early([&] { model.confirm(), model.pick(3); }) == Went{L"window Home"});
    check("nor does a number after moving and Enter", early([&] { model.move(1), model.confirm(), model.pick(3); }) == Went{L"window zsh"});
    check("moving after them changes nothing", early([&] { model.confirm(), model.move(1); }) == Went{L"window Home"}
          && early([&] { model.pick(3), model.move(1); }) == Went{L"window Ideas"});
    early([] {});
    const int start = model.selection();
    early([&] { model.move(1), model.pick(9); });
    const int moved = model.selection();
    model.setItems(base);
    check("a number without a row leaves the selection where it was moved, once", went.empty() && moved == start + 1 && model.selection() == moved);

    // No window open
    model.setApps({app(L"Word")});
    open(base);
    select(L"zsh"), model.togglePin();
    open({});
    check("with no window open, pins keep their rows and numbers", starts({L"Terminal"}) && pick(1) == L"open Terminal");
    model.setQuery(L"word"), model.togglePin();
    check("and an app can be pinned", saved.size() == 2);
    open({window(3, L"Cursor", L"webshop")});
    model.windowClosed(3);
    check("and after the last window closes", starts({L"Terminal", L"Word"}));
    model.setPins({}), model.setApps({});

    // Closes that take long, and tabs that aren't there yet
    open(base);
    select(L"webshop"), model.togglePin();
    closing.clear();
    model.closeSelected(), model.closeEnded(model.results()[0].id), model.closeSelected(), model.closeSelected();
    check("a close that came to nothing can be tried again, once", closing.size() == 2);
    model.closeEnded(model.results()[0].id);
    model.windowClosed(3);
    check("a window that took long to close is unpinned too", saved.empty() && selected() == L"Home");
    model.prepareForShow(), model.setUnreadBrowsers({L"Chrome"}), model.setItems(base);
    closing.clear(), select(L"Home"), model.closeSelected();
    check("a browser's window isn't closed before its tabs are in", closing.empty());
    model.setUnreadBrowsers({}), model.closeSelected();
    check("but is if they couldn't be read", closing.size() == 1);
    std::vector<Window> only{window(9, L"Chrome", L"Home")};
    only[0].isCurrent = true, only[0].visitedTabs = {{L"Home", L""}, {L"Jira", L""}};
    model.prepareForShow(), model.setUnreadBrowsers({L"Chrome"}), model.setItems(only);
    model.closeSelected(), model.setTabs(L"Chrome", tabs(9, pages));
    check("and the selection stays on the tab it showed", selected() == L"Home");
    Tabs apart = tabs(9, {L"Jira"});
    apart.push_back(tabs(8, {L"Bank"})[0]);
    open({window(9, L"Chrome", L"Jira"), window(2, L"Notes", L"Ideas"), window(8, L"Chrome", L"Bank")}, apart);
    select(L"Jira"), model.togglePin();
    model.onCloseTab = [](const Tab&) {};
    model.closeSelected(), model.windowClosed(9), model.tabClosed(*apart[0], true, tabs(8, {L"Bank"}));
    check("a pinned tab that takes its window along leaves the selection in its place", saved.empty() && selected() == L"Ideas");

    // Programs with each version in a folder of its own
    auto versioned = [](const std::wstring& key, const std::wstring& name, const std::wstring& title) {
        Window window = ::window(2, key, title);
        window.appName = name;
        return window;
    };
    Pin chatter;
    chatter.kind = Pin::Kind::Window, chatter.app = L"c:\\chatter\\app-1.0.9100\\chatter.exe", chatter.appName = L"Chatter", chatter.title = L"General";
    model.setPins({chatter});
    open({window(1, L"Terminal", L"zsh"), versioned(L"c:\\chatter\\app-1.0.9101\\chatter.exe", L"Chatter", L"General")});
    check("a pin finds its app's next version", starts({L"General", L"zsh"}) && model.pins()[0].app == L"c:\\chatter\\app-1.0.9101\\chatter.exe");
    Pin beside = chatter;
    beside.app = L"c:\\chatter\\app-1.0.9101\\chatter.exe", beside.title = L"Other";
    model.setPins({chatter, beside});
    open({window(1, L"Terminal", L"zsh"), versioned(beside.app, L"Chatter", L"Other")});
    check("but not one installed beside it, with a pin of its own", model.pins()[0].app == chatter.app && model.pins()[1].app == beside.app);
    model.setPins({chatter, chatter});
    open({window(1, L"Terminal", L"zsh"), versioned(beside.app, L"Chatter", L"General")});
    check("all pins on a version move to the next", model.pins()[0].app == beside.app && model.pins()[1].app == beside.app);
    chatter.app = L"c:\\a\\electron.exe", chatter.appName = L"Electron";
    model.setPins({chatter});
    open({window(1, L"Terminal", L"zsh"), versioned(L"c:\\b\\electron.exe", L"Electron", L"Other")});
    check("not another program of the same name", model.pins()[0].app == L"c:\\a\\electron.exe");
    chatter.app = L"process 10", chatter.appName = L"App";
    model.setPins({chatter});
    open({window(1, L"Terminal", L"zsh"), versioned(L"process 20", L"App", L"Other")});
    check("nor another process that wouldn't say what it is", model.pins()[0].app == L"process 10");
    model.setPins({});

    // Whatever happens, rows are unique, each pin has one, and pins come first.
    std::mt19937 random(1);
    auto chance = [&](int n) { return int(random() % unsigned(n)); };
    bool ok = true;
    for (int round = 0; round < 3000 && ok; round++) {
        std::vector<Window> windows;
        const wchar_t* apps[] = {L"Chrome", L"Terminal", L"Notes", L"Cursor"};
        const wchar_t* names[] = {L"a", L"b", L"c", L""};
        for (int i = chance(9); i >= 0; i--) windows.push_back(window(uintptr_t(i + 1), apps[(i + chance(2)) % 4], names[chance(4)]));
        for (Window& window : windows) window.isMinimized = chance(4) == 0;
        Tabs open;
        for (const Window& window : windows)
            if (window.app == L"Chrome" && chance(2)) for (TabPtr tab : tabs(window.hwnd, {L"a", L"b", L"c"}, chance(3), 1 + chance(2))) open.push_back(tab);
        model.prepareForShow();
        model.setItems(windows);
        model.setTabs(L"Chrome", open);
        for (int step = 0; step < 6 && ok; step++) {
            if (!model.results().empty()) model.select(chance(int(model.results().size())));
            switch (chance(5)) {
            case 0: model.togglePin(); break;
            case 1: model.windowClosed(uintptr_t(1 + chance(9))); break;
            case 2: model.setMinimized(uintptr_t(1 + chance(9)), chance(2)); break;
            case 3: model.setQuery(chance(2) ? L"a" : L""); break;
            case 4: model.togglePin(); model.move(chance(5) - 2); break;
            }
            std::set<std::wstring> ids;
            size_t pinned = 0;
            for (const Row& row : model.results()) ids.insert(row.id), pinned += row.isPinned;
            ok = ids.size() == model.results().size() && model.pins().size() <= Pin::limit
                && (model.results().empty() || model.selection() < int(model.results().size()));
            if (model.query().empty())
                for (size_t i = 0; i < model.results().size(); i++) ok = ok && model.results()[i].isPinned == (i < model.pins().size());
        }
    }
    check("3,000 random lists with pinning, closing and minimizing", ok);
}

static void checkHistory() {
    VisitHistory history;
    history.record({1, {}});
    history.record({2, VisitedTab{L"Inbox - Google Chrome", L""}});
    history.record({2, VisitedTab{L"Jira - Google Chrome", L""}});
    history.record({3, {}});
    std::vector<Window> windows{window(4, L"A", L"never visited"), window(1, L"A", L"one"), window(2, L"Chrome", L"Jira"), window(3, L"B", L"three")};
    auto order = [&](uintptr_t current) {
        std::vector<Window> arranged = windows;
        history.arrange(arranged, current);
        return arranged;
    };
    auto arranged = order(3);
    check("most recent first, then the rest", arranged[0].hwnd == 3 && arranged[1].hwnd == 2 && arranged[2].hwnd == 1 && arranged[3].hwnd == 4);
    check("where you came from, and its tab", arranged[0].isCurrent && arranged[1].isPrevious && arranged[1].visitedTabs[0].title == L"Jira - Google Chrome");
    windows[2].isMinimized = true;
    arranged = order(3);
    check("minimized windows go last, and you didn't come from there", arranged[3].hwnd == 2 && arranged[1].isPrevious && arranged[1].hwnd == 1);
    windows[2].isMinimized = false;
    history.record({2, VisitedTab{L"Jira", L"id-7"}});
    arranged = order(2);
    check("the tabs you were on in this window, newest first", arranged[0].visitedTabs.size() == 1 && arranged[0].visitedTabs[0].id == L"id-7");
    history.record({2, VisitedTab{L"Inbox", L""}});
    arranged = order(2);
    check("a tab read again isn't listed twice", arranged[0].visitedTabs.size() == 2 && arranged[0].visitedTabs[1].id == L"id-7");
    history.forget(3);
    check("a closed window is forgotten", history.visits()[1].hwnd == 2 && order(2)[1].hwnd == 1);

    const Tabs open = tabs(1, {L"Inbox", L"Inbox - old"}, 1);
    check("Edge's window title", VisitedTab{L"Inbox and 1 more page - Personal - Microsoft Edge", L""}.find(open) == open[0]);
    check("Firefox's, and the closest fit", VisitedTab{L"Inbox - old \u2014 Mozilla Firefox", L""}.find(open) == open[1]);
}

static void checkApps() {
    check("Start menu apps", isApp(L"Paint", L"x", L"C:\\Windows\\mspaint.exe") && isApp(L"Calculator", L"Microsoft.WindowsCalculator_8wekyb3d8bbwe!App", L"")
        && isApp(L"Services", L"x", L"C:\\Windows\\system32\\services.msc") && isApp(L"Tool", L"x", L"C:\\Tools\\Tool.appref-ms"));
    check("places in Windows, like File Explorer", isApp(L"File Explorer", L"Microsoft.Windows.Explorer", L"::{52205FD8-5DFB-447D-801A-D0B52F2E83E1}")
        && isApp(L"Control Panel", L"Microsoft.Windows.ControlPanel", L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0"));
    check("games by address", isApp(L"Some Game", L"x", L"steam://rungameid/1"));
    check("not manuals, websites, folders or uninstallers", !isApp(L"Manual", L"x", L"C:\\App\\Manual.PDF") && !isApp(L"Website", L"https://example.com/", L"")
        && !isApp(L"Website", L"x", L"https://example.com/a.exe") && !isApp(L"Samples", L"x", L"C:\\App\\Samples") && !isApp(L"Remove", L"x", L"C:\\App\\unins000.exe")
        && !isApp(L"Uninstall App", L"x", L"C:\\App\\setup.exe"));
}

static void checkTitles() {
    check("the app's name goes from titles", titleWithoutApp(L"Q4 roadmap - Notepad", L"Notepad") == L"Q4 roadmap"
        && titleWithoutApp(L"Report - Word", L"Microsoft Word") == L"Report" && titleWithoutApp(L"Docs \u2014 Mozilla Firefox", L"Firefox") == L"Docs"
        && titleWithoutApp(L"Docs - Personal - Microsoft\u200B Edge", L"Microsoft Edge") == L"Docs - Personal");
    check("other endings stay", titleWithoutApp(L"webshop - api", L"Cursor") == L"webshop - api" && titleWithoutApp(L"Notepad", L"Notepad") == L"Notepad"
        && titleWithoutApp(L"a - ", L"Cursor") == L"a - ");
    check("characters that join letters or emoji stay", titleWithoutApp(L"\u0645\u06CC\u200C\u062E - Notepad", L"Notepad") == L"\u0645\u06CC\u200C\u062E"
        && titleWithoutApp(L"\u2764\u200D\u2605 - Notepad", L"Notepad") == L"\u2764\u200D\u2605");
    check("line breaks and tabs in titles are spaces", titleWithoutApp(L"first\nsecond\tx - Notepad", L"Notepad") == L"first second x");
    check("a tab's state goes from its name", titleWithoutTabState(L"Inbox - mail - Pinned - Audio playing - Memory usage - 175MB") == L"Inbox - mail"
        && titleWithoutTabState(L"Docs - Part of group Work - Inactive tab - 90.5MB freed up") == L"Docs" && titleWithoutTabState(L"Files - 3 GB") == L"Files - 3 GB");
    check("versions", isNewer(parseVersion("v1.10"), parseVersion("1.9.4")) && !isNewer(parseVersion("1.3"), parseVersion("1.3.0")) && parseVersion("beta").empty());
    auto release = [](std::string tag, std::string file, std::string more = "", std::string beta = "false") {
        return R"({"tag_name": ")" + tag + R"(", "author": {"name": "x"}, "draft": false, "prerelease": )" + beta + R"(, "assets": [{"name": ")" + file
            + R"(", "uploader": {"id": 1}}], "body": ")" + more + "\"}";
    };
    const std::string exe = "LightswitchSetup.exe", mac = release("v2.0", "Lightswitch.dmg"), old = release("windows-v1.9", exe);
    auto newest = [](std::string list) { return newestRelease("[" + list + "]").tag; };
    check("the newest release for Windows, wherever it is in the list", newest(mac + "," + old + "," + release("windows-v1.10", exe) + ", " + release("windows-v1.2", exe)) == "windows-v1.10");
    check("not the Mac's, a beta or one without its file yet", newest(mac + "," + old + "," + release("windows-v3.0", exe, "", "true") + "," + release("windows-v3.0", "notes.txt")) == "windows-v1.9"
        && newest(mac).empty());
    check("nor what a release's notes say", newest(release("v2.0", "Lightswitch.dmg", R"(} \"tag_name\": \"windows-v9.0\", \"name\": \"LightswitchSetup.exe\" {)")).empty()
        && newest(release("windows-v3.0/../../x", exe)).empty() && newest(release("windows-v3.0-beta", exe)).empty());
    check("an answer that isn't a list", newestRelease("<html>").version.empty() && newestRelease("[{\"tag_name\": \"windows-v").version.empty());
}

int main() {
    setlocale(LC_ALL, "");
    checkSearch();
    checkSelection();
    checkPins();
    checkHistory();
    checkApps();
    checkTitles();
    printf(failed ? "%d FAILED\n" : "All passed\n", failed);
    return failed ? 1 : 0;
}
