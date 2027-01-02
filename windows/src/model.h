// What the panel lists and what's selected: the model from Sources/SwitcherUI.swift, the pins from Pins.swift and the
// visit history from Windows.swift. No Windows headers, so check.cpp can run it anywhere.
//
// An "app" here is a key: the path of its .exe in lower case, or a Store app's ID. On the Mac that's a process, but on
// Windows one app can be several processes, and one process can show the windows of several apps.
#pragma once
#include "web.h"
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

struct Tab {
    std::wstring app, browserName;
    uint32_t pid = 0;
    uintptr_t hwnd = 0;
    /// What the browser calls the tab for as long as it's open.
    std::wstring id;
    /// Its position in the window, from 0.
    int index = 0;
    /// Whether it's the tab its window shows, which makes it that window's row.
    bool active = false;
    std::wstring title;
    /// The title and browser name, which queries match like a window's title and app name, and the other way around.
    fuzzy::Text nameText, browserFirstText;

    /// Call once the names are set.
    void prepare();
    std::wstring rowID() const;
};
using TabPtr = std::shared_ptr<const Tab>;
using Tabs = std::vector<TabPtr>;

/// A tab you were on: by its window's title, which follows the current tab ("Inbox - Google Chrome"), or by the tab
/// itself when Lightswitch switched to it or read it.
struct VisitedTab {
    std::wstring title, id;

    bool isSame(const VisitedTab& other) const;
    /// This tab among one window's `tabs`. A page that has changed its title since, or a tab that was closed, isn't found.
    TabPtr find(const Tabs& tabs) const;
};

struct Window {
    uintptr_t hwnd = 0;
    uint32_t pid = 0;
    std::wstring app, appName, title;
    /// The path of the program that shows it, in lower case. A web app's windows are its browser's.
    std::wstring program;
    bool isMinimized = false;
    /// The window you're in, and the one you were in before it, which the switcher preselects.
    bool isCurrent = false, isPrevious = false;
    /// For a browser window, the tabs you were on in it, most recent first: in the window you're in, the ones since you
    /// came from the previous window; in that one, the tab you left it on.
    std::vector<VisitedTab> visitedTabs;

    std::wstring rowID() const;
    const std::wstring& displayTitle() const { return title.empty() ? appName : title; }
};

/// An app in the Start menu's list that the panel can open.
struct App {
    std::wstring key;
    /// What opens it: its place in the Start menu's list, or its program. Empty if only the key is known.
    std::wstring launch;
    std::wstring name;
    /// The row's second line.
    std::wstring detail;
    /// What queries match: the name, then the program's own name when it differs ("Word" and "winword").
    fuzzy::Text searchText;
};
using AppPtr = std::shared_ptr<const App>;

/// A row pinned to the top of the list. When its window or tab is gone it stands for the app, so its row, and with it its
/// number, stays where it is.
struct Pin {
    static constexpr int limit = 9; // as many as 1 to 9 reach

    enum class Kind { App, Window, Tab };
    int id = 0;
    std::wstring app, appName;
    Kind kind = Kind::App;
    /// The process the window and tab IDs are from. Another one's can have the same IDs.
    uint32_t pid = 0;
    uintptr_t hwnd = 0;
    std::wstring tabID;
    /// Finds the window or tab again once its app has restarted, if it has the same title then.
    std::wstring title;

    bool operator==(const Pin&) const = default;
};

struct Row {
    enum class Kind { Window, Tab, App, Page };
    Kind kind;
    Window window;
    TabPtr tab;
    AppPtr app;
    /// For a page: its address, and the browser it opens in, or nothing for the default one.
    std::wstring url, browser;
    std::wstring id, title, subtitle, badge;
    /// The characters the query matched, as code points.
    std::set<int> titleHits, subtitleHits;
    bool isPinned = false;

    explicit Row(const Window& window);
    Row(TabPtr tab, std::wstring badge);
    explicit Row(AppPtr app);
    explicit Row(const web::Match& match);
    /// A page to open, or with a `title`, a search on one. `name` is what it does without what's searched for.
    Row(std::wstring url, std::wstring name, std::wstring title = L"");

