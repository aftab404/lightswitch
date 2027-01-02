// Checks the search, pins, selection and history with made-up windows, tabs and apps. build.sh runs it; it needs no Windows:
//   c++ -std=c++20 -Isrc -o /tmp/check check.cpp src/fuzzy.cpp src/model.cpp src/web.cpp -lsqlite3 && /tmp/check
#include "model.h"
#include <clocale>
#include <cstdio>
#include <filesystem>
#include <random>
#if __has_include(<sqlite3.h>)
#include <sqlite3.h>
#endif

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
/// What's found first, or "-" if that's only the search, which is always there.
static std::wstring first(const std::wstring& query) {
    model.setQuery(query);
    return model.results().empty() || model.results()[0].title.starts_with(L"Search Google") ? L"-" : model.results()[0].title;
}
static void select(const std::wstring& title) {
    for (size_t i = 0; i < model.results().size(); i++) if (model.results()[i].title == title) return model.select(int(i));
    check("the row to select is there", false);
}
static PagePtr page(const std::wstring& url, const std::wstring& title, double score = 5) { return std::make_shared<Page>(url, title, score); }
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
    check("no match", first(L"zzzz") == L"-" && titles() == std::vector<std::wstring>{L"Search Google for \u201Czzzz\u201D", L"Ask ChatGPT \u201Czzzz\u201D"});
    model.setQuery(L"web cur");
    check("both lines' hits", model.results()[0].titleHits == std::set{0, 1, 2} && model.results()[0].subtitleHits == std::set{0, 1, 2});
    first(L"term");
    check("a window without a title matches its app's name once", titles()[0] == L"Terminal" && first(L"terminalterm") == L"-");
    model.setQuery(L"ca");
    check("apps come after windows and tabs", model.results()[model.results().size() - 3].kind == Row::Kind::App && model.sectionTitles().begin()->second == L"Applications");

    std::vector<std::wstring> many;
    for (int i = 0; i < 40; i++) many.push_back(L"Page " + std::to_wstring(i));
    open({window(4, L"Chrome", L"Page 0")}, tabs(4, many));
    model.setQuery(L"page");
    check("at most ten tabs that aren't their window's current one", model.results().size() == 13); // and the two for the web
    open({window(1, L"Notepad", L"Co gi moi")});
    check("an accent typed as a character of its own", first(L"co\u0301") == L"Co gi moi");
    check("an invisible space that was pasted along", first(L"\u200Bmoi") == L"Co gi moi");
#ifdef _WIN32
    open({window(1, L"Notepad", L"Übersicht Café")});
    check("accents", first(L"uber cafe") == L"Übersicht Café");
#endif
    model.setApps({});
}

static void checkAddresses() {
    struct Typed { const wchar_t *text, *opens; };
    for (const Typed& it : std::initializer_list<Typed>{{L"youtube.com", L"https://youtube.com"}, {L"YouTube.com/a?b=c#d", L"https://YouTube.com/a?b=c#d"}, {L"www.example.org", L"https://www.example.org"},
            {L"web.dev", L"https://web.dev"}, {L"localhost:3000/a", L"http://localhost:3000/a"}, {L"192.168.1.1:8080", L"http://192.168.1.1:8080"}, {L"http://example.com", L"http://example.com"},
            {L"HTTPS://intranet/a", L"https://intranet/a"}, {L"https://example.com/a%20b|c", L"https://example.com/a%20b%7Cc"}})
        check(("the address " + web::toUTF8(it.text)).c_str(), web::address(it.text) == it.opens);
    for (const wchar_t* text : {L"node.js", L"README.md", L"3.14", L"v1.3.1", L"weather", L"youtube.com reviews", L"pat@example.com", L"file:///etc/hosts", L"javascript:alert(1)", L"mailto:pat@example.com",
                                L"https://", L".", L"..com", L"a..com", L"", L"C:\\notes.com", L"\"a.com"})
        check(("not an address: " + web::toUTF8(text)).c_str(), !web::address(text));
    // What goes to another program can't end its argument there.
    check("quotes and spaces in an address are encoded", web::safeAddress(L"https://example.com/\" --flag \\") == L"https://example.com/%22%20--flag%20%5C");
    check("only web pages open", !web::safeAddress(L"file:///C:/a.exe") && !web::safeAddress(L"ms-settings:") && !web::safeAddress(L"https://a\" b/") && !web::safeAddress(L"--https://a.com"));
    check("a page's address", PageAddress(L"https://www.example.com:8080/caf%C3%A9?a=b").text == L"example.com:8080/caf\u00E9" && PageAddress(L"https://example.com/").text == L"example.com"
        && PageAddress(L"https://example.com/caf%E9").text == L"example.com/caf%E9" && PageAddress(L"about:blank").text == L"about:blank");
    check("its ending", PageAddress(L"https://www.example.com/a").topLevelDomainStart == 7 && PageAddress(L"https://www.example.com/a").topLevelDomainEnd == 11 && PageAddress(L"http://10.0.0.1/").topLevelDomainStart == -1);
}

