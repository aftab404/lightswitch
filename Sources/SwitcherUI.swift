import AppKit
import Carbon.HIToolbox
import SwiftUI

enum Layout {
    static let width: CGFloat = 680
    static let searchHeight: CGFloat = 56
    static let rowHeight: CGFloat = 46
    static let sectionTitleHeight: CGFloat = 28
    static let listPadding: CGFloat = 8
    static let maxVisibleRows = 8
    static let cornerRadius: CGFloat = 26
    /// Transparent space around the card inside the window, so our own shadow isn't clipped.
    static let shadowMargin: CGFloat = 40

    /// Where the card's top edge sits on a screen, roughly where Spotlight appears.
    static func cardTop(on screen: NSScreen) -> CGFloat {
        screen.visibleFrame.maxY - screen.visibleFrame.height * 0.22
    }
}

// MARK: Model

@MainActor
final class SwitcherModel: ObservableObject {
    struct Result: Identifiable {
        enum Target {
            case window(WindowItem)
            case tab(BrowserTab)
            case app(InstalledApp)
            /// `name` is what it does without what's searched for, like "Search Google". Without a browser it opens in the
            /// default one.
            case page(URL, name: String, browser: Browser?)
        }

        let target: Target
        let id: String
        let title: String
        let subtitle: String
        let icon: NSImage?
        let badge: String?
        var titleHits: Set<Int> = []
        var subtitleHits: Set<Int> = []
        var isPinned = false
        /// Whether it's the search on the web, which shows the keys for where else to search.
        var isSearch = false
        /// Whether it's one of the searches listed once Google or YouTube was chosen. They only differ in what's searched for.
        var isSuggestion = false

        init(_ item: WindowItem) {
            target = .window(item)
            id = item.id
            title = item.displayTitle
            subtitle = item.appName
            icon = item.icon
            badge = item.badge
        }

        /// `badge` is its window's, like "Minimized".
        init(_ tab: BrowserTab, badge: String? = nil) {
            target = .tab(tab)
            id = tab.id
            title = tab.title
            subtitle = tab.subtitle
            icon = tab.icon
            self.badge = badge
        }

        init(_ app: InstalledApp, id: String? = nil) {
            target = .app(app)
            self.id = id ?? app.path
            title = app.name
            subtitle = app.folder
            icon = InstalledApps.icon(for: app)
            badge = "Open"
        }

        /// A web page to open in the browser, or a search on one, whose `title` also says what for.
        init(page: URL, name: String, title: String? = nil, icon: NSImage?) {
            target = .page(page, name: name, browser: nil)
            id = page.absoluteString
            self.title = title ?? name
            subtitle = title == nil ? PageAddress(id).text : PageAddress(id).domain
            self.icon = icon
            badge = nil
        }

        init(_ page: BrowserHistory.Page, icon: NSImage?, titleHits: Set<Int>, subtitleHits: Set<Int>) {
            // With its address, or an app and its website would sound the same.
            target = .page(page.url, name: "Open \(page.title)" + (page.title == page.address ? "" : ", \(page.address)"), browser: page.browser)
            id = page.url.absoluteString
            title = page.title
            subtitle = page.address
            self.icon = icon
            badge = nil
            self.titleHits = titleHits
            self.subtitleHits = subtitleHits
        }

        /// What VoiceOver calls the row.
        var spokenLabel: String {
            let parts: [String?] = switch target {
            // Without a title of its own the window goes by its app's name already.
            case .window(let item): [title, item.title.isEmpty ? nil : item.appName, badge]
            case .tab(let tab): [title, tab.browserName, badge]
            // "Calculator, Open" would sound like it's open already.
            case .app: ["Open \(title)"]
            // Not what's searched for, which would be read out again with every letter typed.
            case .page(_, let name, _): [name]
            }
            return (parts + [isPinned ? "pinned" : nil]).compactMap { $0 }.joined(separator: ", ")
        }

        /// The running app the row belongs to: a tab's is its browser. nil for an app that isn't running, and a page.
        var pid: pid_t? {
            switch target {
            case .window(let item): item.pid
            case .tab(let tab): tab.pid
            case .app, .page: nil
            }
        }
    }

    /// One or two letters match most installed apps, so only the best few are listed.
    private static let maxApps = 6
    /// The same goes for tabs other than the ones windows show, which can number in the hundreds.
    private static let maxOtherTabs = 10
    /// And for pages visited before.
    private static let maxPages = 5
    /// The shortest term matched with the app name first ("crweb"). Shorter ones would pick out a letter or two from
    /// both and match nearly everything.
    private static let minimumAppFirstTerm = 4

    @Published var query = "" {
        didSet {
            guard query != oldValue else { return }
            selectionMovedByUser = true
            pendingPick = nil
            pendingMoves = 0
            fetchSuggestions()
            refilter()
        }
    }
    /// Matching windows and browser tabs, then matching apps that aren't running, then `Web.rows`.
    @Published private(set) var results: [Result] = [] {
        didSet { announceSoon() }
    }
    /// What's above the rows of `results` that start a section.
    private(set) var sectionTitles: [Int: String] = [:]
    @Published var selection = 0 {
        didSet { announceSoon() }
    }
    @Published private(set) var showCount = 0
    /// Without the permission macOS hides window titles, so only app rows can be listed, for some apps or all of them.
    @Published private(set) var permissionNotice: Permission.Notice?

    var items: [WindowItem] = [] {
        didSet {
            if !items.isEmpty { isListed = true }
            // A window list read before an app quit or a window closed can arrive after.
            if !quit.isEmpty || !closed.isEmpty { items.removeAll { quit.contains($0.pid) || closed.contains($0.windowID) } }
            keepingSelection {
                matchTabWindows()
                placePins()
                refilter()
            }
            if !items.isEmpty, pendingMoves != 0 {
                let pick = pendingPick // pressed after them
                move(pendingMoves)
                (pendingMoves, pendingPick) = (0, pick)
            }
            pickIfReady()
        }
    }
    /// Whether the windows are there. Once they are, closing all of them can leave none.
    private var isListed = false
    /// Installed apps to offer when the query matches them.
    var apps: [InstalledApp] = [] {
        didSet { keepingSelection { refilter() } }
    }
    /// The pages visited most, to offer when the query matches them.
    var pages: [BrowserHistory.Page] = [] {
        didSet { keepingSelection { refilter() } }
    }
    /// The tabs of each browser that could be read, by pid. They're listed in place of that browser's windows:
    /// a browser window's row is just its current tab.
    private var tabs: [pid_t: [BrowserTab]] = [:]
    /// The row each of those browsers' windows had in `items`, by pid and `BrowserTab.windowOrder`. A window on
    /// another Space can have none.
    private var tabWindowRows: [pid_t: [Int: WindowItem]] = [:] {
        didSet { tabWindowIDs = Set(tabWindowRows.values.flatMap { $0.values.map(\.id) }) }
    }
    private var tabWindowIDs: Set<String> = []

    var onConfirm: (WindowItem) -> Void = { _ in }
    /// The tab, and its window's row if the window could be told apart from the browser's others by title.
    var onSwitchToTab: (BrowserTab, WindowItem?) -> Void = { _, _ in }
    var onOpen: (InstalledApp) -> Void = { _ in }
    var onOpenPage: (URL, Browser?) -> Void = { _, _ in }
    var onCloseWindow: (WindowItem) -> Void = { _ in }
    var onCloseTab: (BrowserTab) -> Void = { _ in }
    var onRemovePage: (URL) -> Void = { _ in }
    var onQuit: (pid_t) -> Void = { _ in }
    var onMinimize: (WindowItem) -> Void = { _ in }
    var onHide: (pid_t) -> Void = { _ in }
    /// Whether every row that has one shows its number, which they do while ⌘ is held. Pinned rows always do.
    @Published private(set) var showsNumbers = false
    private var showingNumbers: DispatchWorkItem?

