#include "model.h"
#include "json.h"
#include <algorithm>
#include <climits>
#include <cwctype>
#include <utility>

using fuzzy::Match;
using fuzzy::Text;

/// One or two letters match most installed apps, so only the best few are listed.
static constexpr int maxApps = 6;
/// The same goes for tabs other than the ones windows show, which can number in the hundreds.
static constexpr int maxOtherTabs = 10;
/// And for pages visited before.
static constexpr size_t maxPages = 5;
/// The shortest term matched with the app name first ("crweb"). Shorter ones would match nearly everything.
static constexpr int minimumAppFirstTerm = 4;

static std::wstring lowered(std::wstring_view text) {
    std::wstring result(text);
    for (wchar_t& c : result) c = wchar_t(towlower(wint_t(c)));
    return result;
}
static bool startsWith(std::wstring_view text, std::wstring_view start) { return text.substr(0, start.size()) == start; }

// MARK: Rows

void Tab::prepare() {
    const std::u32string name = chars::decode(title), browser = chars::decode(browserName);
    nameText = Text(name + U' ' + browser);
    browserFirstText = Text(browser + U' ' + name);
}

std::wstring Tab::rowID() const { return L"tab-" + std::to_wstring(hwnd) + L"-" + id; }
std::wstring Window::rowID() const { return L"window-" + std::to_wstring(hwnd); }

Row::Row(const Window& item)
    : kind(Kind::Window), window(item), id(item.rowID()), title(item.displayTitle()), subtitle(item.appName),
      badge(item.isMinimized ? L"Minimized" : L"") {}

Row::Row(TabPtr item, std::wstring windowBadge)
    : kind(Kind::Tab), tab(item), id(item->rowID()), title(item->title), subtitle(item->browserName), badge(std::move(windowBadge)) {}

Row::Row(AppPtr item) : kind(Kind::App), app(item), id(item->key), title(item->name), subtitle(item->detail), badge(L"Open") {}

Row::Row(const web::Match& match)
    : kind(Kind::Page), url(match.page->url), browser(match.page->browser), id(url), title(match.page->title), subtitle(match.page->address),
      titleHits(match.titleHits), subtitleHits(match.addressHits),
      // With its address, or an app and its website would sound the same.
      spokenName(L"Open " + title + (title == subtitle ? L"" : L", " + subtitle)) {}

Row::Row(std::wstring itsURL, std::wstring name, std::wstring itsTitle)
    : kind(Kind::Page), url(std::move(itsURL)), id(url), title(itsTitle.empty() ? name : itsTitle),
      subtitle(itsTitle.empty() ? PageAddress(url).text : PageAddress(url).domain), spokenName(std::move(name)) {}

std::wstring Row::appKey() const {
    return kind == Kind::Window ? window.app : kind == Kind::Tab ? tab->app : L"";
}

std::wstring Row::spokenLabel() const {
    if (kind == Kind::Page) return spokenName;
    // "Calculator, Open" would sound like it's open already.
    std::wstring label = kind == Kind::App ? L"Open " + title : title;
    // Without a title of its own the window goes by its app's name already.
    if (kind == Kind::Tab || (kind == Kind::Window && !window.title.empty())) label += L", " + subtitle;
    if (kind != Kind::App && !badge.empty()) label += L", " + badge;
    return isPinned ? label + L", pinned" : label;
}

// MARK: What you were on

/// How well `title` fits a tab titled `tabTitle`: its length if `title` is that title, maybe followed by what the
/// browser adds to its window's, or -1 if it's another tab's.
static int fit(const std::wstring& title, const std::wstring& tabTitle) {
    if (tabTitle.empty() || !startsWith(title, tabTitle)) return -1;
    const std::wstring_view rest = std::wstring_view(title).substr(tabTitle.size());
    // Edge counts the other tabs: "Inbox and 3 more pages - Personal - Microsoft Edge".
    const bool fits = rest.empty() || startsWith(rest, L" - ") || startsWith(rest, L" \u2014 ") || startsWith(rest, L" and ");
    return fits ? int(tabTitle.size()) : -1;
}

bool VisitedTab::isSame(const VisitedTab& other) const {
    if (!id.empty() && !other.id.empty()) return id == other.id;
    return fit(title, other.title) >= 0 || fit(other.title, title) >= 0;
}

TabPtr VisitedTab::find(const Tabs& tabs) const {
    TabPtr best;
    int bestFit = -1;
    for (const TabPtr& tab : tabs) {
        if (!id.empty() && tab->id == id) return tab;
        const int found = fit(title, tab->title);
        // Of equal fits, the window's current tab wins.
        if (found > bestFit || (found >= 0 && found == bestFit && tab->active)) best = tab, bestFit = found;
    }
    return best;
}

/// How many windows are remembered, and how many tabs of each. Every page a tab loads counts as a tab here (it changes
/// the window's title), as does a page changing its own title.
static constexpr size_t historyWindows = 50, historyTabsPerWindow = 20;

void VisitHistory::record(Visit visit) {
    auto earlier = std::find_if(visits_.begin(), visits_.end(), [&](const Visit& other) {
        return other.hwnd == visit.hwnd && (!other.tab || !visit.tab || other.tab->isSame(*visit.tab));
    });
    if (earlier != visits_.end()) {
        if (earlier->tab && visit.tab) {
            if (visit.tab->id.empty()) visit.tab->id = earlier->tab->id;
            // The window's title has more after the tab's, which tells tabs apart better.
            if (earlier->tab->title.size() > visit.tab->title.size() && fit(earlier->tab->title, visit.tab->title) >= 0)
                visit.tab->title = earlier->tab->title;
        } else if (!visit.tab) {
            visit.tab = earlier->tab;
        }
        visits_.erase(earlier);
    }
    visits_.insert(visits_.begin(), std::move(visit));

    std::map<uintptr_t, size_t> counts;
    std::erase_if(visits_, [&](const Visit& other) {
        auto found = counts.find(other.hwnd);
        if (found == counts.end() ? counts.size() >= historyWindows : found->second >= historyTabsPerWindow) return true;
        counts[other.hwnd]++;
        return false;
    });
}

void VisitHistory::forget(uintptr_t hwnd) {
    std::erase_if(visits_, [&](const Visit& visit) { return visit.hwnd == hwnd; });
}

void VisitHistory::forget(uintptr_t hwnd, const VisitedTab& tab) {
    std::erase_if(visits_, [&](const Visit& visit) { return visit.hwnd == hwnd && visit.tab && visit.tab->isSame(tab); });
}

