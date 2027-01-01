#include "model.h"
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
/// The shortest term matched with the app name first ("crweb"). Shorter ones would match nearly everything.
static constexpr int minimumAppFirstTerm = 4;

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

std::wstring Row::appKey() const {
    return kind == Kind::Window ? window.app : kind == Kind::Tab ? tab->app : L"";
}

std::wstring Row::spokenLabel() const {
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

static std::vector<std::u32string> termsOf(const std::wstring& query) {
    std::vector<std::u32string> terms(1);
    for (char32_t c : chars::decode(query)) {
        if (c >= 0x300 && c < 0x370) continue; // an accent typed after its letter, as Windows' Vietnamese keyboard does
        if (!chars::isSpace(c) && c != 0x200B) terms.back() += c; // an invisible space comes with some pasted text
        else if (!terms.back().empty()) terms.emplace_back();
    }
    if (terms.back().empty()) terms.pop_back();
    // Each once: pasted text can repeat one a thousand times.
    std::sort(terms.begin(), terms.end());
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
    return terms;
}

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
    const Text name = text.first(length);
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

// MARK: The list

int Model::numberOfRow(int index, bool showsAll) const {
    return index < Pin::limit && (showsAll || (results_[index].isPinned && query_.empty())) ? index + 1 : 0;
}

std::wstring Model::noMatches() const { return hasTabs() ? L"No matching windows, tabs or apps" : L"No matching windows or apps"; }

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
        const int pick = pendingPick_; // pressed after them
        move(std::exchange(pendingMoves_, 0));
        pendingPick_ = pick;
    }
    if (std::exchange(pendingConfirm_, false)) return confirm();
    pickIfReady();
}

void Model::setApps(std::vector<AppPtr> apps) {
    keepingSelection([&] {
        apps_ = std::move(apps);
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
    const auto terms = termsOf(query_);
    std::set<std::wstring> pinnedIDs;
    for (const Row& row : pinnedRows_) pinnedIDs.insert(row.id);
    firstAppIndex_ = -1;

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
        bool isOtherTab;
    };
    std::vector<Entry> found;
    for (size_t i = 0; i < items_.size(); i++) {
        const Window& item = items_[i];
        if (isListedAsTabs(item)) continue;
        const std::u32string title = chars::decode(item.displayTitle());
        // Without a title of its own it's listed by its app's name, which mustn't match twice ("notesnotes").
        const std::u32string app = item.title.empty() ? U"" : chars::decode(item.appName);
        auto match = matchTitle(terms, Text(title + U' ' + app), Text(app + U' ' + title), app);
        if (!match) continue;
        Row row(item);
        setHits(row, match->hits, int(title.size()));
        row.isPinned = pinnedIDs.count(row.id);
        found.push_back({match->score, {int(i)}, std::move(row), false});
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
            found.push_back({match->score, {place, tab->active ? 0 : 1, windowOrder[tab->hwnd], tab->index}, std::move(row), !tab->active});
        }
    }
    std::stable_sort(found.begin(), found.end(), [](const Entry& a, const Entry& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.row.isPinned != b.row.isPinned) return b.row.isPinned;
        return a.order < b.order;
    });
    results_.clear();
    int otherTabs = 0;
    for (Entry& entry : found) {
        if (entry.isOtherTab && !entry.row.isPinned && ++otherTabs > maxOtherTabs) continue;
        results_.push_back(std::move(entry.row));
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
    if (matched.size() > maxApps) matched.erase(matched.begin() + maxApps, matched.end());
    if (!matched.empty()) firstAppIndex_ = int(results_.size());
    for (const MatchedApp& entry : matched) {
        Row row(entry.app);
        for (int hit : entry.hits) if (hit < int(entry.nameLength)) row.titleHits.insert(hit);
        row.isPinned = entry.isPinned;
        results_.push_back(std::move(row));
    }
    selection_ = 0;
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
    if (!hasItems_) {
        pendingConfirm_ = !pendingPick_;
        return;
    }
    if (!selected()) return;
    const Row row = *selected(); // closing the panel changes the list
    switch (row.kind) {
    case Row::Kind::Window: onConfirm(row.window); break;
    case Row::Kind::Tab: onSwitchToTab(*row.tab); break;
    case Row::Kind::App: onOpen(*row.app); break;
    }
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
    unreadBrowsers_ = std::move(apps);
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

/// Makes a change that takes rows out without moving the selection: it stays on its row, or if that one went, in the same
/// place, on the row that took its place.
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
        const int removed = int(std::count_if(before.begin(), before.begin() + position, isRemoved));
        selection_ = std::clamp(position - removed, 0, last);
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
    const Window* item = !row || row->kind == Row::Kind::App ? nullptr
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

static std::wstring lowered(std::wstring_view text) {
    std::wstring result(text);
    for (wchar_t& c : result) c = wchar_t(towlower(wint_t(c)));
    return result;
}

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

/// What comes after `"key":` in `json`. A quote inside a JSON string is always written \", so text in a release's notes can't
/// look like a key.
static std::string_view valueOf(std::string_view json, const std::string& key) {
    const std::string quoted = "\"" + key + "\"";
    for (size_t at = json.find(quoted); at != std::string_view::npos; at = json.find(quoted, at + 1)) {
        size_t i = json.find_first_not_of(" \t\r\n", at + quoted.size());
        if (i == std::string_view::npos || json[i] != ':') continue;
        i = json.find_first_not_of(" \t\r\n", i + 1);
        return i == std::string_view::npos ? std::string_view() : json.substr(i);
    }
    return {};
}

/// The objects in a JSON list, each with everything in it.
static std::vector<std::string_view> objectsIn(std::string_view list) {
    std::vector<std::string_view> objects;
    int depth = 0;
    size_t start = 0;
    bool inString = false;
    for (size_t i = 0; i < list.size(); i++) {
        const char c = list[i];
        if (inString) {
            if (c == '\\') i++;
            else if (c == '"') inString = false;
        } else if (c == '"') {
            inString = true;
        } else if (c == '{') {
            if (depth++ == 0) start = i;
        } else if (c == '}' && depth > 0 && --depth == 0) {
            objects.push_back(list.substr(start, i - start + 1));
        }
    }
    return objects;
}

Release newestRelease(std::string_view json) {
    static constexpr std::string_view prefix = "windows-v";
    Release newest;
    for (std::string_view release : objectsIn(json)) {
        if (!valueOf(release, "prerelease").starts_with("false") || !valueOf(release, "draft").starts_with("false")) continue;
        std::string_view tag = valueOf(release, "tag_name");
        if (!tag.starts_with('"')) continue;
        tag.remove_prefix(1);
        tag = tag.substr(0, tag.find('"'));
        // It goes into the download's address, so nothing but a number may follow.
        if (!tag.starts_with(prefix) || tag.find_first_not_of("0123456789.", prefix.size()) != std::string_view::npos) continue;
        const std::vector<int> version = parseVersion(tag.substr(prefix.size()));
        // It can be a moment before its file is there.
        bool hasInstaller = false;
        for (std::string_view asset : objectsIn(valueOf(release, "assets")))
            hasInstaller |= valueOf(asset, "name").starts_with("\"LightswitchSetup.exe\"");
        if (hasInstaller && !version.empty() && isNewer(version, newest.version)) newest = {version, std::string(tag)};
    }
    return newest;
}