    /// ⌘ went down or up. The numbers wait a moment, so they don't flash up when ⌘ is still down from the shortcut that
    /// opened the panel, or is there for another one.
    func commandKey(isDown: Bool) {
        showingNumbers?.cancel()
        showingNumbers = nil
        guard isDown else {
            if showsNumbers { showsNumbers = false }
            return
        }
        guard !showsNumbers else { return }
        let work = DispatchWorkItem { [weak self] in self?.showsNumbers = true }
        showingNumbers = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.4, execute: work)
    }

    /// The number a row shows: the one that goes to it with ⌘. While searching, pinned rows are in other places.
    func number(ofRow index: Int) -> Int? {
        index < Pin.limit && (showsNumbers || results[index].isPinned && query.isEmpty) ? index + 1 : nil
    }

    /// The button beside the notice was clicked.
    var onPermissionNotice: (Permission.Notice) -> Void = { _ in }
    var onCancel: () -> Void = {}
    var onHeightChange: (CGFloat) -> Void = { _ in }
    /// Something for VoiceOver to say. Only called while it's on.
    var onAnnounce: (String) -> Void = { _ in }

    /// The app that was frontmost when the panel opened. Its top window is the one the user is already in.
    private var currentAppPID: pid_t?
    /// Rows whose window or tab is being closed, so pressing ⌘W on one again doesn't close another tab at the same
    /// address. With each, its pin if it's pinned, which goes once it has closed.
    private var closing: [String: UUID?] = [:]
    /// Whether the user has typed or moved the selection since the panel opened. Until then it follows where they were
    /// before, which can be a tab that's only listed once its browser's tabs arrive.
    private var selectionMovedByUser = false
    /// Apps that quit while the panel was open, whose windows and tabs mustn't come back with a list or read that
    /// started before.
    private var quit: Set<pid_t> = []
    /// The same for windows closed from the panel.
    private var closed: Set<CGWindowID> = []
    /// What VoiceOver was last given to say. nil has it say the selected row even if that sounds the same.
    private var announced: String?
    private var isAnnouncingSoon = false

    // Must mirror SwitcherView's layout: each section below the search bar adds a 1pt separator.
    var height: CGFloat {
        var height = Layout.searchHeight
        if permissionNotice != nil {
            height += 1 + Layout.rowHeight
        }
        let rows = min(results.count, Layout.maxVisibleRows)
        if rows > 0 {
            height += 1 + CGFloat(rows) * Layout.rowHeight + Layout.listPadding * 2
            // Not the titles that start below the visible rows.
            height += CGFloat(sectionTitles.keys.filter { $0 < Layout.maxVisibleRows }.count) * Layout.sectionTitleHeight
        }
        return height
    }

    func prepareForShow(currentApp: pid_t?) {
        currentAppPID = currentApp
        isListed = false
        pendingPick = nil
        pendingMoves = 0
        appPaths = [:]
        permissionNotice = Accessibility.notice
        engine = nil
        query = ""
        tabs = [:]
        tabWindowRows = [:]
        closing = [:]
        items = []
        selectionMovedByUser = false
        quit = []
        closed = []
        announced = nil
        showCount += 1
    }

    func setTabs(_ browserTabs: [BrowserTab], of pid: pid_t) {
        guard !quit.contains(pid) else { return }
        keepingSelection {
            tabs[pid] = browserTabs
            matchTabWindows()
            placePins()
            refilter()
        }
    }

    /// Makes a change to what's listed (windows, tabs or apps arriving while the list is up) without moving the
    /// selection off the row the user picked, so Return or ⌘W acts on that row. Until the user types or moves, the
    /// selection is where they were before, which the change can bring. After that it stays on its row, except at the
    /// top of a search, which stays on the best match.
    private func keepingSelection(_ change: () -> Void) {
        let selected = results.indices.contains(selection) ? results[selection] : nil
        let position = selection
        change()
        guard selectionMovedByUser, let selected, query.isEmpty || position > 0 else { return }
        selection = row(of: selected) ?? min(position, max(results.count - 1, 0))
    }

    /// Where `row` is in `results` now. A window that's listed as its tabs now is there as its current tab.
    private func row(of row: Result) -> Int? {
        if let index = results.firstIndex(where: { $0.id == row.id }) { return index }
        if case .tab(let tab) = row.target, let index = results.firstIndex(where: {
            guard case .tab(let other) = $0.target else { return false }
            return other.pid == tab.pid && other.url == tab.url && other.title == tab.title
                && (tab.tabID != nil || other.isInSameWindow(as: tab))
        }) { return index }
        guard case .window(let item) = row.target, let window = windowOrder(of: item) else { return nil }
        return results.firstIndex {
            guard case .tab(let tab) = $0.target else { return false }
            return tab.pid == item.pid && tab.windowOrder == window && tab.isActive
        }
    }

    /// The browser window `item` is, as `BrowserTab.windowOrder`, if its tabs were read.
    private func windowOrder(of item: WindowItem) -> Int? {
        tabWindowRows[item.pid]?.first(where: { $0.value.id == item.id })?.key
    }

    /// The tabs of the browser window `item` is, if they were read.
    private func tabs(of item: WindowItem) -> [BrowserTab]? {
        windowOrder(of: item).map { window in (tabs[item.pid] ?? []).filter { $0.windowOrder == window } }
    }

    /// The tab you're on, if you're in a browser window whose tabs were read.
    var currentTab: (window: WindowItem, tab: BrowserTab)? {
        guard let current = items.first(where: \.isCurrent), let tab = tabs(of: current)?.first(where: \.isActive) else { return nil }
        return (current, tab)
    }

    /// Where you were before where you are now, if that's a tab: one you were on in the window you're in, or in the
    /// window you came from, the tab you left it on. One that's gone, or whose page has changed its title, doesn't count.
    private func previousTab() -> BrowserTab? {
        if let current = items.first(where: \.isCurrent), let currentTabs = tabs(of: current) {
            for visited in current.visitedTabs {
                if let tab = visited.find(in: currentTabs), !tab.isActive { return tab }
            }
        }
        // The tab you left the window you came from on. If its page has changed its title since, it isn't found, but
        // it's still that window's current tab, which is the window's own row.
        guard let previous = items.first(where: \.isPrevious), let visited = previous.visitedTabs.first else { return nil }
        return tabs(of: previous).flatMap { visited.find(in: $0) }
    }

    /// Pairs the browsers' window rows with the windows their tabs are in, by title, or by ID in Dia.
    private func matchTabWindows() {
        tabWindowRows = [:]
        for (pid, browserTabs) in tabs {
            var unmatched = Dictionary(browserTabs.map { ($0.windowOrder, $0) }, uniquingKeysWith: { first, _ in first })
            var rows: [Int: WindowItem] = [:]
            for item in items where item.pid == pid && item.element != nil {
                // The closest fit: "Inbox - Gmail - Google Chrome" is the "Inbox - Gmail" window, not the "Inbox" one.
                let fits = unmatched.compactMap { window, tab in BrowserTabs.windowFit(item, tab).map { (window, $0) } }
                guard let best = fits.max(by: { $0.1 != $1.1 ? $0.1 < $1.1 : $0.0 > $1.0 }) else { continue }
                rows[best.0] = item
                unmatched[best.0] = nil
            }
            // A page can change its title between the two reads. If that leaves one window on each side, it's the same one.
            // Not without the browser's name in its title, like Safari's Settings. shortcut: no Safari window has it, so one
            // that just changed its title is listed beside its tabs, until something else tells it from Settings.
            let left = items.filter { item in item.pid == pid && item.element != nil && !rows.values.contains { $0.id == item.id } }
            if let item = left.first, let (window, tab) = unmatched.first, left.count == 1, unmatched.count == 1,
               item.title.contains(" - " + item.appName.prefix { $0 != " " }), // "Brave Browser" is "Brave" there
               // Nor if two windows had the same title: one of them may have the other's tabs already.
               !rows.values.contains(where: { BrowserTabs.windowFit($0, tab) != nil }),
               !browserTabs.contains(where: { BrowserTabs.windowFit(item, $0) != nil }) { rows[window] = item }
            tabWindowRows[pid] = rows
        }
    }

    func act(on notice: Permission.Notice) {
        onCancel()
        onPermissionNotice(notice)
    }

    func move(_ delta: Int) {
        guard isListed || engine != nil else {
            pendingPick = nil
            pendingMoves += delta
            return
        }
        guard !results.isEmpty else { return }
        selectionMovedByUser = true
        pendingPick = nil
        announced = nil // two windows can have the same title
        selection = (selection + delta % results.count + results.count) % results.count
    }

    func confirm() {
        guard results.indices.contains(selection) else { return }
        switch results[selection].target {
        case .window(let item): onConfirm(item)
        case .tab(let tab): onSwitchToTab(tab, window(of: tab))
        case .app(let app): onOpen(app)
        case .page(let url, _, let browser): onOpenPage(url, browser)
        }
    }

    /// Where what's typed next is looked for, instead of in the list. Set with nothing typed yet, as in ⌘Space and then Y with
    /// ⌘ still down.
    @Published private(set) var engine: Web.Engine?
    /// What VoiceOver calls the field.
    var prompt: String { engine?.action ?? SearchField.prompt }

    /// ⌘G, ⌘Y and ⌘C: looks for what's typed there, or if that's still to come, for that. Also before the list has loaded.
    func search(_ engine: Web.Engine) {
        pendingPick = nil
        guard query.allSatisfy(\.isWhitespace) else { return open(engine) }
        setEngine(engine)
        if NSWorkspace.shared.isVoiceOverEnabled { onAnnounce(prompt) }
    }

    private func open(_ engine: Web.Engine) {
        onOpenPage(engine.page(for: text.trimmingCharacters(in: .whitespaces)), nil)
    }

    /// What's in the field: what was typed, or the suggestion that's selected, to go on from. The list stays the one for what
    /// was typed until that's edited.
    var text: String {
        get { engine != nil && selection > 0 && results.indices.contains(selection) ? results[selection].title : query }
        set {
            if engine != nil { selection = 0 } // it can be edited back to what was typed
            query = newValue
        }
    }

    private func setEngine(_ engine: Web.Engine?) {
        self.engine = engine
        refilter()
    }

    /// What Google or YouTube suggests for what's typed, which goes to Google for that. So it's only called once one of the two
    /// was chosen. Without the app, as in tests, nothing is sent.
    var onSuggest: (Web.Engine, String) async -> [String] = { _, _ in [] }
    /// The latest ones. They stay while the next ones are on their way, so the panel doesn't shrink with every letter.
    private var suggestions: [String] = []
    private var fetchingSuggestions: Task<Void, Never>?

    private func fetchSuggestions() {
        fetchingSuggestions?.cancel()
        let text = query.trimmingCharacters(in: .whitespaces)
        guard let engine, engine != .chatGPT, !text.isEmpty else { return suggestions = [] }
        fetchingSuggestions = Task { [weak self] in
            // Not for every letter when typing quickly.
            try? await Task.sleep(for: .milliseconds(100))
            guard !Task.isCancelled, let found = await self?.onSuggest(engine, text) else { return }
            // They don't change under a selected one, or Return could search for another.
            guard let self, !Task.isCancelled, self.selection == 0 else { return }
            self.suggestions = found
            self.refilter()
        }
    }

    /// What's typed, which is what Return searches for, and then the suggestions. Nothing until there are any.
    private func suggestionRows(on engine: Web.Engine) -> [Result] {
        let text = query.trimmingCharacters(in: .whitespaces)
        var listed: Set = [text.lowercased()]
        let others = suggestions.filter { listed.insert($0.lowercased()).inserted }.prefix(Layout.maxVisibleRows - 1)
        guard !others.isEmpty else { return [] }
        return ([(text, engine.action)] + others.map { ($0, $0) }).map { text, name in
            var row = Result(page: engine.page(for: text), name: name, title: text, icon: nil)
            row.isSuggestion = true
            return row
        }
    }

    func window(of tab: BrowserTab) -> WindowItem? {
        tabWindowRows[tab.pid]?[tab.windowOrder]
    }

    /// Whether tabs stand in for the row: a browser window's that they're in, or an app's once there are any. Others,
    /// like Safari's Settings window, stay.
    private func isListedAsTabs(_ item: WindowItem) -> Bool {
        tabWindowIDs.contains(item.id) || item.element == nil && tabs[item.pid]?.isEmpty == false
    }

    // MARK: Pins

    /// What's pinned, in the order of its rows, which are the list's first and so have the numbers from ⌘1 up.
    var pins: [Pin] = [] {
        didSet { if pins != oldValue { onPinsChange(pins) } }
    }
    var onPinsChange: ([Pin]) -> Void = { _ in }
    /// Where a running app's bundle is, as `InstalledApp.path` has it.
    var appPath: (pid_t) -> String? = {
        NSRunningApplication(processIdentifier: $0)?.bundleURL?.resolvingSymlinksInPath().path
    }
    /// The row each pin has now, in the same order.
    private var pinnedRows: [Result] = []
    /// The pins whose rows are the window or tab that was pinned, rather than what stands in for it.
    private var foundPins: Set<UUID> = []
    private var appPaths: [pid_t: String] = [:]
    /// Browsers whose tabs are still being read. A tab pinned in one can't be found yet.
    var unreadBrowsers: Set<pid_t> = [] {
        didSet {
            // The web's rows wait for every tab.
            if unreadBrowsers.isEmpty, !oldValue.isEmpty, !query.isEmpty { keepingSelection { refilter() } }
            pickIfReady()
        }
    }
    /// The number pressed with ⌘ before its row was there. The panel opens with ⌘ down already, so that's easily done.
    /// Return is 0: the selected row, which waits for the windows too.
    private var pendingPick: Int?
    /// How far the selection was moved before there was a list.
    private var pendingMoves = 0
    /// Changes when a row is pinned or unpinned.
    @Published private(set) var pinChanges = 0

    /// ⌘P: pins the selected row to the top of the list, below the ones pinned before, or unpins it.
    func togglePin() {
        guard results.indices.contains(selection), isListed else {
            NSSound.beep()
            return
        }
        let row = results[selection]
        let position = selection
        let isPinned = pinnedRows.firstIndex { $0.id == row.id }
        if let isPinned {
            pins.remove(at: isPinned)
        } else if pins.count < Pin.limit, let pin = pin(for: row) {
            pins.append(pin)
        } else {
            NSSound.beep()
            return
        }
        selectionMovedByUser = true
        pendingPick = nil
        pinChanges += 1
        placePins()
        refilter()
        // The selection goes along with the row. Not when it's unpinned from the top, though: the next pin has its place
        // then, so pressing ⌘P again unpins that one.
        let place = isPinned != nil && query.isEmpty ? position : self.row(of: row)
        selection = min(place ?? position, max(results.count - 1, 0))
    }

    /// ⌘1 to ⌘9, or 0 for Return: goes to the row with that number, or the selected one, once it's there.
    func pick(_ number: Int) {
        pendingPick = number
        pickIfReady(isLate: false)
    }

    /// `isLate` if the key was pressed earlier.
    private func pickIfReady(isLate: Bool = true) {
        guard let number = pendingPick, isListed || engine != nil else { return }
        let index = number == 0 ? selection : number - 1
        // What was typed can still be in a tab, or an address.
        if number == 0, results.isEmpty, !unreadBrowsers.isEmpty { return }
        // Before there was a row to see, Return is for where you were before, which can be another tab of the window you're in.
        if number == 0, isLate, !selectionMovedByUser,
           items.contains(where: { $0.isCurrent && $0.visitedTabs.count > 1 && unreadBrowsers.contains($0.pid) }) { return }
        // Until its browser's tabs are read, a pinned tab's row is one of the browser's windows.
        if number > 0, query.isEmpty, pins.indices.contains(index), pins[index].url != nil, !foundPins.contains(pins[index].id),
           unreadBrowsers.contains(where: { path(of: $0) == pins[index].app }) { return }
        pendingPick = nil
        guard results.indices.contains(index) else {
            if number > 0 { NSSound.beep() }
            return
        }
        selection = index
        confirm()
    }

    private func path(of pid: pid_t) -> String? {
        if let path = appPaths[pid] { return path }
        appPaths[pid] = appPath(pid)
        return appPaths[pid]
    }

    private func pin(for row: Result) -> Pin? {
        switch row.target {
        case .window(let item):
            guard let path = path(of: item.pid) else { return nil }
            // An app's own row has no window.
            guard item.windowID != 0 else { return Pin(app: path, appName: item.appName) }
            return Pin(app: path, appName: item.appName, pid: item.pid, windowID: item.windowID, windowTitle: item.title)
        case .tab(let tab):
            return path(of: tab.pid).map { Pin(app: $0, appName: tab.browserName, pid: tab.pid, tabID: tab.tabID, url: tab.url) }
        case .app(let app):
            return Pin(app: app.path, appName: app.name)
        case .page:
            return nil
        }
    }

    /// Finds each pin's row: its window or tab, or else what comes closest, down to opening its app. Every pin has one,
    /// or the ones after it would change numbers. That goes for an app that isn't there too: it may just be updating.
    private func placePins() {
        pinnedRows = []
        foundPins = []
        guard !pins.isEmpty, isListed else { return }

        var pins = pins
        let running = Dictionary(grouping: Set(items.map(\.pid)).union(tabs.keys)) { path(of: $0) ?? "" }
        var rows = [Result?](repeating: nil, count: pins.count)
        var taken: Set<String> = []
        /// Gives the pins without a row yet the one `find` has for them, if no other pin has that already.
        func place(_ find: (inout Pin, _ windows: [WindowItem], _ tabs: [BrowserTab]) -> Result?) {
            for index in pins.indices where rows[index] == nil {
                let pids = running[pins[index].app] ?? []
                let row = find(&pins[index], items.filter { pids.contains($0.pid) }, pids.flatMap { tabs[$0] ?? [] })
                guard let row, taken.insert(row.id).inserted else { continue }
                rows[index] = row
            }
        }
        func isFree(_ row: Result) -> Bool { !taken.contains(row.id) }
        /// Notes what `pin` is now, which is what finds it next time.
        func found(_ pin: inout Pin, _ item: WindowItem) -> Result? {
            guard let row = row(for: item), isFree(row) else { return nil }
            (pin.pid, pin.windowID, pin.windowTitle) = (item.pid, item.windowID, item.title)
            foundPins.insert(pin.id)
            return row
        }
        func found(_ pin: inout Pin, _ tab: BrowserTab) -> Result? {
            guard isFree(row(for: tab)) else { return nil }
            (pin.pid, pin.tabID, pin.url) = (tab.pid, tab.tabID, tab.url)
            foundPins.insert(pin.id)
            return row(for: tab)
        }

        // The same window or tab, by ID, wherever it is and whatever it shows now.
        place { pin, windows, tabs in
            if pin.url != nil {
                guard let id = pin.tabID, let tab = tabs.first(where: { $0.pid == pin.pid && $0.tabID == id }) else { return nil }
                return found(&pin, tab)
            }
            guard let id = pin.windowID, let item = windows.first(where: { $0.pid == pin.pid && $0.windowID == id }) else { return nil }
            return found(&pin, item)
        }
        // What it was before its app restarted.
        place { pin, windows, tabs in
            if let url = pin.url {
                return tabs.first { $0.url == url && isFree(row(for: $0)) }.flatMap { found(&pin, $0) }
            }
            guard let title = pin.windowTitle, !title.isEmpty else { return nil }
            return windows.first { $0.windowID != 0 && $0.title == title && row(for: $0).map(isFree) == true }.flatMap { found(&pin, $0) }
        }
        // A tab on the same site, which may be the one, on another page.
        place { pin, _, tabs in
            guard let domain = pin.url.map(BrowserTab.domain(of:)), !domain.isEmpty else { return nil }
            return tabs.filter { $0.domain == domain && isFree(row(for: $0)) }
                .max { pin.sharedAddress(with: $0.url) < pin.sharedAddress(with: $1.url) }.map(row(for:))
        }
        // The app: the window of it you'd come to, or if other pins have all of those, what clicking it in the Dock does.
        place { _, windows, tabs in
            (windows.compactMap(row(for:)) + tabs.filter(\.isActive).map(row(for:))).first(where: isFree)
        }
        for index in pins.indices where rows[index] == nil {
            let pin = pins[index]
            let app = InstalledApp(url: URL(fileURLWithPath: pin.app), path: pin.app, name: pin.appName, searchText: [])
            let isFirst = taken.insert(app.path).inserted
            rows[index] = Result(app, id: isFirst ? nil : "\(app.path) \(pin.id)")
        }
        pinnedRows = rows.compactMap { row in
            var row = row
            row?.isPinned = true
            return row
        }
        self.pins = pins
    }

    /// The row a window has: its own, or if it's listed as its tabs, its current one's.
    private func row(for item: WindowItem) -> Result? {
        guard isListedAsTabs(item) else { return Result(item) }
        return tabs(of: item)?.first(where: \.isActive).map(row(for:))
    }

    private func row(for tab: BrowserTab) -> Result {
        Result(tab, badge: badge(ofWindow: tab.windowOrder, of: tab.pid))
    }

    /// The badge of a browser window's tabs: the window's own, or if it has no row here, "Hidden" if its browser is.
    private func badge(ofWindow window: Int, of pid: pid_t) -> String? {
        if let item = tabWindowRows[pid]?[window] { return item.badge }
        return isHidden(pid) ? "Hidden" : nil
    }

    // MARK: Closing and quitting

    /// ⌘W: closes the selected window or tab, or takes a page visited before out of the suggestions. An app's row has no
    /// window to close.
    func closeSelected() {
        guard results.indices.contains(selection) else {
            NSSound.beep()
            return
        }
        selectionMovedByUser = true
        pendingPick = nil
        let result = results[selection]
        if case .page(let url, _, _) = result.target, pages.contains(where: { $0.url == url }) {
            onRemovePage(url)
            removingRows(where: { $0.id == result.id }) { pages.removeAll { $0.url == url } }
            return
        }
        guard closing[result.id] == nil else { return }
        let pin = pinnedRows.firstIndex { $0.id == result.id }.map { pins[$0].id }
        closing.updateValue(pin, forKey: result.id)
        switch result.target {
        // Until its tabs are read, a browser window's row stands for the tab it shows, and closing it would take them all.
        // shortcut: after 2 seconds of reading it's closed all the same, ask `BrowserTabs` if that turns out to happen.
        case .window(let item) where item.element != nil && !unreadBrowsers.contains(item.pid):
            onCloseWindow(item)
        case .tab(let tab):
            onCloseTab(tab)
        default:
            closeEnded(result.id)
            NSSound.beep()
        }
    }

    /// ⌘Q: quits the app the selected row belongs to.
    func quitSelected() {
        guard results.indices.contains(selection), let pid = results[selection].pid else {
            NSSound.beep()
            return
        }
        selectionMovedByUser = true
        pendingPick = nil
        onQuit(pid)
    }

    /// A close that didn't close anything is over.
    func closeEnded(_ id: String) {
        closing[id] = nil
    }

    /// ⌘W closed the window or tab with this row, so it's unpinned too. Otherwise another window of its app would take its
    /// place, for the next ⌘W to close. The row itself goes with `windowClosed` or `tabClosed`, or a later tab's.
    func unpinClosed(_ id: String) {
        guard let pin = closing[id] ?? nil, let index = pins.firstIndex(where: { $0.id == pin }) else { return }
        pins.remove(at: index)
        if pinnedRows.indices.contains(index) { pinnedRows.remove(at: index) }
    }

    func windowClosed(_ item: WindowItem) {
        closing[item.id] = nil
        if item.windowID != 0 { closed.insert(item.windowID) }
        removingRows(where: { $0.id == item.id }) {
            items.removeAll { $0.id == item.id }
        }
    }

    /// Puts in the browser's tabs and the windows as they are after closing `tab`, which can take its window with it
    /// or change that window's title. Or after trying to: the page can ask first, and the tab stay open.
    func tabClosed(_ tab: BrowserTab, leaving browserTabs: [BrowserTab], windows: [WindowItem]) {
        closing[tab.id] = nil
        // Without a tab ID, one that looks the same can have its row's ID now.
        func alike(_ tabs: [BrowserTab]?) -> Int { (tabs ?? []).filter { $0.isInSameWindow(as: tab) && $0.url == tab.url && $0.title == tab.title }.count }
        let stays = browserTabs.contains { $0.id == tab.id } && (tab.tabID != nil || alike(browserTabs) >= alike(tabs[tab.pid]))
        removingRows(where: { $0.id == tab.id && !stays }) {
            tabs[tab.pid] = quit.contains(tab.pid) ? nil : browserTabs
            items = windows
        }
    }

    func appQuit(_ pid: pid_t) {
        quit.insert(pid)
        guard tabs[pid] != nil || items.contains(where: { $0.pid == pid }) else { return }
        // A pinned row stays, to open the app again.
        removingRows(where: { $0.pid == pid && !($0.isPinned && query.isEmpty) }) {
            tabs[pid] = nil
            items.removeAll { $0.pid == pid }
        }
    }

    /// Makes a change that takes rows out without moving the selection: it stays on its row, or if that one went, goes to
    /// the next one.
    private func removingRows(where isRemoved: (Result) -> Bool, by change: () -> Void) {
        let before = results
        let selected = selection
        change()
        guard before.indices.contains(selected) else { return }
        let row = before[selected]
        // The row that takes a closed one's place can look just like it, as with two new tabs.
        if isRemoved(row) { announced = nil }
        if !isRemoved(row), let index = self.row(of: row) {
            selection = index
        } else if row.isPinned, query.isEmpty, !isRemoved(row) {
            selection = selected
        } else {
            let place = selected - before[..<selected].filter(isRemoved).count
            // Usually that's the one in the same place. But the sections can change, as when the page of a closed tab is listed
            // now. One of the same kind that wasn't listed before has moved up because there's room.
            func isPage(_ row: Result) -> Bool { if case .page = row.target { true } else { false } }
            let hasMovedUp = results.indices.contains(place) && isPage(results[place]) == isPage(row)
                && !before.contains { $0.id == results[place].id }
            let next = hasMovedUp ? nil : before[selected...].filter { !isRemoved($0) }.compactMap(self.row(of:)).first
            selection = next ?? max(0, min(place, results.count - 1))
        }
    }

    // MARK: Minimizing and hiding

    /// ⌘M: minimizes the selected window, or the one the selected tab is in. An app's row has no window to minimize, and
    /// a tab's window can be one Accessibility couldn't reach.
    func minimizeSelected() {
        let window: WindowItem? = switch results.indices.contains(selection) ? results[selection].target : nil {
        case .window(let item): item
        case .tab(let tab): self.window(of: tab)
        case .app, .page, nil: nil
        }
        guard let window, window.element != nil, !window.isMinimized else {
            NSSound.beep()
            return
        }
        selectionMovedByUser = true
        pendingPick = nil
        onMinimize(window)
    }

    /// ⌘H: hides the app the selected row belongs to.
    func hideSelected() {
        guard results.indices.contains(selection), let pid = results[selection].pid, !isHidden(pid) else {
            NSSound.beep()
            return
        }
        selectionMovedByUser = true
        pendingPick = nil
        onHide(pid)
    }

    private func isHidden(_ pid: pid_t) -> Bool {
        items.contains { $0.pid == pid && $0.isAppHidden }
    }

    // Both leave the rows where they are, with their new badge. The next time the panel opens they're further down, with
    // the others that were put away.

    func windowMinimized(_ item: WindowItem) {
        guard let index = items.firstIndex(where: { $0.id == item.id }) else { return }
        items[index].isMinimized = true
    }

    func appHidden(_ pid: pid_t) {
        guard items.contains(where: { $0.pid == pid }), !isHidden(pid) else { return }
        items = items.map { item in
            var item = item
            if item.pid == pid { item.isAppHidden = true }
            return item
        }
    }

    // MARK: VoiceOver

    /// Has VoiceOver say which row is selected, if that changed. Focus stays in the search field,
    /// so it wouldn't by itself. One change can set `results` and `selection` several times, so this waits until it's
    /// over.
    private func announceSoon() {
        guard !isAnnouncingSoon, NSWorkspace.shared.isVoiceOverEnabled else { return }
        isAnnouncingSoon = true
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.isAnnouncingSoon = false
            let text = self.results.indices.contains(self.selection) ? self.results[self.selection].spokenLabel : nil
            if let text, text != self.announced { self.onAnnounce(text) }
            self.announced = text
        }
    }

    /// Keyboard commands from the search field. Returns true when handled.
    func handle(_ command: Selector) -> Bool {
        switch command {
        case #selector(NSResponder.moveDown(_:)), #selector(NSResponder.moveUp(_:)):
            // macOS has ⌃N and ⌃P do what the arrow keys do. ⌘J and ⌘K are for that here.
            if NSApp.currentEvent?.type == .keyDown, NSApp.currentEvent?.modifierFlags.contains(.control) == true { return true }
            move(command == #selector(NSResponder.moveDown(_:)) ? 1 : -1)
        case #selector(NSResponder.insertTab(_:)):
            move(1)
        case #selector(NSResponder.insertBacktab(_:)):
            move(-1)
        case #selector(NSResponder.insertNewline(_:)):
            if let engine, results.isEmpty { open(engine) } else { pick(0) }
        case #selector(NSResponder.cancelOperation(_:)):
            // Like Spotlight: first Esc clears the query, second one closes. Or goes back to the list, if it isn't there.
            if !query.isEmpty { query = "" } else if engine != nil { setEngine(nil) } else { onCancel() }
        case #selector(NSResponder.deleteBackward(_:)) where engine != nil && query.isEmpty:
            // Holding it down to clear what's typed doesn't go on to the list.
            if NSApp.currentEvent.map({ $0.type == .keyDown && $0.isARepeat }) != true { setEngine(nil) }
        default:
            return false
        }
        return true
    }

    private func refilter() {
        if let engine {
            (results, sectionTitles, selection) = (suggestionRows(on: engine), [:], 0)
            return onHeightChange(height)
        }
        let terms = Fuzzy.terms(query)
        let pinnedIDs = Set(pinnedRows.map(\.id))

        if terms.isEmpty {
            sectionTitles = [:]
            // Each browser window as its tabs, the current one (the window's own row) first, then the one you were on
            // before it if that was in this window too. Windows of a browser that have no row here, like ones on
            // another Space, go after its last row.
            let previousTab = previousTab()
            var previousTabRow: Int?
            var rows: [Result] = []
            var itemRows: [Int] = [] // where each item's rows start
            var listedWindows: [pid_t: Set<Int>] = [:]
            func list(window: Int, of pid: pid_t) {
                let windowTabs = (tabs[pid] ?? []).filter { $0.windowOrder == window }
                let badge = badge(ofWindow: window, of: pid)
                let visited = windowTabs.filter { !$0.isActive && $0.id == previousTab?.id }
                let others = windowTabs.filter { !$0.isActive && $0.id != previousTab?.id }
                for tab in windowTabs.filter(\.isActive) + visited + others {
                    if tab.id == previousTab?.id { previousTabRow = rows.count }
                    rows.append(Result(tab, badge: badge))
                }
                listedWindows[pid, default: []].insert(window)
            }
            for (index, item) in items.enumerated() {
                itemRows.append(rows.count)
                if !isListedAsTabs(item) {
                    rows.append(Result(item))
                } else if let window = windowOrder(of: item) {
                    list(window: window, of: item.pid)
                }
                guard let browserTabs = tabs[item.pid], !items[(index + 1)...].contains(where: { $0.pid == item.pid }) else { continue }
                for window in Set(browserTabs.map(\.windowOrder)).sorted() where listedWindows[item.pid]?.contains(window) != true {
                    list(window: window, of: item.pid)
                }
            }
            // Pinned rows go first instead of where they'd be.
            results = pinnedRows + rows.filter { !pinnedIDs.contains($0.id) }
            // Where you were before this: a tab, or the window you were in before this one. Not knowing that yet (just
            // after launch), if the top window is the one you're already in, default to the one below it. It isn't
            // when, say, the desktop has focus or a floating window from another app sits on top.
            let previous = items.firstIndex(where: \.isPrevious) ?? (items.count > 1 && items[0].pid == currentAppPID ? 1 : 0)
            let place = previousTabRow
                ?? (itemRows.indices.contains(previous) ? min(itemRows[previous], max(rows.count - 1, 0)) : 0)
            selection = rows.indices.contains(place) ? results.firstIndex { $0.id == rows[place].id } ?? 0 : 0
        } else {
            // Equal scores keep windows in stacking order. A browser's tabs go where its front window is,
            // the ones their windows show first. Pinned rows come after others that match as well: they have a number,
            // so what's searched for is more likely something else.
            var found: [(score: Int, order: [Int], result: Result, isOtherTab: Bool)] = []
            for (index, item) in items.enumerated() {
                if isListedAsTabs(item) { continue }
                let title = Array(item.displayTitle)
                // Without a title of its own it's listed by its app's name, which mustn't match twice ("notesnotes").
                guard let match = Self.match(terms, title: title, app: item.title.isEmpty ? [] : Array(item.appName)) else { continue }
                var result = Result(item)
                result.titleHits = match.hits.filter { $0 < title.count }
                if item.element != nil { // an app row's title is the app name already
                    result.subtitleHits = Set(match.hits.filter { $0 > title.count }.map { $0 - title.count - 1 })
                }
                result.isPinned = pinnedIDs.contains(result.id)
                found.append((match.score, [index], result, false))
            }
            // A whole address, as pasted, has more in it than tabs are searched by.
            let typed = Web.address(query.trimmingCharacters(in: .whitespaces))?.absoluteString
            func isTyped(_ tab: BrowserTab) -> Bool {
                guard let typed, let url = Web.url(tab.url)?.absoluteString else { return false }
                return url == typed || url == typed + "/" && !typed.contains { "?#".contains($0) }
            }
            for (pid, browserTabs) in tabs {
                let place = items.firstIndex { $0.pid == pid } ?? items.count
                for tab in browserTabs {
                    guard let match = Self.match(terms, in: tab) ?? (isTyped(tab) ? (0, [], []) : nil) else { continue }
                    var result = row(for: tab)
                    result.titleHits = match.titleHits
                    result.subtitleHits = match.subtitleHits
                    result.isPinned = pinnedIDs.contains(result.id)
                    let order = [place, Int(pid), tab.isActive ? 0 : 1, tab.windowOrder, tab.index]
                    found.append((match.score, order, result, !tab.isActive))
                }
            }
            found.sort {
                if $0.score != $1.score { return $0.score > $1.score }
                if $0.result.isPinned != $1.result.isPinned { return $1.result.isPinned }
                return $0.order.lexicographicallyPrecedes($1.order)
            }
            var listed: [Result] = []
            var otherTabs = 0
            for entry in found {
                if entry.isOtherTab, !entry.result.isPinned {
                    otherTabs += 1
                    if otherTabs > Self.maxOtherTabs { continue }
                }
                listed.append(entry.result)
            }

            var matchedApps: [(score: Int, index: Int, app: InstalledApp, hits: Set<Int>)] = []
            for (index, app) in apps.enumerated() {
                guard let match = Self.match(terms, in: app.searchText) else { continue }
                matchedApps.append((match.score, index, app, match.hits))
            }
            matchedApps.sort {
                if $0.score != $1.score { return $0.score > $1.score }
                let isPinned = (pinnedIDs.contains($0.app.path), pinnedIDs.contains($1.app.path))
                if isPinned.0 != isPinned.1 { return isPinned.1 }
                // "Notes" before "Notes Helper"; `apps` is in alphabetical order after that.
                if $0.app.name.count != $1.app.name.count { return $0.app.name.count < $1.app.name.count }
                return $0.index < $1.index
            }
            let appResults = matchedApps.prefix(Self.maxApps).map { entry in
                var result = Result(entry.app)
                result.titleHits = entry.hits.filter { $0 < entry.app.name.count }
                result.isPinned = pinnedIDs.contains(entry.app.path)
                return result
            }

            // Only once every window and tab is there, so typing quickly and pressing Return doesn't open a page again.
            var web: (sites: [Result], exact: [Result], others: [Result]) = ([], [], [])
            if isListed, unreadBrowsers.isEmpty {
                // A page that would look just like a tab is open too, maybe at another place in it.
                let open = Set(tabs.values.joined().flatMap { [$0.url, "\($0.address)\n\($0.title)"] })
                web = Web.rows(for: query, in: pages.filter { !open.contains($0.url.absoluteString) && !open.contains("\($0.address)\n\($0.title)") },
                               visited: pages, limit: Self.maxPages)
            }
            func startsWords(of text: Fuzzy.Text) -> Bool {
                terms.allSatisfy { Fuzzy.substringMatch($0, in: text, allowedStart: text.startsWord) != nil }
            }
            // An app or a page that has what was typed comes before what was only found by a typo or by scattered letters:
            // "calc" is Calculator, not Calendar, and "mpi" isn't Spotify Premium.
            let isApp = matchedApps.contains { startsWords(of: Fuzzy.Text($0.app.searchText)) }, isExact = isApp || !(web.sites + web.exact).isEmpty
            func hasTypo(_ score: Int) -> Bool { score < Fuzzy.typoScoreBase / 2 }
            let typos = isExact || matchedApps.first.map { hasTypo($0.score) } == false
                ? Set(found.filter { hasTypo($0.score) }.map(\.result.id) + matchedApps.filter { hasTypo($0.score) }.map(\.app.path)) : []
            /// Whether `term` is only there as letters picked from `text`. One or two are found in about anything, so those don't
            /// count. Nor do the starts of words in a row, as in "vsc", but four or more are likelier the app they start.
            func isScattered(_ term: [Character], in text: Fuzzy.Text, tab: BrowserTab?) -> Bool {
                let text = tab?.nameText ?? text // without the domain: "com" isn't every ".com"
                func isInAddress(_ tab: BrowserTab) -> Bool {
                    let isAllowed = { (start: Int) in tab.topLevelDomain?.contains(start) != true }
                    return Fuzzy.substringMatch(term, in: tab.addressText, allowedStart: isAllowed) != nil
                        || Fuzzy.partsMatch(term, in: tab.addressText) { isAllowed($0) && tab.addressText.startsWord($0) } != nil
                }
                guard term.count > 2, Fuzzy.substringMatch(term, in: text) == nil, tab.map(isInAddress) != true else { return false }
                guard !isApp || term.count < 4, let hits = Fuzzy.match(term, in: text)?.positions else { return true }
                let isWordLeftOut = (hits[0] ... hits.last!).contains {
                    !hits.contains($0) && text.normalized[$0 - 1] == " " && (text.normalized[$0].isLetter || text.normalized[$0].isNumber)
                }
                return isWordLeftOut || !hits.allSatisfy { hits.contains($0 - 1) || text.startsWord($0) }
            }
            // What has every term at the start of a word comes before the sites that start with one, and what only has the
            // letters somewhere comes after them.
            let matches = listed + appResults
            var clear: Set<String> = [], loose = typos
            for row in matches where !typos.contains(row.id) {
                guard isExact else { clear.insert(row.id); continue }
                var text = Fuzzy.Text(Array("\(row.title) \(row.subtitle)"))
                var openTab: BrowserTab? // its address can start with what was typed, as a site's does
                switch row.target {
                case .app(let app): text = Fuzzy.Text(app.searchText)
                case .tab(let tab) where isTyped(tab): clear.insert(row.id); continue
                case .tab(let tab): openTab = tab
                default: break
                }
                if terms.contains(where: { isScattered($0, in: text, tab: openTab) }) {
                    loose.insert(row.id)
                } else if web.sites.isEmpty || terms.allSatisfy({ term in
                    Fuzzy.substringMatch(term, in: text, allowedStart: text.startsWord) != nil
                        || openTab.flatMap { Fuzzy.substringMatch(term, in: $0.addressText) { $0 == 0 } } != nil
                }) {
                    clear.insert(row.id)
                }
            }
            let unclear = (matches.filter { !typos.contains($0.id) } + matches.filter { typos.contains($0.id) }).filter { !clear.contains($0.id) }
            // What has it inside a word stays right below the sites.
            let close = unclear.filter { !loose.contains($0.id) }
            var rows = listed.filter { clear.contains($0.id) }
            sectionTitles = [:]
            for (title, section) in [("Applications", appResults.filter { clear.contains($0.id) }),
                                     ("Web", web.sites + (close.isEmpty ? web.exact : []) + (unclear.isEmpty ? web.others : [])),
                                     ("Other Matches", unclear.isEmpty ? [] : close + (close.isEmpty ? [] : web.exact) + unclear.filter { loose.contains($0.id) } + web.others)] where !section.isEmpty {
                sectionTitles[rows.count] = title
                rows += section
            }
            results = rows
            selection = 0
        }
        onHeightChange(height)
    }

    /// Every term has to match somewhere in `text`, or failing that a word in it with a typo or two. Adds up their
    /// scores and collects the matched positions.
    private static func match(_ terms: [[Character]], in text: [Character]) -> (score: Int, hits: Set<Int>)? {
        let text = Fuzzy.Text(text)
        var score = 0
        var hits = Set<Int>()
        for term in terms {
            guard let match = Fuzzy.match(term, in: text) ?? Fuzzy.typoMatch(term, in: text) else { return nil }
            score += match.score
            hits.formUnion(match.positions)
        }
        return (score, hits)
    }

    /// Every term has to match a window's title followed by its app name ("switchlight cursor"), or, if it doesn't, its
    /// app name followed by its title ("cursorswitchlight", "crswitch"). Positions are in the title, a space, then the app
    /// name, so a term that matches both ways scores and highlights as it would with the title first. Failing both, a
    /// word with a typo or two counts, ranked below everything without one.
    private static func match(_ terms: [[Character]], title: [Character], app: [Character]) -> (score: Int, hits: Set<Int>)? {
        let titleFirst = Fuzzy.Text(title + [" "] + app)
        var appFirstText: Fuzzy.Text?
        /// `term` read as the app's name and then the title's, in `titleFirst`'s positions.
        func appFirst(_ term: [Character], splitting: Bool = false) -> Fuzzy.Match? {
            guard term.count >= minimumAppFirstTerm else { return nil }
            let text = appFirstText ?? Fuzzy.Text(app + [" "] + title)
            appFirstText = text
            guard let match = appThenTitle(term, in: text, before: app.count, splitting: splitting) else { return nil }
            return Fuzzy.Match(score: match.score,
                               positions: match.positions.map { $0 < app.count ? title.count + 1 + $0 : $0 - app.count - 1 })
        }
        var score = 0
        var hits = Set<Int>()
        for term in terms {
            let match = Fuzzy.match(term, in: titleFirst) ?? appFirst(term, splitting: true) ?? Fuzzy.typoMatch(term, in: titleFirst)
                ?? leavingOutOne(term, appName: app) { appFirst($0) }
            guard let match else { return nil }
            score += match.score
            hits.formUnion(match.positions)
        }
        return (score, hits)
    }

    /// For a term that matches nothing even with a typo in one of its words: the best `appFirst` reading of it with one
    /// letter left out, never the first, for an extra or wrong letter in an app's name run into a title, as in "cfrwebshop"
    /// for "crwebshop" (a webshop window in Cursor). Only for terms of five or more letters whose first letter starts a word
    /// of `appName`. Ranked below a typo in a single word, however well it scores: the letters after the app's name can be
    /// scattered through the title, so "cusror" would otherwise list "Sprint board" in Chrome before Cursor.
    private static func leavingOutOne(_ term: [Character], appName: [Character],
                                      _ appFirst: ([Character]) -> Fuzzy.Match?) -> Fuzzy.Match? {
        guard term.count > Fuzzy.minimumTypoTerm, term.count <= Fuzzy.maximumTypoTerm else { return nil }
        let first = Fuzzy.normalized(term[0])
        guard appName.indices.contains(where: { index in
            Fuzzy.normalized(appName[index]) == first && (index == 0 || !appName[index - 1].isLetter)
        }) else { return nil }
        var best: Fuzzy.Match?
        for index in 1 ..< term.count {
            var shorter = term
            shorter.remove(at: index)
            if let match = appFirst(shorter), match.score > best?.score ?? Int.min { best = match }
        }
        return best.map { Fuzzy.Match(score: 2 * Fuzzy.typoScoreBase + $0.score, positions: $0.positions) }
    }

    /// `term` read as an app's name and then a title, in `text` that's the name, `length` characters long, a space and
    /// the title. The best match overall can start in the middle of a word of the title when another one doesn't
    /// ("crwe" in "myweproject webpack"). With `splitting`, the term is then split between the two at every place, as
    /// long as its part in the title is unbroken: scattered letters there would find about anything.
    private static func appThenTitle(_ term: [Character], in text: Fuzzy.Text, before length: Int, splitting: Bool) -> Fuzzy.Match? {
        guard let match = Fuzzy.match(term, in: text) else { return nil }
        if readsAppThenTitle(match, of: text, before: length) { return match }
        guard splitting, term.count <= Fuzzy.maximumTypoTerm else { return nil }
        let name = text.part(0 ..< length)
        var best: Fuzzy.Match?
        for split in 1 ..< term.count {
            // If this much of the term isn't in the name, no more of it is.
            guard let inName = Fuzzy.match(Array(term[..<split]), in: name, startingAWord: true) else { break }
            guard let inTitle = Fuzzy.substringMatch(Array(term[split...]), in: text, allowedStart: {
                $0 > length && text.bonus[$0] > 0
            }) else { continue }
            let score = inName.score + inTitle.score - Fuzzy.gapPenalty(from: inName.positions.last!, to: inTitle.positions[0])
            if score > best?.score ?? Int.min {
                best = Fuzzy.Match(score: score, positions: inName.positions + inTitle.positions)
            }
        }
        return best
    }

    /// Whether `match`, in `text` that's an app name of `length` characters, a space and a title, reads as the app's
    /// name and then the title's: it starts at the start of a word in the app name ("cr" for Cursor), and its part in the
    /// title at the start of a word there ("web" for webshop), not with letters picked from the middle of words.
    private static func readsAppThenTitle(_ match: Fuzzy.Match, of text: Fuzzy.Text, before length: Int) -> Bool {
        guard let first = match.positions.first, first < length, text.bonus[first] > 0 else { return false }
        return match.positions.first { $0 > length }.map { text.bonus[$0] > 0 } ?? true
    }

    /// Like `match`, but a term can also appear unbroken in the tab's address. Matches in the browser name or
    /// the domain are marked on the second line ("domain · Browser").
    private static func match(_ terms: [[Character]], in tab: BrowserTab)
        -> (score: Int, titleHits: Set<Int>, subtitleHits: Set<Int>)? {
        let titleLength = tab.title.count
        let domainLength = tab.domain.count
        var score = 0
        var titleHits = Set<Int>(), subtitleHits = Set<Int>()
        for term in terms {
            let name = Fuzzy.match(term, in: tab.nameText)
            let outsideTopLevelDomain = { (start: Int) in !(tab.topLevelDomain?.contains(start) ?? false) }
            let address = Fuzzy.substringMatch(term, in: tab.addressText, allowedStart: outsideTopLevelDomain)
                ?? Fuzzy.partsMatch(term, in: tab.addressText, allowedStart: outsideTopLevelDomain)
            if let name, name.score >= address?.score ?? Int.min {
                score += name.score
                for position in name.positions {
                    if position < titleLength {
                        titleHits.insert(position)
                    } else if position > titleLength {
                        subtitleHits.insert(position - titleLength - 1 + tab.browserNameOffset)
                    }
                }
            } else if let address {
                score += address.score
                subtitleHits.formUnion(address.positions.filter { $0 < domainLength })
            } else if term.count >= Self.minimumAppFirstTerm,
                      let browserFirst = appThenTitle(term, in: tab.browserFirstText, before: tab.browserName.count, splitting: true) {
                // The browser named first, as in "chromejira".
                let nameLength = tab.browserName.count
                score += browserFirst.score
                for position in browserFirst.positions {
                    if position < nameLength {
                        subtitleHits.insert(position + tab.browserNameOffset)
                    } else if position > nameLength {
                        titleHits.insert(position - nameLength - 1)
                    }
                }
            } else if let typo = Fuzzy.typoMatch(term, in: tab.nameText) {
                score += typo.score
                for position in typo.positions {
                    if position < titleLength {
                        titleHits.insert(position)
                    } else if position > titleLength {
                        subtitleHits.insert(position - titleLength - 1 + tab.browserNameOffset)
                    }
                }
            } else if let typo = Fuzzy.typoMatch(term, in: tab.addressText, allowedStart: outsideTopLevelDomain) {
                score += typo.score
                subtitleHits.formUnion(typo.positions.filter { $0 < domainLength })
            } else if let typo = Self.leavingOutOne(term, appName: Array(tab.browserName), { shorter in
                let nameLength = tab.browserName.count
                guard shorter.count >= Self.minimumAppFirstTerm,
                      let match = Self.appThenTitle(shorter, in: tab.browserFirstText, before: nameLength, splitting: false) else { return nil }
                // In nameText's positions: the title, a space, then the browser name.
                return Fuzzy.Match(score: match.score,
                                   positions: match.positions.map { $0 < nameLength ? titleLength + 1 + $0 : $0 - nameLength - 1 })
            }) {
                score += typo.score
                for position in typo.positions {
                    if position < titleLength {
                        titleHits.insert(position)
                    } else if position > titleLength {
                        subtitleHits.insert(position - titleLength - 1 + tab.browserNameOffset)
                    }
                }
            } else {
                return nil
            }
        }
        return (score, titleHits, subtitleHits)
    }
}