void VisitHistory::arrange(std::vector<Window>& windows, uintptr_t current) const {
    std::map<uintptr_t, int> order;
    for (const Visit& visit : visits_) order.emplace(visit.hwnd, int(order.size()));
    auto place = [&](const Window& window) {
        auto found = order.find(window.hwnd);
        return std::pair(window.isMinimized, window.hwnd == current ? -1 : found == order.end() ? INT_MAX : found->second);
    };
    std::stable_sort(windows.begin(), windows.end(), [&](const Window& a, const Window& b) { return place(a) < place(b); });

    // The window you came from is the first other one, with the tab you left it on. The window you're in gets the tabs you
    // were on in it since you came from there: the switcher preselects one of those instead if it can still find it.
    Window* previous = nullptr;
    for (Window& window : windows) {
        window.isCurrent = window.hwnd == current;
        if (!previous && !window.isCurrent && !window.isMinimized && order.count(window.hwnd)) previous = &window;
    }
    if (previous) previous->isPrevious = true;
    for (const Visit& visit : visits_) {
        if (previous && visit.hwnd == previous->hwnd) {
            if (visit.tab) previous->visitedTabs = {*visit.tab};
            break;
        }
        if (visit.hwnd != current || !visit.tab) continue;
        for (Window& window : windows) if (window.isCurrent) window.visitedTabs.push_back(*visit.tab);
    }
}

// MARK: Matching

/// Whether `match`, in `text` that's an app name of `length` characters, a space and a title, reads as the app's name and
/// then the title's: it starts at the start of a word in the app name ("cr" for Cursor), and its part in the title at the
/// start of a word there ("web" for webshop), not with letters picked from the middle of words.
static bool readsAppThenTitle(const Match& match, const Text& text, int length) {
    if (match.positions.empty() || match.positions[0] >= length || text.bonus[match.positions[0]] <= 0) return false;
    for (int position : match.positions) if (position > length) return text.bonus[position] > 0;
    return true;
}

/// `term` read as an app's name and then a title, in `text` that's the name, `length` characters long, a space and the
/// title. With `splitting`, if the best match doesn't read that way, the term is split between the two at every place, as
/// long as its part in the title is unbroken: scattered letters there would find about anything.
static std::optional<Match> appThenTitle(std::u32string_view term, const Text& text, int length, bool splitting) {
    auto match = fuzzy::match(term, text);
    if (!match) return std::nullopt;
    if (readsAppThenTitle(*match, text, length)) return match;
    if (!splitting || term.size() > fuzzy::maximumTypoTerm) return std::nullopt;
    const Text name = text.part(0, size_t(length));
    std::optional<Match> best;
    for (size_t split = 1; split < term.size(); split++) {
        // If this much of the term isn't in the name, no more of it is.
        auto inName = fuzzy::match(term.substr(0, split), name, true);
        if (!inName) break;
        auto inTitle = fuzzy::substringMatch(term.substr(split), text, [&](int start) { return start > length && text.bonus[start] > 0; });
        if (!inTitle) continue;
        const int score = inName->score + inTitle->score - fuzzy::gapPenalty(inName->positions.back(), inTitle->positions[0]);
        if (best && score <= best->score) continue;
        best = Match{score, inName->positions};
        best->positions.insert(best->positions.end(), inTitle->positions.begin(), inTitle->positions.end());
    }
    return best;
}

/// For a term that matches nothing even with a typo in one of its words: the best reading of it as app name and title with
/// one letter left out, never the first, as in "cfrwebshop" for a webshop window in Cursor. Ranked below a typo in a single
/// word, however well it scores: the letters after the app's name can be scattered through the title, so "cusror" would
/// otherwise list "Sprint board" in Chrome before Cursor.
static std::optional<Match> leavingOutOne(const std::u32string& term, std::u32string_view appName, const Text& appFirst) {
    if (term.size() <= fuzzy::minimumTypoTerm || term.size() > fuzzy::maximumTypoTerm) return std::nullopt;
    const char32_t first = chars::fold(term[0]);
    bool startsWord = false;
    for (size_t i = 0; i < appName.size(); i++)
        if (chars::fold(appName[i]) == first && (i == 0 || !chars::isLetter(appName[i - 1]))) startsWord = true;
    if (!startsWord) return std::nullopt;
    std::optional<Match> best;
    for (size_t i = 1; i < term.size(); i++) {
        std::u32string shorter = term;
        shorter.erase(i, 1);
        auto match = appThenTitle(shorter, appFirst, int(appName.size()), false);
        if (match && (!best || match->score > best->score)) best = match;
    }
    if (best) best->score += 2 * fuzzy::typoScoreBase;
    return best;
}

struct Found {
    int score = 0;
    std::set<int> hits;
    void add(const Match& match) {
        score += match.score;
        hits.insert(match.positions.begin(), match.positions.end());
    }
};

/// Every term has to match a window's or tab's title followed by its app's name, or, if it doesn't, the name followed by
/// the title. Positions are in the title, a space, then the name. Failing both, a word with a typo or two counts, ranked
/// below everything without one.
static std::optional<Found> matchTitle(const std::vector<std::u32string>& terms, const Text& titleFirst, const Text& appFirst,
                                       std::u32string_view app) {
    const int appLength = int(app.size()), titleLength = int(titleFirst.normalized.size()) - appLength - 1;
    auto inTitleFirst = [&](std::optional<Match> match) {
        if (match) for (int& p : match->positions) p = p < appLength ? titleLength + 1 + p : p - appLength - 1;
        return match;
    };
    Found found;
    for (const std::u32string& term : terms) {
        auto match = fuzzy::match(term, titleFirst);
        if (!match && term.size() >= minimumAppFirstTerm) match = inTitleFirst(appThenTitle(term, appFirst, appLength, true));
        if (!match) match = fuzzy::typoMatch(term, titleFirst);
        if (!match) match = inTitleFirst(leavingOutOne(term, app, appFirst));
        if (!match) return std::nullopt;
        found.add(*match);
    }
    return found;
}

static std::optional<Found> matchName(const std::vector<std::u32string>& terms, const Text& text) {
    Found found;
    for (const std::u32string& term : terms) {
        auto match = fuzzy::match(term, text);
        if (!match) match = fuzzy::typoMatch(term, text);
        if (!match) return std::nullopt;
        found.add(*match);
    }
    return found;
}

/// Splits hits in "title app" into the ones on each line of the row.
static void setHits(Row& row, const std::set<int>& hits, int titleLength) {
    for (int hit : hits) {
        if (hit < titleLength) row.titleHits.insert(hit);
        else if (hit > titleLength) row.subtitleHits.insert(hit - titleLength - 1);
    }
}

/// Whether every term starts a word of `text`.
static bool startsWords(const std::vector<std::u32string>& terms, const Text& text) {
    return std::all_of(terms.begin(), terms.end(), [&](const std::u32string& term) {
        return fuzzy::substringMatch(term, text, [&](int start) { return text.startsWord(start); }).has_value();
    });
}

static bool hasTypo(int score) { return score < fuzzy::typoScoreBase / 2; }

// MARK: The list

