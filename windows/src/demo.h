// `./build.sh demo`: made-up windows, tabs and apps, to see the panel without showing anyone's real ones.

static void showDemo() {
    struct Sample { const wchar_t *app, *title; };
    static const Sample samples[] = {{L"Google Chrome", L"Sprint board"}, {L"Visual Studio Code", L"webshop"}, {L"Notepad", L"Q4 roadmap"},
        {L"Visual Studio Code", L"api-server"}, {L"Outlook", L"Inbox"}, {L"File Explorer", L"Downloads"}, {L"Windows Terminal", L""}, {L"Slack", L"general"}};
    static const wchar_t* pages[] = {L"Sprint board", L"Jira issues", L"Pull requests \u00B7 acme/webshop", L"Coffee near me - Google Maps", L"Node.js docs"};
    std::vector<Window> windows;
    for (const Sample& sample : samples) {
        Window window;
        window.hwnd = windows.size() + 1;
        window.app = window.appName = sample.app, window.title = sample.title;
        window.isCurrent = windows.empty(), window.isPrevious = windows.size() == 1;
        window.isMinimized = window.title == L"general";
        windows.push_back(window);
    }
    Tabs tabs;
    for (const wchar_t* page : pages) {
        auto tab = std::make_shared<Tab>();
        tab->app = tab->browserName = samples[0].app, tab->hwnd = 1, tab->title = tab->id = page;
        tab->index = int(tabs.size()), tab->active = tabs.empty();
        tab->prepare();
        tabs.push_back(tab);
    }
    std::vector<AppPtr> apps;
    for (const wchar_t* name : {L"Calculator", L"Calendar", L"Camera", L"Excel", L"Paint", L"Settings", L"Snipping Tool", L"Spotify", L"Word"}) {
        auto app = std::make_shared<App>();
        app->key = app->name = name, app->detail = L"App", app->searchText = fuzzy::Text(chars::decode(name));
        apps.push_back(app);
    }
    Pages visited;
    for (const auto& [url, title, score] : std::initializer_list<std::tuple<const wchar_t*, const wchar_t*, double>>{
             {L"https://calendar.example.com/", L"Team calendar", 9}, {L"https://webshop.example.com/", L"Webshop", 7}, {L"https://www.youtube.com/", L"YouTube", 20},
             {L"https://linear.app/acme/inbox", L"Inbox \u2013 Linear", 12}, {L"https://linear.app/", L"Linear", 6}, {L"https://en.wikipedia.org/wiki/Light_switch", L"Light switch - Wikipedia", 4}})
        visited.push_back(std::make_shared<Page>(url, title, score));
    model.setPages(visited);
    model.setApps(apps);
    model.setTabs(samples[0].app, tabs);
    model.setItems(windows);
}