// MARK: Panel

final class SwitcherPanel: NSPanel {
    private let model: SwitcherModel

    init(model: SwitcherModel) {
        self.model = model
        super.init(
            contentRect: NSRect(x: 0, y: 0, width: Layout.width, height: Layout.searchHeight)
                .insetBy(dx: -Layout.shadowMargin, dy: -Layout.shadowMargin),
            styleMask: [.borderless, .nonactivatingPanel, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        isFloatingPanel = true
        level = .modalPanel
        collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient, .ignoresCycle]
        isOpaque = false
        backgroundColor = .clear
        // The system shadow traces the window's alpha and adds a dark rim that doesn't follow
        // the glass edge; CardContainerView draws a soft one instead.
        hasShadow = false
        hidesOnDeactivate = false
        isReleasedWhenClosed = false

        let hosting = NSHostingView(rootView: SwitcherView(model: model))
        hosting.sizingOptions = []
        let container = CardContainerView(card: Self.background(containing: hosting))
        container.onClickOutsideCard = { [weak self] in self?.orderOut(nil) }
        contentView = container
        model.onAnnounce = { [weak self] text in self?.announce(text) }
    }

    /// Has VoiceOver say `text`. At medium priority it doesn't cut off what's being said, which arrowing quickly
    /// through the list would do over and over.
    private func announce(_ text: String) {
        guard isVisible else { return } // choosing a row also selects it
        NSAccessibility.post(element: NSApp as Any, notification: .announcementRequested, userInfo: [
            .announcement: text, .priority: NSAccessibilityPriorityLevel.medium.rawValue,
        ])
    }

    private static func background(containing content: NSView) -> NSView {
        if #available(macOS 26, *) {
            let glass = NSGlassEffectView()
            glass.cornerRadius = Layout.cornerRadius
            glass.contentView = content
            return glass
        }
        let effect = NSVisualEffectView()
        effect.material = .popover
        effect.blendingMode = .behindWindow
        effect.state = .active
        effect.maskImage = roundedMask(radius: Layout.cornerRadius)
        content.frame = effect.bounds
        content.autoresizingMask = [.width, .height]
        effect.addSubview(content)
        return effect
    }