struct Model::Web {
    /// The pages whose address starts with what was typed, the others that have it at the start of a word, and the rest.
    std::vector<Row> sites, exact, others;
};

/// A window, tab or app that was found.
struct Model::Candidate {
    Row row;
    Text text; // what it was found in
    bool hasTypo;
};

int Model::numberOfRow(int index, bool showsAll) const {
    return index < Pin::limit && (showsAll || (results_[index].isPinned && query_.empty())) ? index + 1 : 0;
}

const Row* Model::selected() const {
    return selection_ >= 0 && selection_ < int(results_.size()) ? &results_[selection_] : nullptr;
}

const Window* Model::window(uintptr_t hwnd) const {
    for (const Window& item : items_) if (item.hwnd == hwnd) return &item;
    return nullptr;
}

void Model::prepareForShow() {
    query_.clear();
    items_.clear();
    hasItems_ = false;
    tabs_.clear();
    unreadBrowsers_.clear();
    closing_.clear();
    pendingPick_ = pendingMoves_ = 0;
    pendingConfirm_ = false;
    selectionMovedByUser_ = false;
    placePins();
    refilter();
    listID_++;
    onChange();
}

void Model::setQuery(const std::wstring& query) {
    if (query == query_) return;
    query_ = query;
    selectionMovedByUser_ = true;
    pendingPick_ = pendingMoves_ = 0;
    pendingConfirm_ = false;
    refilter();
    listID_++;
    onChange();
}

void Model::setItems(std::vector<Window> items) {
    keepingSelection([&] {
        items_ = std::move(items);
        hasItems_ = true;
        placePins();
        refilter();
    });
    onChange();
    if (pendingMoves_) {
        const int pick = pendingPick_; // pressed after them, as Enter was
        const bool confirms = pendingConfirm_;
        move(std::exchange(pendingMoves_, 0));
        pendingPick_ = pick;
        pendingConfirm_ = confirms;
    }
    confirmIfReady();
    pickIfReady();
}

void Model::setApps(std::vector<AppPtr> apps) {
    keepingSelection([&] {
        apps_ = std::move(apps);
        refilter();
    });
    onChange();
}

void Model::setPages(Pages pages) {
    keepingSelection([&] {
        pages_ = std::move(pages);
        refilter();
    });
    onChange();
}

void Model::setTabs(const std::wstring& app, Tabs tabs) {
    keepingSelection([&] {
        if (tabs.empty()) tabs_.erase(app);
        else tabs_[app] = std::move(tabs);
        placePins();
        refilter();
    });
    onChange();
}

/// Makes a change to what's listed without moving the selection off the row the user picked, so Enter or Ctrl+W acts on that
/// row. Until the user types or moves, the selection is where they were before, which the change can bring. After that it
/// stays on its row, except at the top of a search, which stays on the best match.
void Model::keepingSelection(const std::function<void()>& change) {
    const Row* row = selected();
    std::optional<Row> before = row ? std::optional(*row) : std::nullopt;
    const int position = selection_;
    change();
    if (!selectionMovedByUser_ || !before || (!query_.empty() && position == 0)) return;
    const int index = indexOf(*before);
    selection_ = index >= 0 ? index : std::clamp(position, 0, std::max(0, int(results_.size()) - 1));
}

/// Where `row` is in the results now, or -1. A window that's listed as its tabs now is there as its current tab.
int Model::indexOf(const Row& row) const {
    for (size_t i = 0; i < results_.size(); i++) if (results_[i].id == row.id) return int(i);
    if (row.kind != Row::Kind::Window) return -1;
    for (size_t i = 0; i < results_.size(); i++) {
        const Row& other = results_[i];
        if (other.kind == Row::Kind::Tab && other.tab->hwnd == row.window.hwnd && other.tab->active) return int(i);
    }
    return -1;
}

Tabs Model::tabsOf(const Window& window) const {
    Tabs result;
    auto found = tabs_.find(window.app);
    if (found == tabs_.end()) return result;
    for (const TabPtr& tab : found->second) if (tab->hwnd == window.hwnd) result.push_back(tab);
    return result;
}

bool Model::isListedAsTabs(const Window& window) const { return !tabsOf(window).empty(); }

static TabPtr activeOf(const Tabs& tabs) {
    for (const TabPtr& tab : tabs) if (tab->active) return tab;
    return nullptr;
}

TabPtr Model::currentTab() const {
    for (const Window& item : items_) if (item.isCurrent) return activeOf(tabsOf(item));
    return nullptr;
}

/// Where you were before where you are now, if that's a tab: one you were on in the window you're in, or in the window you
/// came from, the tab you left it on.
TabPtr Model::previousTab() const {
    for (const Window& item : items_) {
        if (!item.isCurrent) continue;
        const Tabs tabs = tabsOf(item);
        for (const VisitedTab& visited : item.visitedTabs) {
            TabPtr tab = visited.find(tabs);
            if (tab && !tab->active) return tab;
        }
    }
    for (const Window& item : items_)
        if (item.isPrevious) return item.visitedTabs.empty() ? nullptr : item.visitedTabs[0].find(tabsOf(item));
    return nullptr;
}

Row Model::rowFor(const TabPtr& tab) const {
    const Window* item = window(tab->hwnd);
    return Row(tab, item && item->isMinimized ? L"Minimized" : L"");
}

/// The row a window has: its own, or if it's listed as its tabs, its current one's.
std::optional<Row> Model::rowFor(const Window& window) const {
    const Tabs tabs = tabsOf(window);
    if (tabs.empty()) return Row(window);
    TabPtr active = activeOf(tabs);
    return active ? std::optional(rowFor(active)) : std::nullopt;
}