    /// The app whose windows it's among; empty for an app to open, and a page.
    std::wstring appKey() const;
    /// What a screen reader calls the row.
    std::wstring spokenLabel() const;

private:
    std::wstring spokenName;
};

/// A callback that does nothing until it's set.
template <typename... Arguments> struct Callback : std::function<void(Arguments...)> {
    Callback() : std::function<void(Arguments...)>([](Arguments...) {}) {}
    using std::function<void(Arguments...)>::operator=;
};

class Model {
public:
    Callback<const Window&> onConfirm;
    Callback<const Tab&> onSwitchToTab;
    Callback<const App&> onOpen;
    /// A page's address, and the browser it was visited in, or nothing.
    Callback<const std::wstring&, const std::wstring&> onOpenPage;
    Callback<const std::wstring&> onRemovePage;
    Callback<const Window&> onCloseWindow;
    Callback<const Tab&> onCloseTab;
    /// Quit and minimize all of an app's windows.
    Callback<const std::wstring&> onQuit, onMinimizeApp;
    Callback<const Window&> onMinimize;
    Callback<> onCancel;
    Callback<> onBeep;
    /// What's listed, what's selected or a badge changed.
    Callback<> onChange;
    Callback<const std::vector<Pin>&> onPinsChange;

    const std::wstring& query() const { return query_; }
    const std::vector<Row>& results() const { return results_; }
    const std::vector<Window>& items() const { return items_; }
    const std::vector<Pin>& pins() const { return pins_; }
    int selection() const { return selection_; }
    /// What's above the rows of `results` that start a section.
    const std::map<int, std::wstring>& sectionTitles() const { return sectionTitles_; }
    /// Changes when the list is another one that has to start from the top.
    int listID() const { return listID_; }
    /// The number a row shows, or 0. Pinned rows always do, except while searching, when they're in other places.
    int numberOfRow(int index, bool showsAll) const;

    void prepareForShow();
    void setQuery(const std::wstring& query);
    void setItems(std::vector<Window> items);
    void setApps(std::vector<AppPtr> apps);
    /// The pages visited most, to offer when the query matches them.
    void setPages(Pages pages);
    void setTabs(const std::wstring& app, Tabs tabs);
    void setPins(std::vector<Pin> pins);
    /// Apps whose tabs are still being read. A tab pinned in one can't be found yet.
    void setUnreadBrowsers(std::set<std::wstring> apps);

    void move(int delta);
    void select(int index);
    void confirm();
    /// Goes to the row with that number, once it's there.
    void pick(int number);
    void togglePin();
    void closeSelected();
    void quitSelected();
    void minimizeSelected();
    void minimizeSelectedApp();
    /// Esc clears the query first, then closes.
    void cancel();

    /// A close that didn't close anything is over.
    void closeEnded(const std::wstring& rowID);
    /// The window is gone. If it was closed from here, it's unpinned too: otherwise another window of its app would take
    /// its place, for the next Ctrl+W to close.
    void windowClosed(uintptr_t hwnd);
    /// The browser's tabs after closing `tab`, or after trying to: the page can ask first, and the tab stay open.
    void tabClosed(const Tab& tab, bool isClosed, Tabs left);
    void setMinimized(uintptr_t hwnd, bool isMinimized);