    private static func roundedMask(radius: CGFloat) -> NSImage {
        let edge = radius * 2 + 1
        let image = NSImage(size: NSSize(width: edge, height: edge), flipped: false) { rect in
            NSColor.black.setFill()
            NSBezierPath(roundedRect: rect, xRadius: radius, yRadius: radius).fill()
            return true
        }
        image.capInsets = NSEdgeInsets(top: radius, left: radius, bottom: radius, right: radius)
        image.resizingMode = .stretch
        return image
    }

    override var canBecomeKey: Bool { true }

    /// Puts the caret in the search field before the panel appears. Doing it a frame or two after
    /// made the placeholder visibly redraw on every open. An editing session that's still going from
    /// last time is left alone, since restarting it causes the same redraw.
    func focusSearchField() {
        contentView?.layoutSubtreeIfNeeded() // lets SwiftUI create the field on the first open
        guard let field = contentView?.firstDescendant(ofType: SearchTextField.self), field.currentEditor() == nil else { return }
        makeFirstResponder(field)
    }

    /// Positions the window so the card itself (not the shadow margin) lands on `cardFrame`.
    func setCardFrame(_ cardFrame: NSRect) {
        setFrame(cardFrame.insetBy(dx: -Layout.shadowMargin, dy: -Layout.shadowMargin), display: true)
    }