void Model::refilter() {
    const auto terms = web::termsOf(query_);
    std::set<std::wstring> pinnedIDs;
    for (const Row& row : pinnedRows_) pinnedIDs.insert(row.id);
    sectionTitles_.clear();

    if (terms.empty()) {
        // Each browser window as its tabs, the current one (the window's own row) first, then the one you were on before it
        // if that was in this window too.
        const TabPtr previousTab = this->previousTab();
        std::wstring preselected;
        std::vector<Row> rows;
        int previous = -1;
        for (size_t i = 0; i < items_.size(); i++) if (items_[i].isPrevious) previous = int(i);
        // Not knowing where you were yet (just after launch), it's the window below the one you're in.
        if (previous < 0) previous = items_.size() > 1 && items_[0].isCurrent ? 1 : 0;
        for (size_t i = 0; i < items_.size(); i++) {
            const size_t start = rows.size();
            Tabs tabs = tabsOf(items_[i]);
            std::stable_sort(tabs.begin(), tabs.end(), [&](const TabPtr& a, const TabPtr& b) {
                auto place = [&](const TabPtr& tab) { return tab->active ? 0 : tab == previousTab ? 1 : 2; };
                return place(a) < place(b);
            });
            for (const TabPtr& tab : tabs) rows.push_back(rowFor(tab));
            if (tabs.empty()) rows.push_back(Row(items_[i]));
            if (int(i) == previous) preselected = rows[start].id;
        }
        if (previousTab) preselected = previousTab->rowID();
        // Pinned rows go first instead of where they'd be.
        results_ = pinnedRows_;
        for (Row& row : rows) if (!pinnedIDs.count(row.id)) results_.push_back(std::move(row));
        selection_ = 0;
        for (size_t i = 0; i < results_.size(); i++) if (results_[i].id == preselected) selection_ = int(i);
        return;
    }

    // Equal scores keep windows in order. A browser's tabs go where its front window is, the ones their windows show first.
    // Pinned rows come after others that match as well: they have a number, so what's searched for is more likely
    // something else.
    struct Entry {
        int score;
        std::vector<int> order;
        Row row;
        Text text;
        bool isOtherTab;
    };
    std::vector<Entry> found;
    for (size_t i = 0; i < items_.size(); i++) {
        const Window& item = items_[i];
        if (isListedAsTabs(item)) continue;
        const std::u32string title = chars::decode(item.displayTitle());
        // Without a title of its own it's listed by its app's name, which mustn't match twice ("notesnotes").
        const std::u32string app = item.title.empty() ? U"" : chars::decode(item.appName);
        const Text titleFirst(title + U' ' + app);
        auto match = matchTitle(terms, titleFirst, Text(app + U' ' + title), app);
        if (!match) continue;
        Row row(item);
        setHits(row, match->hits, int(title.size()));
        row.isPinned = pinnedIDs.count(row.id);
        found.push_back({match->score, {int(i)}, std::move(row), titleFirst, false});
    }
    for (const auto& [app, tabs] : tabs_) {
        std::map<uintptr_t, int> windowOrder;
        int place = -1;
        for (size_t i = 0; i < items_.size(); i++) {
            if (items_[i].app != app) continue;
            if (place < 0) place = int(i);
            windowOrder[items_[i].hwnd] = int(i);
        }
        const std::u32string browser = tabs.empty() ? U"" : chars::decode(tabs[0]->browserName);
        for (const TabPtr& tab : tabs) {
            if (!windowOrder.count(tab->hwnd)) continue; // closed since they were read
            auto match = matchTitle(terms, tab->nameText, tab->browserFirstText, browser);
            if (!match) continue;
            Row row = rowFor(tab);
            setHits(row, match->hits, int(chars::decode(tab->title).size()));
            row.isPinned = pinnedIDs.count(row.id);
            found.push_back({match->score, {place, tab->active ? 0 : 1, windowOrder[tab->hwnd], tab->index}, std::move(row), tab->nameText, !tab->active});
        }
    }
    std::stable_sort(found.begin(), found.end(), [](const Entry& a, const Entry& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.row.isPinned != b.row.isPinned) return b.row.isPinned;
        return a.order < b.order;
    });
    std::vector<Candidate> candidates;
    std::set<std::wstring> openTitles;
    int otherTabs = 0;
    for (Entry& entry : found) {
        if (entry.row.kind == Row::Kind::Tab) openTitles.insert(entry.row.title);
        if (entry.isOtherTab && !entry.row.isPinned && ++otherTabs > maxOtherTabs) continue;
        candidates.push_back({std::move(entry.row), std::move(entry.text), hasTypo(entry.score)});
    }

    struct MatchedApp {
        int score;
        bool isPinned;
        size_t nameLength;
        AppPtr app;
        std::set<int> hits;
    };
    std::vector<MatchedApp> matched;
    for (const AppPtr& app : apps_)
        if (auto match = matchName(terms, app->searchText))
            matched.push_back({match->score, pinnedIDs.count(app->key) > 0, chars::decode(app->name).size(), app, match->hits});
    // "Notes" before "Notes Helper"; `apps_` is in alphabetical order after that.
    std::stable_sort(matched.begin(), matched.end(), [](const MatchedApp& a, const MatchedApp& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.isPinned != b.isPinned) return b.isPinned;
        return a.nameLength < b.nameLength;
    });
    const bool hasExactApp = std::any_of(matched.begin(), matched.end(), [&](const MatchedApp& entry) { return startsWords(terms, entry.app->searchText); });
    if (matched.size() > maxApps) matched.erase(matched.begin() + maxApps, matched.end());
    for (const MatchedApp& entry : matched) {
        Row row(entry.app);
        for (int hit : entry.hits) if (hit < int(entry.nameLength)) row.titleHits.insert(hit);
        row.isPinned = entry.isPinned;
        candidates.push_back({std::move(row), entry.app->searchText, hasTypo(entry.score)});
    }
    // Only once every window and tab is there, so typing quickly and pressing Enter doesn't open a page again.
    arrangeSections(terms, std::move(candidates), hasExactApp, hasItems_ && unreadBrowsers_.empty() ? webRows(openTitles) : Web{});
    selection_ = 0;
}

static std::wstring trimmed(const std::wstring& text) {
    const size_t start = text.find_first_not_of(L" \t\u00A0\u3000"), end = text.find_last_not_of(L" \t\u00A0\u3000");
    return start == std::wstring::npos ? L"" : text.substr(start, end - start + 1);
}

/// The page at the query if that's an address, and the likeliest pages visited before. A Google search and a question to ChatGPT
/// are always the last ones.
Model::Web Model::webRows(const std::set<std::wstring>& openTitles) const {
    Web web;
    const std::wstring text = trimmed(query_);
    std::optional<std::wstring> url = web::address(text);
    auto isHTTP = [](const std::wstring& url) { return startsWith(url, L"http://"); };
    // A site that was only ever visited over http may not have https.
    if (url && startsWith(*url, L"https://") && !startsWith(lowered(text), L"https://")) {
        const std::wstring domain = PageAddress(lowered(*url)).domain;
        bool isVisited = false, isOnlyHTTP = true;
        for (const PagePtr& page : pages_) {
            if (page->address != domain && !startsWith(page->address, domain + L"/")) continue;
            isVisited = true;
            isOnlyHTTP = isOnlyHTTP && isHTTP(page->url) && std::all_of(page->twins.begin(), page->twins.end(), isHTTP);
        }
        if (isVisited && isOnlyHTTP) url = L"http" + url->substr(5);
    }
    if (url) web.sites.emplace_back(*url, L"Open " + text);

    // A page that's open is found as its tab. Windows only says what tabs are called, so that goes by the title, and only if
    // the tab is listed: another page can have the same one.
    Pages pages;
    for (const PagePtr& page : pages_) if (!openTitles.count(page->title)) pages.push_back(page);
    for (const web::Match& match : web::search(pages, web::termsOf(text), maxPages)) {
        // Without the page that was typed. Ones that only differ after the "?", like videos, are others.
        const Page& page = *match.page;
        if (url && page.address == web.sites[0].subtitle
            && (page.address.find(L'/') == std::wstring::npos || page.url.find(L'?') == std::wstring::npos || page.url == *url)) continue;
        (match.startsAddress ? web.sites : match.isExact ? web.exact : web.others).emplace_back(match);
    }
    std::wstring encoded;
    for (unsigned char c : web::toUTF8(text)) {
        if (c < 0x80 && isalnum(c)) encoded += wchar_t(c);
        else encoded += {L'%', L"0123456789ABCDEF"[c >> 4], L"0123456789ABCDEF"[c & 15]};
    }
    const Row google(L"https://www.google.com/search?q=" + encoded, L"Search Google", L"Search Google for \u201C" + text + L"\u201D");
    const Row chatGPT(L"https://chatgpt.com/?q=" + encoded, L"Ask ChatGPT", L"Ask ChatGPT \u201C" + text + L"\u201D");
    const bool isQuestion = text.ends_with(L'?');
    web.others.push_back(isQuestion ? chatGPT : google);
    web.others.push_back(isQuestion ? google : chatGPT);
    return web;
}