#if __has_include(<sqlite3.h>)
static const web::Sqlite sqlite{
    [](const char* path, void** database, int flags, const char* vfs) { return sqlite3_open_v2(path, reinterpret_cast<sqlite3**>(database), flags, vfs); },
    [](void* database, const char* text, int length, void** statement, const char** tail) { return sqlite3_prepare_v2(static_cast<sqlite3*>(database), text, length, reinterpret_cast<sqlite3_stmt**>(statement), tail); },
    [](void* statement, int index, int64_t value) { return sqlite3_bind_int64(static_cast<sqlite3_stmt*>(statement), index, value); },
    [](void* statement) { return sqlite3_step(static_cast<sqlite3_stmt*>(statement)); },
    [](void* statement, int column) { return sqlite3_column_text(static_cast<sqlite3_stmt*>(statement), column); },
    [](void* statement, int column) { return int64_t(sqlite3_column_int64(static_cast<sqlite3_stmt*>(statement), column)); },
    [](void* statement) { return sqlite3_finalize(static_cast<sqlite3_stmt*>(statement)); },
    [](void* database) { return sqlite3_close(static_cast<sqlite3*>(database)); },
};

static void checkReading() {
    constexpr double now = 1'800'000'000;
    const std::string file = (std::filesystem::temp_directory_path() / "Lightswitch History?#%").string(); // not only plain letters
    remove(file.c_str());
    sqlite3* database;
    sqlite3_open(file.c_str(), &database);
    sqlite3_exec(database, "CREATE TABLE urls (url LONGVARCHAR, title LONGVARCHAR, visit_count INTEGER, typed_count INTEGER, last_visit_time INTEGER, hidden INTEGER)", nullptr, nullptr, nullptr);
    struct Visited { const char *url, *title; int visits, typed; double days; int hidden; };
    for (const Visited& it : std::initializer_list<Visited>{{"https://www.youtube.com/", "YouTube", 50, 10, 1, 0}, {"https://linear.app/acme/inbox", "Inbox", 300, 0, 1, 0},
            {"https://mail.google.com/mail/u/0/#inbox", "Inbox (3) - Gmail", 80, 0, 1, 0}, {"https://mail.google.com/mail/u/0/#inbox/a", "Inbox (3) - Gmail", 5, 0, 0.5, 0},
            {"https://www.google.com/search?q=lofi", "lofi - Google Search", 9, 0, 1, 0}, {"https://chatgpt.com/?q=lofi%3F", "ChatGPT", 9, 9, 1, 0}, {"https://example.com/just-now", "Just now", 1, 0, 1, 0}, {"https://example.com/once", "Once, long ago", 1, 0, 60, 0},
            {"https://example.com/redirect", "Redirect", 90, 0, 1, 1}, {"chrome://settings/", "Settings", 90, 9, 1, 0}, {"https://example.com/%C3%BCbersicht", "\xC3\x9C" "bersicht", 10, 0, 5, 0}, {"https://example.com/untitled", "", 10, 0, 5, 0}}) {
        char text[500];
        snprintf(text, sizeof text, "INSERT INTO urls VALUES ('%s', '%s', %d, %d, %lld, %d)", it.url, it.title, it.visits, it.typed, (long long)((now - it.days * 86400 + 11'644'473'600) * 1e6), it.hidden);
        sqlite3_exec(database, text, nullptr, nullptr, nullptr);
    }
    sqlite3_close(database);
    const Pages pages = web::readHistory(sqlite, file, L"chrome", now).value_or(Pages());
    auto with = [&](const std::wstring& title) { for (const PagePtr& page : pages) if (page->title == title) return page; return page(L"", L"none"); };
    check("read, without the searches, the one visited once, the hidden one and the browser's own", pages.size() == 6);
    check("the likeliest first", !pages.empty() && pages[0]->address == L"linear.app/acme/inbox" && pages[0]->browser == L"chrome");
    check("pages that look the same once, with the latest visit", with(L"Inbox (3) - Gmail")->twins.size() == 1 && with(L"Inbox (3) - Gmail")->lastVisit > now - 0.6 * 86400);
    check("other letters, and no title", with(L"\u00DCbersicht")->address == L"example.com/\u00FCbersicht" && with(L"example.com/untitled")->url == L"https://example.com/untitled");
    auto fingerprint = [](const std::wstring& url) { return url; };
    const PagePtr youtube = with(L"YouTube");
    check("a removed page is back once it was visited again", web::isRemoved(*youtube, {{youtube->url, now}}, fingerprint) && !web::isRemoved(*youtube, {{youtube->url, now - 2 * 86400}}, fingerprint));
    check("not a history, and no file", !web::readHistory(sqlite, "/etc/hosts", L"", now) && !web::readHistory(sqlite, "/nowhere/History", L"", now));
    remove(file.c_str());
}
#else
static void checkReading() {}
#endif

static void checkPages() {
    check("the profile used last", web::lastUsedProfile(R"({"a":{"profile":"x"},"profile":{"info_cache":{"Default":{"name":"\"last_used\":\"no"}},"last_used":"Profile 2"}})") == "Profile 2");
    check("or the usual one", web::lastUsedProfile("") == "Default" && web::lastUsedProfile(R"({"profile":{"last_used":""}})") == "Default" && web::lastUsedProfile(R"({"profile":{"last_used":"..\\..\\x"}})") == "Default");

    const Pages pages{page(L"https://www.youtube.com/", L"YouTube", 9), page(L"https://linear.app/acme/inbox", L"Inbox \u2013 Linear", 17), page(L"https://linear.app/", L"Linear", 6),
                      page(L"https://www.linkedin.com/feed/", L"Feed | LinkedIn", 1), page(L"https://mail.google.com/mail/u/0/#inbox", L"Mail - Gmail", 9), page(L"http://localhost:3000/cart", L"shop", 6)};
    auto found = [&](const std::wstring& query) {
        std::vector<std::wstring> addresses;
        for (const web::Match& match : web::search(pages, web::termsOf(query), 5)) addresses.push_back(match.page->address);
        return addresses;
    };
    using List = std::vector<std::wstring>;
    check("the site before its pages", found(L"lin") == List{L"linear.app", L"linear.app/acme/inbox", L"linkedin.com/feed/"});
    check("letters of a name, a title and a port", found(L"yt") == List{L"youtube.com"} && found(L"gmail") == List{L"mail.google.com/mail/u/0/"} && found(L"localhost:3000").size() == 1);
    check("not by \".com\", or letters here and there", found(L"com").empty() && found(L"lnbx").empty() && found(L"linear mail").empty());

    static std::vector<std::wstring> opened, removed; // the later checks call these too
    model.onOpenPage = [&](const std::wstring& url, const std::wstring& browser) { opened.push_back(url + L" " + browser); };
    model.onRemovePage = [&](const std::wstring& url) { removed.push_back(url); };
    // The last rows of every search.
    auto withWeb = [](List rows, const std::wstring& query) {
        rows.push_back(L"Search Google for \u201C" + query + L"\u201D");
        rows.push_back(L"Ask ChatGPT \u201C" + query + L"\u201D");
        return rows;
    };
    auto sections = [] { List list; for (const auto& [row, title] : model.sectionTitles()) list.push_back(std::to_wstring(row) + title); return list; };

    // Enter mustn't open or search for something that's open but not listed yet.
    model.prepareForShow();
    model.setPages(pages);
    model.setUnreadBrowsers({L"Chrome"});
    model.setQuery(L"lin");
    check("nothing of the web before the windows are there", titles().empty());
    model.setItems({window(1, L"Notes", L"Plan")});
    check("nor before the tabs are", titles().empty());
    model.confirm();
    check("Enter waits for that", opened.empty());
    model.setUnreadBrowsers({});
    check("and then opens the page", titles() == withWeb({L"Linear", L"Inbox \u2013 Linear", L"Feed | LinkedIn"}, L"lin") && opened == List{L"https://linear.app/ "} && sections() == List{L"0Web"});
    model.setQuery(L"web.dev");
    model.confirm();
    check("an address opens", titles()[0] == L"Open web.dev" && opened.back() == L"https://web.dev ");
    model.setQuery(L"youtube.com");
    check("and is listed once", titles() == withWeb({L"Open youtube.com"}, L"youtube.com"));
    model.setQuery(L"c++ & \u00FC#1");
    model.confirm();
    check("anything else is searched for", opened.back() == L"https://www.google.com/search?q=c%2B%2B%20%26%20%C3%BC%231 " && model.results()[0].spokenLabel() == L"Search Google");
    model.move(-1);
    model.confirm();
    check("up and Enter ask ChatGPT", opened.back() == L"https://chatgpt.com/?q=c%2B%2B%20%26%20%C3%BC%231 ");
    model.setQuery(L"why is the sky blue?");
    check("a question is for ChatGPT first", titles() == List{L"Ask ChatGPT \u201Cwhy is the sky blue?\u201D", L"Search Google for \u201Cwhy is the sky blue?\u201D"});
    model.setQuery(L" ");
    check("a space changes nothing", titles() == List{L"Plan"});
    model.setPages({page(L"http://wiki.example.com/a", L"Wiki")});
    model.setQuery(L"Wiki.Example.com");
    check("a site only visited over http opens that way", model.results()[0].url == L"http://Wiki.Example.com");

    // What comes first
    model.setPages(pages);
    model.setApps({app(L"Line"), app(L"Slideshow Editor")});
    open({window(1, L"Notes", L"Plan"), window(2, L"Chrome", L"Weather Berlin")}, tabs(2, {L"Weather Berlin", L"Release list 9", L"Reading: linear algebra"}));
    model.setQuery(L"lin");
    check("clear matches, apps, sites, the rest, and the search last", titles() == withWeb({L"Reading: linear algebra", L"Line", L"Linear", L"Inbox \u2013 Linear", L"Feed | LinkedIn", L"Weather Berlin"}, L"lin")
        && sections() == List{L"1Applications", L"2Web", L"5Other Matches"});
    model.select(3);
    model.closeSelected();
    check("Ctrl+W takes a page out and selects the next", removed == List{L"https://linear.app/acme/inbox"} && selected() == L"Feed | LinkedIn");
    bool beeped = false;
    model.onBeep = [&] { beeped = true; };
    model.select(int(model.results().size()) - 1);
    model.closeSelected();
    model.togglePin();
    check("the search can't be closed or pinned", beeped && removed.size() == 1 && model.pins().empty());
    model.onBeep = [] {};
    open({window(2, L"Chrome", L"Linear")}, tabs(2, {L"Linear", L"Docs"}));
    model.setQuery(L"linear");
    check("a page that's open is only listed as its tab", titles() == withWeb({L"Linear"}, L"linear"));
    model.setPages({page(L"http://localhost:3000/", L"Docs")});
    model.setQuery(L"local");
    check("but it is if the tab isn't found", titles()[0] == L"Docs" && model.results()[0].kind == Row::Kind::Page);

    model.setApps({app(L"Calculator")});
    model.setPages({page(L"https://www.example.org/institutes", L"MPI for Physics"), page(L"https://compiler.example.com/", L"Explorer")});
    open({window(1, L"Calendar", L"Team offsite"), window(2, L"Spotify", L"Spotify Premium")});
    check("an app before a window found by a typo", first(L"calc") == L"Calculator" && titles()[1] == L"Team offsite" && sections() == List{L"0Applications", L"1Other Matches"});
    check("without one, the typo finds it", first(L"calndar") == L"Team offsite");
    check("a page before letters scattered through a title", first(L"mpi") == L"MPI for Physics" && titles() == withWeb({L"MPI for Physics", L"Spotify Premium", L"Explorer"}, L"mpi"));
    model.setApps({app(L"Preview"), app(L"Shopify"), app(L"Creator")});
    open({window(1, L"Visual Studio Code", L"README"), window(2, L"Cursor", L"webshop"), window(3, L"Chrome", L"Pull requests")});
    check("what's open stays first if it fits too", first(L"pr") == L"Pull requests" && first(L"vsc") == L"README" && first(L"shop") == L"webshop" && first(L"cr") == L"webshop");
    model.setApps({});
    model.setPages({});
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
    auto inChrome = base;
    inChrome[0].isCurrent = inChrome[1].isPrevious = true, inChrome[0].visitedTabs = {{L"Home", L""}, {L"Docs", L""}};
    auto enter = [&](bool isEarly) {
        went.clear();
        model.prepareForShow(), model.setUnreadBrowsers({L"Chrome"});
        if (isEarly) model.confirm();
        model.setItems(inChrome);
        if (!isEarly) model.confirm();
        model.setTabs(L"Chrome", tabs(9, pages)), model.setUnreadBrowsers({});
        return went;
    };
    check("Enter before there's a row to see waits for the tab you were on", enter(true) == Went{L"tab Docs"} && enter(false) == Went{L"window zsh"});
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
        model.setPages(chance(2) ? Pages{page(L"https://a.example.com/", L"a"), page(L"https://b.example.com/", L"page a")} : Pages());
        model.setUnreadBrowsers({L"Chrome"});
        model.setItems(windows);
        model.setTabs(L"Chrome", open);
        if (chance(4)) model.setUnreadBrowsers({});
        for (int step = 0; step < 6 && ok; step++) {
            if (!model.results().empty()) model.select(chance(int(model.results().size())));
            switch (chance(6)) {
            case 5: model.closeSelected(); break;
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
    checkAddresses();
    checkReading();
    checkPages();
    checkSelection();
    checkPins();
    checkHistory();
    checkApps();
    checkTitles();
    printf(failed ? "%d FAILED\n" : "All passed\n", failed);
    return failed ? 1 : 0;
}