    // Clicking anywhere else dismisses it, like Spotlight.
    override func resignKey() {
        super.resignKey()
        model.commandKey(isDown: false)
        orderOut(nil)
    }

    override func becomeKey() {
        super.becomeKey()
        model.commandKey(isDown: NSEvent.modifierFlags.contains(.command))
    }

    override func sendEvent(_ event: NSEvent) {
        if event.type == .flagsChanged {
            model.commandKey(isDown: event.modifierFlags.intersection(.deviceIndependentFlagsMask).subtracting(.capsLock) == .command)
        }
        super.sendEvent(event)
    }

    /// The keys for 1 to 9, by where they are: on a French keyboard they type "&é"… without Shift.
    private static let numberKeys = [kVK_ANSI_1, kVK_ANSI_2, kVK_ANSI_3, kVK_ANSI_4, kVK_ANSI_5, kVK_ANSI_6, kVK_ANSI_7,
                                     kVK_ANSI_8, kVK_ANSI_9]

    // There's no main menu in an agent app, so wire up the usual text editing shortcuts here, ⌘J and ⌘K to move down and
    // up as in Vim, ⌘1 to ⌘9 to go to a row, ⌘P, ⌘W, ⌘M, ⌘H and ⌘Q for the selected one, and ⌘G, ⌘Y and ⌘C to search the web.
    // Taking ⌘Q here also means it can never quit Lightswitch itself.
    override func performKeyEquivalent(with event: NSEvent) -> Bool {
        let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask).subtracting(.capsLock)
        // With ⌘, which has Russian, Greek or Arabic keyboards type Latin letters.
        if flags == .command, let key = event.characters?.lowercased() {
            if let index = Self.numberKeys.firstIndex(of: Int(event.keyCode)) {
                if !event.isARepeat { model.pick(index + 1) }
                return true
            }
            let command: (() -> Void)? = switch key {
            case "w": model.closeSelected
            case "m": model.minimizeSelected
            case "h": model.hideSelected
            case "q": model.quitSelected
            case "p": model.togglePin
            // With something selected, ⌘C copies it.
            case _ where key != "c" || (firstResponder as? NSText)?.selectedRange.length ?? 0 == 0:
                Web.Engine(rawValue: key).map { engine in { [model] in model.search(engine) } }
            default: nil
            }
            if let command {
                // Holding the keys down doesn't go on to close, quit or pin whatever's selected next.
                if !event.isARepeat { command() }
                return true
            }
            if key == "j" || key == "k" {
                model.move(key == "j" ? 1 : -1)
                return true
            }
            let action: Selector? = switch key {
            case "a": #selector(NSText.selectAll(_:))
            case "c": #selector(NSText.copy(_:))
            case "v": #selector(NSText.paste(_:))
            case "x": #selector(NSText.cut(_:))
            case "z": Selector(("undo:"))
            default: nil
            }
            if let action, NSApp.sendAction(action, to: nil, from: self) { return true }
        }
        return super.performKeyEquivalent(with: event)
    }
}