/// Whether `term` is only there as letters picked from `text`. One or two are found in about anything, so those don't count.
/// Nor do the starts of words in a row, as in "vsc", but four or more are likelier the app they start.
static bool isScattered(const std::u32string& term, const Text& text, bool hasExactApp) {
    if (term.size() < 3 || fuzzy::substringMatch(term, text, [](int) { return true; })) return false;
    const auto match = fuzzy::match(term, text);
    if ((hasExactApp && term.size() >= 4) || !match) return true;
    const std::set<int> hits(match->positions.begin(), match->positions.end());
    for (int j = *hits.begin(); j <= *hits.rbegin(); j++) {
        const char32_t c = text.normalized[j];
        const bool leavesWordOut = !hits.count(j) && text.normalized[j - 1] == U' ' && (chars::isLetter(c) || chars::isNumber(c));
        if (leavesWordOut || (hits.count(j) && !hits.count(j - 1) && !text.startsWord(j))) return true;
    }
    return false;
}

/// Puts what was found in its order. An app or a page that has what was typed comes before what was only found by a typo or by
/// scattered letters: "calc" is Calculator, not Calendar, and "mpi" isn't Spotify Premium.
void Model::arrangeSections(const std::vector<std::u32string>& terms, std::vector<Candidate> candidates, bool hasExactApp, Web web) {
    const bool isExact = hasExactApp || !web.sites.empty() || !web.exact.empty();
    const auto firstApp = std::find_if(candidates.begin(), candidates.end(), [](const Candidate& it) { return it.row.kind == Row::Kind::App; });
    const bool splitsTypos = isExact || (firstApp != candidates.end() && !firstApp->hasTypo);

    // What has every term at the start of a word comes before the sites that start with one, and what only has the letters
    // somewhere comes after them. What has it inside a word stays right below the sites.
    std::vector<Row> windows, apps, close, loose, typos;
    for (Candidate& it : candidates) {
        const bool isApp = it.row.kind == Row::Kind::App;
        const bool isLoose = isExact && std::any_of(terms.begin(), terms.end(), [&](const auto& term) { return isScattered(term, it.text, hasExactApp); });
        const bool isClear = !isExact || (!isLoose && (web.sites.empty() || startsWords(terms, it.text)));
        (it.hasTypo && splitsTypos ? typos : isLoose ? loose : !isClear ? close : isApp ? apps : windows).push_back(std::move(it.row));
    }
    loose.insert(loose.end(), std::make_move_iterator(typos.begin()), std::make_move_iterator(typos.end()));

    results_ = std::move(windows);
    auto add = [&](const wchar_t* title, std::initializer_list<std::vector<Row>*> parts) {
        const int start = int(results_.size());
        for (std::vector<Row>* rows : parts) results_.insert(results_.end(), std::make_move_iterator(rows->begin()), std::make_move_iterator(rows->end()));
        if (int(results_.size()) > start) sectionTitles_[start] = title;
    };
    add(L"Applications", {&apps});
    if (close.empty() && loose.empty()) return add(L"Web", {&web.sites, &web.exact, &web.others});
    if (close.empty()) {
        add(L"Web", {&web.sites, &web.exact});
        add(L"Other Matches", {&loose, &web.others});
    } else {
        add(L"Web", {&web.sites});
        add(L"Other Matches", {&close, &web.exact, &loose, &web.others});
    }
}

// MARK: Moving and choosing

void Model::move(int delta) {
    if (!hasItems_) {
        if (!pendingPick_ && !pendingConfirm_) pendingMoves_ += delta; // after those the panel is gone
        return;
    }
    const int count = int(results_.size());
    if (count == 0) return;
    selectionMovedByUser_ = true;
    pendingPick_ = 0;
    pendingConfirm_ = false;
    selection_ = ((selection_ + delta) % count + count) % count;
    onChange();
}

void Model::select(int index) {
    if (index < 0 || index >= int(results_.size())) return;
    selectionMovedByUser_ = true;
    selection_ = index;
    onChange();
}

void Model::confirm() {
    // What was typed can still be in a tab, or an address, which both wait for the tabs.
    if (!hasItems_ || (results_.empty() && !unreadBrowsers_.empty())) {
        pendingConfirm_ = !pendingPick_;
        return;
    }
    pendingConfirm_ = false;
    if (!selected()) return;
    const Row row = *selected(); // closing the panel changes the list
    switch (row.kind) {
    case Row::Kind::Window: onConfirm(row.window); break;
    case Row::Kind::Tab: onSwitchToTab(*row.tab); break;
    case Row::Kind::App: onOpen(*row.app); break;
    case Row::Kind::Page: onOpenPage(row.url, row.browser); break;
    }
}

/// For Enter that was pressed earlier.
void Model::confirmIfReady() {
    if (!pendingConfirm_ || !hasItems_) return;
    // Before there was a row to see, it's for where you were before, which can be another tab of the window you're in.
    for (const Window& item : items_)
        if (!selectionMovedByUser_ && item.isCurrent && item.visitedTabs.size() > 1 && unreadBrowsers_.count(item.app)) return;
    confirm();
}

void Model::cancel() {
    if (query_.empty()) onCancel();
    else setQuery(L"");
}

void Model::pick(int number) {
    if (pendingConfirm_) return; // pressed after Enter, once the panel would be gone
    pendingPick_ = number;
    pickIfReady();
}

void Model::pickIfReady() {
    if (pendingPick_ == 0 || !hasItems_) return;
    const int index = pendingPick_ - 1;
    // Until its browser's tabs are read, a pinned tab's row is one of the browser's windows.
    if (query_.empty() && index < int(pins_.size()) && pins_[index].kind == Pin::Kind::Tab && !foundPins_.count(pins_[index].id)
        && unreadBrowsers_.count(pins_[index].app)) return;
    pendingPick_ = 0;
    if (index >= int(results_.size())) return onBeep();
    selection_ = index;
    confirm();
}