    /// The tab you're on, if you're in a browser window whose tabs were read.
    TabPtr currentTab() const;
    const Window* window(uintptr_t hwnd) const;

private:
    std::wstring query_;
    std::vector<Row> results_;
    std::map<int, std::wstring> sectionTitles_;
    int selection_ = 0, listID_ = 0;
    std::vector<Window> items_;
    /// Whether they're in. There can be none.
    bool hasItems_ = false;
    std::vector<AppPtr> apps_;
    Pages pages_;
    /// The tabs of each browser that could be read. They're listed in place of that browser's windows.
    std::map<std::wstring, Tabs> tabs_;
    std::vector<Pin> pins_;
    std::vector<Row> pinnedRows_;
    /// The pins whose rows are the window or tab that was pinned, rather than what stands in for it.
    std::set<int> foundPins_;
    std::set<std::wstring> unreadBrowsers_;
    struct Closing {
        /// The row's pin's ID if it's pinned, or 0.
        int pin = 0;
        /// It took too long, so it can be tried again. The window can still go.
        bool isOver = false;
    };
    /// Rows whose window or tab was told to close.
    std::map<std::wstring, Closing> closing_;
    /// The number pressed before its row was there, or 0.
    int pendingPick_ = 0;
    /// How far to move, and whether to confirm, once the list is there.
    int pendingMoves_ = 0;
    bool pendingConfirm_ = false;
    /// Whether the user has typed or moved the selection since the panel opened. Until then it follows where they were
    /// before, which can be a tab that's only listed once its browser's tabs arrive.
    bool selectionMovedByUser_ = false;

    const Row* selected() const;
    void keepingSelection(const std::function<void()>& change);
    void removingRows(const std::function<bool(const Row&)>& isRemoved, const std::function<void()>& change);
    int indexOf(const Row& row) const;
    Tabs tabsOf(const Window& window) const;
    TabPtr previousTab() const;
    bool isListedAsTabs(const Window& window) const;
    std::optional<Row> rowFor(const Window& window) const;
    Row rowFor(const TabPtr& tab) const;
    std::optional<Pin> pinFor(const Row& row) const;
    void changePins(std::vector<Pin> pins);
    void placePins();
    void unpinClosed(const std::wstring& rowID);
    void pickIfReady();
    void confirmIfReady();
    void refilter();
    struct Web;
    struct Candidate;
    Web webRows(const std::set<std::wstring>& openTitles) const;
    void arrangeSections(const std::vector<std::u32string>& terms, std::vector<Candidate> candidates, bool hasExactApp, Web web);
};

/// Where you've been, most recent first: windows, and in browser windows the tabs you were on, so a window can come up
/// once for each of its tabs.
class VisitHistory {
public:
    struct Visit {
        uintptr_t hwnd = 0;
        /// The tab a browser window was on.
        std::optional<VisitedTab> tab;
    };

    void record(Visit visit);
    void forget(uintptr_t hwnd);
    /// Forgets being on `tab`, which was closed, so the visit before it counts instead.
    void forget(uintptr_t hwnd, const VisitedTab& tab);
    const std::vector<Visit>& visits() const { return visits_; }

    /// Puts windows in the order you were last in them, ones you haven't been in as they are after those, and minimized
    /// ones last. Marks `current` and the window you came from, which goes right after it.
    void arrange(std::vector<Window>& windows, uintptr_t current) const;

private:
    std::vector<Visit> visits_;
};

/// Whether an entry of the Start menu's list is an app: not a manual, a website, a folder or an uninstaller. `target` is what
/// its shortcut leads to, if it says: a file, an address like "steam://…", or a place in Windows like "::{52205FD8-…}", which
/// is how File Explorer and the Control Panel are listed.
bool isApp(const std::wstring& name, const std::wstring& id, const std::wstring& target);

/// Windows adds the app to most titles ("Q4 roadmap - Notepad"). The row's second line has it already.
std::wstring titleWithoutApp(std::wstring title, const std::wstring& appName);

/// Chrome adds what a tab is doing to its name ("Inbox - Audio playing - Memory usage - 175MB"). Its strings are translated,
/// so this only knows the English ones; in other languages they stay on.
std::wstring titleWithoutTabState(std::wstring name);

/// "1.10.2" is newer than "1.9". Empty if there's no version in `text`.
std::vector<int> parseVersion(std::string_view text);
bool isNewer(const std::vector<int>& a, const std::vector<int>& b);

struct Release {
    std::vector<int> version; // none if there's no release
    /// Like "windows-v1.4".
    std::string tag;
};
/// The newest release for Windows in GitHub's list of them. The Mac's are in there too, with tags like "v1.4", and betas,
/// which are never offered.
Release newestRelease(std::string_view json);