/// Holds the glass card inset by `Layout.shadowMargin` and draws a soft drop shadow around it.
/// The shadow is cut out underneath the card so the translucent glass doesn't pick it up and look muddy.
private final class CardContainerView: NSView {
    private let card: NSView
    private let shadowView = ShadowView()
    var onClickOutsideCard: () -> Void = {}

    init(card: NSView) {
        self.card = card
        super.init(frame: .zero)
        addSubview(shadowView)
        addSubview(card)
    }

    required init?(coder: NSCoder) { fatalError("not used") }

    override func layout() {
        super.layout()
        let cardRect = bounds.insetBy(dx: Layout.shadowMargin, dy: Layout.shadowMargin)
        // insetBy returns an infinite null rect when the window is smaller than the margins.
        guard cardRect.width >= Layout.cornerRadius * 2, cardRect.height >= Layout.cornerRadius * 2 else { return }
        card.frame = cardRect
        shadowView.frame = bounds
        shadowView.update(cardRect: cardRect)
    }

    // Only the margin around the card reaches this view.
    override func mouseDown(with event: NSEvent) {
        onClickOutsideCard()
    }

    private final class ShadowView: NSView {
        private let mask = CAShapeLayer()

        override init(frame: NSRect) {
            super.init(frame: frame)
            wantsLayer = true
            layer?.shadowColor = NSColor.black.cgColor
            layer?.shadowOpacity = 0.22
            layer?.shadowRadius = 22
            layer?.shadowOffset = CGSize(width: 0, height: -10)
            mask.fillRule = .evenOdd
            layer?.mask = mask
        }