void Model::setUnreadBrowsers(std::set<std::wstring> apps) {
    const bool isDone = apps.empty() && !unreadBrowsers_.empty();
    unreadBrowsers_ = std::move(apps);
    if (isDone && !query_.empty()) { // the web's rows wait for every tab
        keepingSelection([&] { refilter(); });
        onChange();
    }
    confirmIfReady();
    pickIfReady();
}

// MARK: Pins

void Model::setPins(std::vector<Pin> pins) {
    int id = 0;
    for (Pin& pin : pins) pin.id = ++id;
    pins_ = std::move(pins);
    placePins();
    refilter();
}

void Model::changePins(std::vector<Pin> pins) {
    if (pins == pins_) return;
    pins_ = std::move(pins);
    onPinsChange(pins_);
}

std::optional<Pin> Model::pinFor(const Row& row) const {
    Pin pin;
    for (const Pin& other : pins_) pin.id = std::max(pin.id, other.id);
    pin.id++;
    switch (row.kind) {
    case Row::Kind::Window:
        pin.app = row.window.app, pin.appName = row.window.appName, pin.kind = Pin::Kind::Window;
        pin.pid = row.window.pid, pin.hwnd = row.window.hwnd, pin.title = row.window.title;
        break;
    case Row::Kind::Tab:
        pin.app = row.tab->app, pin.appName = row.tab->browserName, pin.kind = Pin::Kind::Tab;
        pin.pid = row.tab->pid, pin.tabID = row.tab->id, pin.title = row.tab->title;
        break;
    case Row::Kind::App:
        pin.app = row.app->key, pin.appName = row.app->name;
        break;
    case Row::Kind::Page:
        break; // websites aren't pinned
    }
    return pin.app.empty() ? std::nullopt : std::optional(pin); // an app that wouldn't say what it is
}

/// Pins the selected row to the top of the list, below the ones pinned before, or unpins it.
void Model::togglePin() {
    if (!selected() || !hasItems_) return onBeep();
    const Row row = *selected();
    const int position = selection_;
    std::vector<Pin> pins = pins_;
    int pinned = -1;
    for (size_t i = 0; i < pinnedRows_.size(); i++) if (pinnedRows_[i].id == row.id) pinned = int(i);
    if (pinned >= 0) {
        pins.erase(pins.begin() + pinned);
    } else {
        auto pin = int(pins.size()) < Pin::limit ? pinFor(row) : std::nullopt;
        if (!pin) return onBeep();
        pins.push_back(*pin);
    }
    selectionMovedByUser_ = true;
    pendingPick_ = 0;
    changePins(std::move(pins));
    placePins();
    refilter();
    // The selection goes along with the row. Not when it's unpinned from the top, though: the next pin has its place then, so
    // pressing Ctrl+P again unpins that one.
    const int place = pinned >= 0 && query_.empty() ? position : indexOf(row);
    selection_ = std::clamp(place >= 0 ? place : position, 0, std::max(0, int(results_.size()) - 1));
    listID_++;
    onChange();
}

static std::wstring withoutVersion(std::wstring path) {
    std::erase_if(path, [](wchar_t c) { return c == L'.' || (c >= L'0' && c <= L'9'); });
    return path;
}

/// Finds each pin's row: its window or tab, or else what comes closest, down to opening its app. Every pin has one, or the
/// ones after it would change numbers. That goes for an app that isn't there too: it may just be updating.
void Model::placePins() {
    pinnedRows_.clear();
    foundPins_.clear();
    if (pins_.empty() || !hasItems_) return;

    std::vector<Pin> pins = pins_;
    // Some apps, like Discord and Slack, install each version in a folder of its own.
    // shortcut: until the new version has run once, the pin opens the old one, if that's still there.
    for (Pin& pin : pins) {
        if (pin.app.find(L'\\') == std::wstring::npos) continue;
        auto isRunning = [&](const Window& item) { return item.app == pin.app; };
        if (std::any_of(items_.begin(), items_.end(), isRunning)) continue;
        for (const Window& item : items_) {
            // One with a pin of its own is installed beside it.
            if (std::any_of(pins_.begin(), pins_.end(), [&](const Pin& other) { return other.app == item.app; })) continue;
            if (item.appName == pin.appName && withoutVersion(item.app) == withoutVersion(pin.app)) pin.app = item.app;
        }
    }
    std::vector<std::optional<Row>> rows(pins.size());
    std::set<std::wstring> taken;
    using Items = std::vector<const Window*>;
    /// Gives the pins without a row yet the one `find` has for them, if no other pin has that already.
    auto place = [&](auto find) {
        for (size_t i = 0; i < pins.size(); i++) {
            if (rows[i]) continue;
            Items windows;
            for (const Window& item : items_) if (item.app == pins[i].app) windows.push_back(&item);
            auto tabs = tabs_.find(pins[i].app);
            std::optional<Row> row = find(pins[i], windows, tabs == tabs_.end() ? Tabs() : tabs->second);
            if (row && taken.insert(row->id).second) rows[i] = std::move(row);
        }
    };
    auto isFree = [&](const Row& row) { return !taken.count(row.id); };
    /// Notes what `pin` is now, which is what finds it next time.
    auto foundWindow = [&](Pin& pin, const Window& item) -> std::optional<Row> {
        auto row = rowFor(item);
        if (!row || !isFree(*row)) return std::nullopt;
        pin.pid = item.pid, pin.hwnd = item.hwnd, pin.title = item.title;
        foundPins_.insert(pin.id);
        return row;
    };
    auto foundTab = [&](Pin& pin, const TabPtr& tab) -> std::optional<Row> {
        Row row = rowFor(tab);
        if (!isFree(row)) return std::nullopt;
        pin.pid = tab->pid, pin.tabID = tab->id, pin.title = tab->title;
        foundPins_.insert(pin.id);
        return row;
    };

    // The same window or tab, by ID, wherever it is and whatever it shows now.
    place([&](Pin& pin, const Items& windows, const Tabs& tabs) -> std::optional<Row> {
        if (pin.kind == Pin::Kind::Tab && !pin.tabID.empty())
            for (const TabPtr& tab : tabs) if (tab->pid == pin.pid && tab->id == pin.tabID) return foundTab(pin, tab);
        if (pin.kind == Pin::Kind::Window)
            for (const Window* item : windows) if (item->pid == pin.pid && item->hwnd == pin.hwnd) return foundWindow(pin, *item);
        return std::nullopt;
    });
    // What it was before its app restarted.
    place([&](Pin& pin, const Items& windows, const Tabs& tabs) -> std::optional<Row> {
        if (pin.title.empty()) return std::nullopt;
        if (pin.kind == Pin::Kind::Tab) {
            for (const TabPtr& tab : tabs) if (tab->title == pin.title && isFree(rowFor(tab))) return foundTab(pin, tab);
        } else if (pin.kind == Pin::Kind::Window) {
            for (const Window* item : windows) {
                if (item->title != pin.title) continue;
                auto row = rowFor(*item);
                if (row && isFree(*row)) return foundWindow(pin, *item);
            }
        }
        return std::nullopt;
    });
    // The app: the window of it you'd come to.
    place([&](Pin&, const Items& windows, const Tabs&) -> std::optional<Row> {
        for (const Window* item : windows) {
            auto row = rowFor(*item);
            if (row && isFree(*row)) return row;
        }
        return std::nullopt;
    });
    // Or if other pins have all of those, opening it.
    for (size_t i = 0; i < pins.size(); i++) {
        if (!rows[i]) {
            auto app = std::make_shared<App>();
            app->key = pins[i].app, app->name = pins[i].appName, app->detail = L"App";
            for (const AppPtr& known : apps_) if (known->key == app->key) *app = *known;
            Row row(app);
            if (!taken.insert(row.id).second) row.id += L" " + std::to_wstring(pins[i].id);
            rows[i] = std::move(row);
        }
        rows[i]->isPinned = true;
        pinnedRows_.push_back(*rows[i]);
    }
    changePins(std::move(pins));
}