        required init?(coder: NSCoder) { fatalError("not used") }

        func update(cardRect: NSRect) {
            let card = CGPath(roundedRect: cardRect, cornerWidth: Layout.cornerRadius,
                              cornerHeight: Layout.cornerRadius, transform: nil)
            let outsideCard = CGMutablePath()
            outsideCard.addRect(bounds)
            outsideCard.addPath(card)

            CATransaction.begin()
            CATransaction.setDisableActions(true)
            layer?.shadowPath = card
            mask.frame = bounds
            mask.path = outsideCard
            CATransaction.commit()
        }

        override func hitTest(_ point: NSPoint) -> NSView? { nil }
    }
}

private extension NSView {
    func firstDescendant<T: NSView>(ofType type: T.Type) -> T? {
        for subview in subviews {
            if let match = subview as? T ?? subview.firstDescendant(ofType: type) { return match }
        }
        return nil
    }
}

// MARK: Views

struct SwitcherView: View {
    @ObservedObject var model: SwitcherModel

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 12) {
                if let engine = model.engine {
                    Text(engine.name)
                        .font(.system(size: 15, weight: .medium))
                        .padding(.horizontal, 10)
                        .padding(.vertical, 5)
                        .background(Capsule().fill(.primary.opacity(0.1)))
                        .accessibilityHidden(true) // it's in the field's name
                } else {
                    Image(systemName: "magnifyingglass")
                        .font(.system(size: 20, weight: .medium))
                        .foregroundStyle(.secondary)
                        .accessibilityHidden(true)
                }
                SearchField(text: $model.text, name: model.prompt, onCommand: model.handle)
                    .overlay(alignment: .leading) {
                        // Drawn by SwiftUI rather than the field: it adapts to whatever is behind the glass, like
                        // the rows. The field's own placeholder can't, since vibrancy is off there (see SearchTextField).
                        if model.query.isEmpty {
                            Text(model.engine?.verb ?? SearchField.prompt)
                                .font(.system(size: 24))
                                .foregroundStyle(.tertiary)
                                .padding(.leading, 2) // where the field starts its text
                                .allowsHitTesting(false)
                                .accessibilityHidden(true) // it's the field's name
                        }
                    }
            }
            .padding(.horizontal, 20)
            .frame(height: Layout.searchHeight)

            if let notice = model.permissionNotice {
                let line = notice.line(for: .current)
                separator
                HStack(spacing: 12) {
                    Image(systemName: "lock.shield")
                        .font(.system(size: 18))
                        .foregroundStyle(.orange)
                        .frame(width: 30)
                        .accessibilityHidden(true)
                    Text(line.text)
                        .font(.system(size: 13))
                    Spacer(minLength: 8)
                    Button(line.button) { model.act(on: notice) }
                }
                .padding(.horizontal, Layout.listPadding + 10)
                .frame(height: Layout.rowHeight)
            }

            if !model.results.isEmpty {
                separator
                ScrollViewReader { proxy in
                    ScrollView {
                        // Lazy, since every open tab can be listed: only the rows in view are built.
                        LazyVStack(spacing: 0) {
                            ForEach(Array(model.results.enumerated()), id: \.element.id) { index, result in
                                // The title goes with the section's first row, so scrolling to that row shows it too.
                                VStack(spacing: 0) {
                                    if let title = model.sectionTitles[index] { sectionTitle(title) }
                                    ResultRow(result: result, isSelected: index == model.selection, number: model.number(ofRow: index),
                                              onSearch: model.search)
                                        .onTapGesture { choose(index) }
                                        .accessibilityAction { choose(index) }
                                }
                            }
                        }
                        .padding(Layout.listPadding)
                    }
                    .scrollIndicators(.never)
                    // Also when the list first comes up: where you were before can be further down than fits.
                    .onChange(of: model.selection, initial: true) { _, selection in
                        guard model.results.indices.contains(selection) else { return }
                        proxy.scrollTo(model.results[selection].id)
                    }
                    // A new list, scrolled to the top, on every show, for every search and when pinning moves a row. The
                    // old one can stay scrolled to where the selected row isn't: scrolling it is worked out from the rows
                    // it had before.
                    .id("\(model.showCount) \(model.pinChanges) \(model.engine == nil) \(model.query)")
                }
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
    }

    private func choose(_ index: Int) {
        model.selection = index
        model.confirm()
    }

    private var separator: some View {
        Rectangle()
            .fill(Color(nsColor: .separatorColor))
            .frame(height: 1)
    }

    private func sectionTitle(_ title: String) -> some View {
        Text(title)
            .font(.system(size: 11, weight: .semibold))
            .foregroundStyle(.secondary)
            .padding(.horizontal, 10)
            .padding(.bottom, 5)
            .frame(maxWidth: .infinity, alignment: .leading)
            .frame(height: Layout.sectionTitleHeight, alignment: .bottom)
    }
}

/// The selected row's colours: the system's, which follow the accent colour, except that its white text is too faint on
/// some of those (2.1:1 on yellow). Where it has less than the 4.5:1 Apple asks for, the text is black, which always has
/// more than that there.
enum SelectedRowColors {
    static let background = NSColor.selectedContentBackgroundColor
    static let text = NSColor(name: nil) { hasBlackText(in: $0) ? .black : .alternateSelectedControlTextColor }
    /// Behind the badge. A tint of the text's own colour would bring the two closer, so it's one of the other.
    static let badge = NSColor(name: nil) { (hasBlackText(in: $0) ? NSColor.white : .black).withAlphaComponent(0.2) }

    private static func hasBlackText(in appearance: NSAppearance) -> Bool {
        var color: NSColor?
        appearance.performAsCurrentDrawingAppearance { color = background.usingColorSpace(.sRGB) }
        guard let color else { return false }
        func linear(_ value: CGFloat) -> CGFloat { value <= 0.04045 ? value / 12.92 : pow((value + 0.055) / 1.055, 2.4) }
        let luminance = 0.2126 * linear(color.redComponent) + 0.7152 * linear(color.greenComponent)
            + 0.0722 * linear(color.blueComponent)
        return 1.05 / (luminance + 0.05) < 4.5 // white's contrast, as WCAG measures it
    }
}

struct ResultRow: View {
    let result: SwitcherModel.Result
    let isSelected: Bool
    var number: Int?
    var onSearch: (Web.Engine) -> Void = { _ in }
    @Environment(\.colorSchemeContrast) private var contrast

    /// How strong the second line and the badge are. On the selected row's colour, anything less than full strength can
    /// be too faint.
    private func detailOpacity(_ standard: Double) -> Double {
        isSelected ? 1 : contrast == .increased ? 0.8 : standard
    }

    var body: some View {
        HStack(spacing: 12) {
            if result.isSuggestion {
                Image(systemName: "magnifyingglass")
                    .font(.system(size: 15, weight: .medium))
                    .opacity(detailOpacity(0.55))
                    .frame(width: 30, height: 30)
            } else {
                Image(nsImage: result.icon ?? NSWorkspace.shared.icon(for: .applicationBundle))
                    .resizable()
                    .interpolation(.high)
                    .frame(width: 30, height: 30)
            }
            VStack(alignment: .leading, spacing: 1) {
                Text(highlighted(result.title, hits: result.titleHits, size: 14))
                    .lineLimit(1)
                    .truncationMode(.middle)
                if !result.isSuggestion {
                    Text(highlighted(result.subtitle, hits: result.subtitleHits, size: 11))
                        .lineLimit(1)
                        .opacity(detailOpacity(0.55))
                }
            }
            Spacer(minLength: 8)
            if result.isSearch {
                ForEach(Web.Engine.allCases, id: \.self) { engine in
                    Button { onSearch(engine) } label: {
                        Text("⌘\(engine.rawValue.uppercased()) \(engine.name)")
                            .font(.system(size: 12, weight: .medium))
                            .opacity(detailOpacity(0.6))
                            .fixedSize()
                    }
                    .buttonStyle(.plain)
                }
            }
            if let badge = result.badge {
                Text(badge)
                    .font(.system(size: 11, weight: .medium))
                    .padding(.horizontal, 7)
                    .padding(.vertical, 2)
                    .background(Capsule().fill(isSelected ? Color(nsColor: SelectedRowColors.badge) : .primary.opacity(0.08)))
                    .opacity(detailOpacity(0.6))
            }
            if result.isPinned {
                Image(systemName: "pin.fill")
                    .font(.system(size: 10))
                    .opacity(detailOpacity(0.55))
            }
            if let number {
                Text("⌘\(number)")
                    .font(.system(size: 12, weight: .medium).monospacedDigit())
                    .opacity(detailOpacity(0.6))
            }
        }
        .padding(.horizontal, 10)
        .frame(height: Layout.rowHeight)
        .foregroundStyle(isSelected ? Color(nsColor: SelectedRowColors.text) : Color.primary)
        .background(
            RoundedRectangle(cornerRadius: 10, style: .continuous)
                .fill(isSelected ? Color(nsColor: SelectedRowColors.background) : Color.clear)
        )
        .contentShape(Rectangle())
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(result.spokenLabel)
        .accessibilityAddTraits(isSelected ? .isSelected : [])
        .accessibilityActions {
            if result.isSearch {
                ForEach(Web.Engine.allCases, id: \.self) { engine in Button(engine.action) { onSearch(engine) } }
            }
        }
    }

    /// Bolds the characters the query matched.
    private func highlighted(_ text: String, hits: Set<Int>, size: CGFloat) -> AttributedString {
        var output = AttributedString()
        var run = ""
        var runIsHit = false
        func flush() {
            guard !run.isEmpty else { return }
            var piece = AttributedString(run)
            piece.font = .system(size: size, weight: runIsHit ? .bold : .regular)
            output += piece
            run = ""
        }
        for (index, character) in text.enumerated() {
            let isHit = hits.contains(index)
            if isHit != runIsHit { flush(); runIsHit = isHit }
            run.append(character)
        }
        flush()
        return output
    }
}

/// The panel's search box. A subclass so the panel can find it to focus it. Vibrancy is off because the
/// field's vibrant drawing switched back and forth several times as the glass appeared, which flickered.
/// The placeholder is drawn by SwitcherView instead, so it still adapts to the background.
final class SearchTextField: NSTextField {
    override var allowsVibrancy: Bool { false }
}

/// AppKit text field so we get Tab / arrows / Return / Esc as editing commands before the field eats them.
struct SearchField: NSViewRepresentable {
    /// Shown while the field is empty, and what VoiceOver calls it.
    static let prompt = "Switch to window"

    @Binding var text: String
    var name: String
    var onCommand: (Selector) -> Bool

    func makeNSView(context: Context) -> SearchTextField {
        let field = SearchTextField()
        field.isBordered = false
        field.drawsBackground = false
        field.focusRingType = .none
        field.font = .systemFont(ofSize: 24, weight: .regular)
        field.cell?.wraps = false
        field.cell?.isScrollable = true
        field.cell?.usesSingleLineMode = true
        field.delegate = context.coordinator
        return field
    }

    func updateNSView(_ field: SearchTextField, context: Context) {
        context.coordinator.parent = self
        if field.stringValue != text { field.stringValue = text }
        field.setAccessibilityLabel(name)
    }

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    final class Coordinator: NSObject, NSTextFieldDelegate {
        var parent: SearchField

        init(_ parent: SearchField) { self.parent = parent }

        func controlTextDidChange(_ notification: Notification) {
            guard let field = notification.object as? NSTextField else { return }
            parent.text = field.stringValue
        }

        func control(_ control: NSControl, textView: NSTextView, doCommandBy selector: Selector) -> Bool {
            parent.onCommand(selector)
        }
    }
}