// MARK: Closing, quitting and minimizing

void Model::closeSelected() {
    if (!selected() || selected()->kind == Row::Kind::App) return onBeep();
    const Row row = *selected();
    if (row.kind == Row::Kind::Page) {
        // Takes one visited before out of the suggestions. An address that was typed and a search aren't in there.
        if (std::none_of(pages_.begin(), pages_.end(), [&](const PagePtr& page) { return page->url == row.url; })) return onBeep();
        onRemovePage(row.url);
        removingRows([&](const Row& other) { return other.id == row.id; }, [&] {
            std::erase_if(pages_, [&](const PagePtr& page) { return page->url == row.url; });
            refilter();
        });
        selectionMovedByUser_ = true;
        return onChange();
    }
    auto earlier = closing_.find(row.id);
    if (earlier != closing_.end() && !earlier->second.isOver) return; // pressing it again mustn't close another one
    selectionMovedByUser_ = true;
    // The row is about to become one of the window's tabs, which is what it looks like already.
    if (row.kind == Row::Kind::Window && unreadBrowsers_.count(row.window.app)) return onBeep();
    int pin = 0;
    for (size_t i = 0; i < pinnedRows_.size(); i++) if (pinnedRows_[i].id == row.id) pin = pins_[i].id;
    closing_[row.id] = {pin};
    if (row.kind == Row::Kind::Window) onCloseWindow(row.window);
    else onCloseTab(*row.tab);
}

void Model::closeEnded(const std::wstring& rowID) {
    auto found = closing_.find(rowID);
    if (found != closing_.end()) found->second.isOver = true;
}

void Model::unpinClosed(const std::wstring& rowID) {
    auto found = closing_.find(rowID);
    if (found == closing_.end()) return;
    std::vector<Pin> pins = pins_;
    std::erase_if(pins, [&](const Pin& pin) { return pin.id == found->second.pin; });
    closing_.erase(found);
    changePins(std::move(pins));
}

/// Makes a change that takes rows out without moving the selection: it stays on its row, or if that one went, goes to the next
/// one.
void Model::removingRows(const std::function<bool(const Row&)>& isRemoved, const std::function<void()>& change) {
    const std::vector<Row> before = results_;
    const int position = selection_;
    change();
    if (position >= int(before.size())) return;
    const Row& row = before[position];
    const int last = std::max(0, int(results_.size()) - 1);
    const int index = isRemoved(row) ? -1 : indexOf(row);
    if (index >= 0) {
        selection_ = index;
    } else if (row.isPinned && query_.empty() && !isRemoved(row)) {
        selection_ = std::min(position, last);
    } else {
        const int place = position - int(std::count_if(before.begin(), before.begin() + position, isRemoved));
        // Usually that's the one in the same place. But the sections can change, as when the page of a closed tab is listed now.
        // One of the same kind that wasn't listed before has moved up because there's room.
        auto isPage = [](const Row& row) { return row.kind == Row::Kind::Page; };
        const bool hasMovedUp = place < int(results_.size()) && isPage(results_[place]) == isPage(row)
            && std::none_of(before.begin(), before.end(), [&](const Row& other) { return other.id == results_[place].id; });
        int next = -1;
        for (size_t i = position; i < before.size() && next < 0 && !hasMovedUp; i++) if (!isRemoved(before[i])) next = indexOf(before[i]);
        selection_ = next >= 0 ? next : std::clamp(place, 0, last);
    }
}

void Model::windowClosed(uintptr_t hwnd) {
    const Window* item = window(hwnd);
    if (!item) return;
    const std::wstring app = item->app, rowID = item->rowID();
    bool isUnpinned = closing_.count(rowID) > 0;
    unpinClosed(rowID);
    // Closing a window's last tab closes the window, which can be noticed first.
    for (const Row& row : pinnedRows_) {
        if (row.kind != Row::Kind::Tab || row.tab->hwnd != hwnd || !closing_.count(row.id)) continue;
        unpinClosed(row.id);
        isUnpinned = true;
    }
    removingRows(
        // A pinned row stays, to open the app again, unless it was closed from here.
        [&](const Row& row) {
            const bool isIts = row.id == rowID || (row.kind == Row::Kind::Tab && row.tab->hwnd == hwnd);
            return isIts && (!row.isPinned || !query_.empty() || isUnpinned);
        },
        [&] {
            std::erase_if(items_, [&](const Window& other) { return other.hwnd == hwnd; });
            auto tabs = tabs_.find(app);
            if (tabs != tabs_.end()) {
                std::erase_if(tabs->second, [&](const TabPtr& tab) { return tab->hwnd == hwnd; });
                if (tabs->second.empty()) tabs_.erase(tabs);
            }
            placePins();
            refilter();
        });
    onChange();
}

void Model::tabClosed(const Tab& tab, bool isClosed, Tabs left) {
    const std::wstring rowID = tab.rowID();
    if (isClosed) unpinClosed(rowID);
    closing_.erase(rowID);
    removingRows([&](const Row& row) { return isClosed && row.id == rowID; }, [&] {
        if (left.empty()) tabs_.erase(tab.app);
        else tabs_[tab.app] = std::move(left);
        placePins();
        refilter();
    });
    onChange();
}

void Model::quitSelected() {
    const std::wstring app = selected() ? selected()->appKey() : L"";
    if (app.empty()) return onBeep();
    selectionMovedByUser_ = true;
    onQuit(app);
}

void Model::minimizeSelected() {
    const Row* row = selected();
    const Window* item = !row || (row->kind != Row::Kind::Window && row->kind != Row::Kind::Tab) ? nullptr
        : window(row->kind == Row::Kind::Tab ? row->tab->hwnd : row->window.hwnd);
    if (!item || item->isMinimized) return onBeep();
    selectionMovedByUser_ = true;
    pendingPick_ = 0;
    onMinimize(Window(*item));
}

void Model::minimizeSelectedApp() {
    const std::wstring app = selected() ? selected()->appKey() : L"";
    if (!std::any_of(items_.begin(), items_.end(), [&](const Window& item) { return item.app == app && !item.isMinimized; }))
        return onBeep();
    selectionMovedByUser_ = true;
    pendingPick_ = 0;
    onMinimizeApp(app);
}

/// Leaves the rows where they are, with their new badge. The next time the panel opens they're further down.
void Model::setMinimized(uintptr_t hwnd, bool isMinimized) {
    for (Window& item : items_) {
        if (item.hwnd != hwnd || item.isMinimized == isMinimized) continue;
        keepingSelection([&] {
            item.isMinimized = isMinimized;
            placePins();
            refilter();
        });
        return onChange();
    }
}

// MARK: Titles, versions and releases

bool isApp(const std::wstring& name, const std::wstring& id, const std::wstring& target) {
    const std::wstring place = lowered(target.empty() ? id : target);
    if (name.empty() || place.empty() || lowered(name).starts_with(L"uninstall ")) return false;
    if (place.starts_with(L"http:") || place.starts_with(L"https:")) return false;
    if (target.empty() || place.starts_with(L"::")) return true;
    const std::wstring file = place.substr(place.find_last_of(L"\\/") + 1);
    if (file.starts_with(L"unins")) return false;
    const size_t dot = file.rfind(L'.');
    if (dot == std::wstring::npos) return place.find(L"://") != std::wstring::npos; // or it's a folder
    static const std::set<std::wstring> documents{L".txt", L".rtf", L".pdf", L".doc", L".docx", L".htm", L".html", L".mht", L".chm",
                                                  L".hlp", L".url", L".website", L".md", L".log", L".ini", L".xml"};
    return !documents.count(file.substr(dot));
}

std::wstring titleWithoutApp(std::wstring title, const std::wstring& appName) {
    // Edge puts a zero-width space in its own name. Not the joiners, which Persian words and combined emoji need.
    std::erase_if(title, [](wchar_t c) { return c == 0x200B || c == 0x200E || c == 0x200F; });
    for (wchar_t& c : title) if (c < L' ') c = L' '; // a line break, which would be drawn as one
    size_t separator = std::wstring::npos;
    for (const wchar_t* dash : {L" - ", L" \u2013 ", L" \u2014 "}) {
        const size_t found = title.rfind(dash);
        if (found != std::wstring::npos && (separator == std::wstring::npos || found > separator)) separator = found;
    }
    if (separator == std::wstring::npos || separator == 0) return title;
    // One can have the maker's name in front that the other doesn't: "Report - Word" in Microsoft Word.
    const std::wstring tail = L" " + lowered(std::wstring_view(title).substr(separator + 3)), app = L" " + lowered(appName);
    if (tail.size() > 1 && app.size() > 1 && (tail.ends_with(app) || app.ends_with(tail))) title.erase(separator);
    return title;
}

std::wstring titleWithoutTabState(std::wstring name) {
    static const std::set<std::wstring> states{
        L"Left view", L"Right view", L"Top view", L"Bottom view", L"Part of unnamed group", L"Pinned", L"Crashed", L"Network error",
        L"Permission requested, press F6 to respond", L"Audio playing", L"Audio muted", L"Camera and microphone recording",
        L"Microphone recording", L"Camera recording", L"Tab content shared", L"Desktop content shared",
        L"Video playing in picture-in-picture mode", L"Bluetooth device connected", L"Bluetooth scan active", L"USB device connected",
        L"HID device connected", L"Serial port connected", L"VR presenting to headset", L"Inactive tab", L"Memory usage", L"High memory usage"};
    bool isAfterAmount = false; // "175MB", which only goes if what it's an amount of does
    std::wstring result = name;
    for (;;) {
        const size_t separator = name.rfind(L" - ");
        if (separator == std::wstring::npos) return result;
        const std::wstring last = name.substr(separator + 3);
        const bool isAmount = !last.empty() && iswdigit(last[0]) && (last.ends_with(L"B") || last.ends_with(L" freed up"));
        if (!states.count(last) && !last.starts_with(L"Part of group ") && (!isAmount || isAfterAmount)) return result;
        name.erase(separator);
        isAfterAmount = isAmount;
        if (!isAmount) result = name;
    }
}

std::vector<int> parseVersion(std::string_view text) {
    std::vector<int> numbers;
    if (!text.empty() && (text[0] == 'v' || text[0] == 'V')) text.remove_prefix(1);
    bool inNumber = false;
    for (char c : text) {
        if (c >= '0' && c <= '9') {
            if (!inNumber) numbers.push_back(0);
            inNumber = true;
            if (numbers.back() > 100'000) return {};
            numbers.back() = numbers.back() * 10 + (c - '0');
        } else if (c == '.' && inNumber) {
            inNumber = false;
        } else {
            break; // only the number part of "1.2-beta"
        }
    }
    return numbers;
}

bool isNewer(const std::vector<int>& a, const std::vector<int>& b) {
    for (size_t i = 0; i < std::max(a.size(), b.size()); i++) {
        const int x = i < a.size() ? a[i] : 0, y = i < b.size() ? b[i] : 0;
        if (x != y) return x > y;
    }
    return false;
}

Release newestRelease(std::string_view answer) {
    static constexpr std::string_view prefix = "windows-v";
    Release newest;
    for (std::string_view release : json::objectsIn(answer)) {
        if (!json::valueOf(release, "prerelease").starts_with("false") || !json::valueOf(release, "draft").starts_with("false")) continue;
        std::string_view tag = json::valueOf(release, "tag_name");
        if (!tag.starts_with('"')) continue;
        tag.remove_prefix(1);
        tag = tag.substr(0, tag.find('"'));
        // It goes into the download's address, so nothing but a number may follow.
        if (!tag.starts_with(prefix) || tag.find_first_not_of("0123456789.", prefix.size()) != std::string_view::npos) continue;
        const std::vector<int> version = parseVersion(tag.substr(prefix.size()));
        // It can be a moment before its file is there.
        bool hasInstaller = false;
        for (std::string_view asset : json::objectsIn(json::valueOf(release, "assets")))
            hasInstaller |= json::valueOf(asset, "name").starts_with("\"LightswitchSetup.exe\"");
        if (hasInstaller && !version.empty() && isNewer(version, newest.version)) newest = {version, std::string(tag)};
    }
    return newest;
}
