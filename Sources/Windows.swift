import AppKit
import ApplicationServices

// Private but long-stable HIServices call that maps an AX window to its CGWindowID,
// which lets us order windows by their real on-screen stacking order.
@_silgen_name("_AXUIElementGetWindow")
@discardableResult
private func _AXUIElementGetWindow(_ element: AXUIElement, _ windowID: inout CGWindowID) -> AXError

/// Looks up a private function at runtime, so a macOS without it falls back instead of failing to launch.
private func privateFunction<T>(_ name: String, as type: T.Type) -> T? {
    // RTLD_DEFAULT: everything loaded already, which includes CoreServices and CoreGraphics.
    dlsym(UnsafeMutableRawPointer(bitPattern: -2), name).map { unsafeBitCast($0, to: type) }
}

/// Launch Services' order of apps, most recently active first, which is the order ⌘Tab shows. Unlike activation
/// notifications it covers the time before Lightswitch launched, and it follows the user across Spaces.
private enum LaunchServicesOrder {
    private typealias CopyApps = @convention(c) (Int32, UInt32) -> Unmanaged<CFArray>?
    private typealias CopyInformationItem = @convention(c) (Int32, CFTypeRef, CFString) -> Unmanaged<CFTypeRef>?
    private static let session: Int32 = -2 // kLSDefaultSessionID
    private static let copyApps = privateFunction("_LSCopyApplicationArrayInFrontToBackOrder", as: CopyApps.self)
    private static let copyInformationItem = privateFunction("_LSCopyApplicationInformationItem", as: CopyInformationItem.self)
    private static let pidKey = privateFunction("_kLSPIDKey", as: UnsafePointer<CFString>.self)?.pointee

    /// nil if Launch Services won't say.
    static func pids() -> [pid_t]? {
        guard let copyApps, let copyInformationItem, let pidKey,
              let apps = copyApps(session, 0)?.takeRetainedValue() as? [CFTypeRef] else { return nil }
        let pids = apps.compactMap {
            (copyInformationItem(session, $0, pidKey)?.takeRetainedValue() as? NSNumber)?.int32Value
        }
        return pids.isEmpty ? nil : pids
    }
}

/// Whether the window server has a window ordered in. Minimized windows aren't, and neither are the closed ones apps
/// keep around. A window that is ordered in but not on screen is on a Space that isn't showing, or in full screen.
private enum OrderedIn {
    private typealias MainConnectionID = @convention(c) () -> Int32
    private typealias WindowIsOrderedIn = @convention(c) (Int32, CGWindowID, UnsafeMutablePointer<Bool>) -> CGError
    private static let connection = privateFunction("CGSMainConnectionID", as: MainConnectionID.self)?()
    private static let windowIsOrderedIn = privateFunction("CGSWindowIsOrderedIn", as: WindowIsOrderedIn.self)

    /// Whether any of `windows` is, or nil if the window server won't say.
    static func any(_ windows: [CGWindowID]) -> Bool? {
        guard let connection, let windowIsOrderedIn else { return nil }
        return windows.contains { window in
            var isOrderedIn = false
            return windowIsOrderedIn(connection, window, &isOrderedIn) == .success && isOrderedIn
        }
    }
}

enum Accessibility {
    /// Nothing asks other apps anything over Accessibility until this is true: an app that turned down a request from
    /// Lightswitch keeps refusing it after access is granted, until Lightswitch restarts.
    static var isTrusted: Bool {
        #if DEMO
        return true // demo recordings use sample windows and never touch other apps
        #else
        return AXIsProcessTrusted()
        #endif
    }

    /// Shows the system prompt if access hasn't been granted yet.
    static func requestIfNeeded() {
        _ = AXIsProcessTrustedWithOptions(["AXTrustedCheckOptionPrompt": true] as CFDictionary)
    }

    /// After an update, macOS keeps the old build's entry in the Accessibility list, still switched on but
    /// no longer matching this build, and won't prompt again. Clearing our own entry makes it ask afresh.
    static func requestAgain() {
        let reset = Process()
        reset.executableURL = URL(fileURLWithPath: "/usr/bin/tccutil")
        reset.arguments = ["reset", "Accessibility", Bundle.main.bundleIdentifier ?? "com.aftabkhan.lightswitch"]
        do {
            try reset.run()
            reset.waitUntilExit()
        } catch {
            NSLog("Lightswitch: could not reset the Accessibility entry: \(error)")
        }
        requestIfNeeded()
    }
}

struct WindowItem: Identifiable {
    let id: String
    let pid: pid_t
    let appName: String
    let title: String
    /// nil for a row that stands for the app itself, when we can't reach a window of it to show (e.g. it has none, or
    /// they're on another Space and its main window can't be reached).
    let element: AXUIElement?
    let isMinimized: Bool
    let isAppHidden: Bool
    var icon: NSImage?
    /// 0 for a row that stands for the app.
    var windowID: CGWindowID = 0
    /// The window you were in before the one you're in now, which the switcher preselects.
    var isPrevious = false
    /// The window you're in.
    var isCurrent = false
    /// For a browser window, the tabs you were on in it, most recent first: in the window you're in, the ones since you
    /// came from the previous window; in that one, the tab you left it on.
    var visitedTabs: [VisitedTab] = []

    var displayTitle: String { title.isEmpty ? appName : title }

    var badge: String? {
        if element == nil { return "App" }
        if isMinimized { return "Minimized" }
        if isAppHidden { return "Hidden" }
        return nil
    }
}

enum WindowList {
    private static var recentPIDs: [pid_t] = []

    /// Follows which app, and which of its windows, you're in. Main thread only.
    static func startTrackingRecency() {
        if let front = NSWorkspace.shared.frontmostApplication {
            recentPIDs = [front.processIdentifier]
            watchWindows(of: front)
            recordVisitSoon()
        }
        let center = NSWorkspace.shared.notificationCenter
        center.addObserver(forName: NSWorkspace.didActivateApplicationNotification, object: nil, queue: .main) { note in
            guard let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication else { return }
            recentPIDs.removeAll { $0 == app.processIdentifier }
            recentPIDs.insert(app.processIdentifier, at: 0)
            watchWindows(of: app)
            recordVisitSoon()
        }
        center.addObserver(forName: NSWorkspace.didTerminateApplicationNotification, object: nil, queue: .main) { note in
            guard let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication else { return }
            stopWatchingWindows(of: app.processIdentifier)
        }
    }

    private struct AppInfo {
        let pid: pid_t
        let name: String
        let isHidden: Bool
        /// 0 for the app used last.
        let recency: Int
    }

    /// Collects every window of every regular app, front-most first. Calls back on the main thread.
    static func fetch(completion: @escaping @MainActor ([WindowItem]) -> Void) {
        let running = NSWorkspace.shared.runningApplications.filter {
            $0.activationPolicy == .regular && $0.processIdentifier != getpid() && !$0.isTerminated
        }
        let recent = LaunchServicesOrder.pids() ?? recentPIDs
        let apps = running.enumerated().map { index, app in
            AppInfo(
                pid: app.processIdentifier,
                name: app.localizedName ?? "Unknown",
                isHidden: app.isHidden,
                recency: recent.firstIndex(of: app.processIdentifier) ?? (recent.count + index)
            )
        }
        let icons = Dictionary(running.map { ($0.processIdentifier, $0.icon) }, uniquingKeysWith: { a, _ in a })
        // The panel never activates Lightswitch, so the frontmost app is still the one you're in.
        let frontmost = NSWorkspace.shared.frontmostApplication.flatMap { $0.processIdentifier == getpid() ? nil : $0 }
        if let frontmost { watchWindows(of: frontmost) } // in case that failed when it was activated
        let readsTab = frontmost.map(BrowserTabs.isBrowser) ?? false
        let visited = history
        let isTrusted = Accessibility.isTrusted

        DispatchQueue.global(qos: .userInteractive).async {
            let stacking = onScreenStackingOrder()
            var perApp = [[WindowItem]](repeating: [], count: apps.count)
            let lock = NSLock()
            DispatchQueue.concurrentPerform(iterations: isTrusted ? apps.count : 0) { i in
                let found = windows(of: apps[i])
                lock.lock()
                perApp[i] = found
                lock.unlock()
            }
            var items = arrange(perApp, of: apps, stacking: stacking)
            let current = isTrusted ? frontmost.flatMap { windowYoureIn(of: $0.processIdentifier, readsTab: readsTab) } : nil
            visited.markPrevious(in: &items, current: current?.windowID) { unlistedRow(for: $0, apps: apps) }

            DispatchQueue.main.async {
                if let current { remember(current) }
                completion(items.map { item in
                    var item = item
                    item.icon = icons[item.pid] ?? nil
                    return item
                })
            }
        }
    }

    /// Windows on this desktop keep their stacking order. Everything else goes by how recently its app was used, so
    /// an app's window on another desktop or in full screen comes before the on-screen windows of apps used less
    /// recently, and before its own: it can only be its main window, the one used last. Minimized windows, hidden
    /// apps and apps without windows were put away and stay below all the on-screen windows.
    private static func arrange(_ perApp: [[WindowItem]], of apps: [AppInfo], stacking: [CGWindowID: Int]) -> [WindowItem] {
        let offScreen = offScreenWindows(notIn: stacking)
        var onScreen: [(z: Int, recency: Int, item: WindowItem)] = []
        // Keyed by app recency, then the app's own row before its windows.
        var elsewhere: [(key: (Int, Int), item: WindowItem)] = []
        var putAway: [(key: (Int, Int), item: WindowItem)] = []

        for (appIndex, app) in apps.enumerated() {
            let found = perApp[appIndex]
            var hasWindowToShow = false
            for (windowIndex, window) in found.enumerated() {
                let key = (app.recency, 1 + windowIndex)
                if window.isMinimized || app.isHidden {
                    putAway.append((key, window))
                } else if let z = stacking[window.windowID] {
                    onScreen.append((z, app.recency, window))
                    hasWindowToShow = true
                } else {
                    elsewhere.append((key, window))
                    hasWindowToShow = true
                }
            }
            guard !hasWindowToShow else { continue }

            // A row for the app itself, which activating takes to a Space with its windows if it has some there that
            // Accessibility couldn't reach. An app with minimized windows only is listed by those. If the window
            // server won't say, an app without windows we could reach is taken to have some elsewhere.
            let isElsewhere = !app.isHidden && (OrderedIn.any(offScreen[app.pid] ?? []) ?? found.isEmpty)
            guard isElsewhere || found.isEmpty else { continue }
            let item = WindowItem(id: "app-\(app.pid)", pid: app.pid, appName: app.name, title: "",
                                  element: nil, isMinimized: false, isAppHidden: app.isHidden)
            if isElsewhere {
                elsewhere.append(((app.recency, 0), item))
            } else {
                putAway.append(((app.recency, 0), item))
            }
        }

        onScreen.sort { $0.z < $1.z }
        elsewhere.sort { $0.key < $1.key }
        var arranged: [WindowItem] = []
        var next = 0
        for window in onScreen {
            while next < elsewhere.count, elsewhere[next].key.0 <= window.recency {
                arranged.append(elsewhere[next].item)
                next += 1
            }
            arranged.append(window.item)
        }
        let rest = (elsewhere[next...] + putAway).sorted { $0.key < $1.key }
        return arranged + rest.map(\.item)
    }

    private static func onScreenStackingOrder() -> [CGWindowID: Int] {
        let options: CGWindowListOption = [.optionOnScreenOnly, .excludeDesktopElements]
        guard let list = CGWindowListCopyWindowInfo(options, kCGNullWindowID) as? [[String: Any]] else { return [:] }
        var order: [CGWindowID: Int] = [:]
        for (index, info) in list.enumerated() {
            if let id = info[kCGWindowNumber as String] as? CGWindowID { order[id] = index }
        }
        return order
    }

    /// Each app's normal-level windows that aren't on screen, from every Space, by pid.
    private static func offScreenWindows(notIn onScreen: [CGWindowID: Int]) -> [pid_t: [CGWindowID]] {
        let options: CGWindowListOption = [.optionAll, .excludeDesktopElements]
        guard let list = CGWindowListCopyWindowInfo(options, kCGNullWindowID) as? [[String: Any]] else { return [:] }
        var windows: [pid_t: [CGWindowID]] = [:]
        for info in list {
            guard info[kCGWindowLayer as String] as? Int == 0,
                  let id = info[kCGWindowNumber as String] as? CGWindowID, onScreen[id] == nil,
                  let pid = info[kCGWindowOwnerPID as String] as? pid_t
            else { continue }
            windows[pid, default: []].append(id)
        }
        return windows
    }

    private static func windows(of app: AppInfo) -> [WindowItem] {
        // Don't let a hung app stall the switcher. The timeout is per element, so every window gets one too.
        let axApp = AXUIElementCreateApplication(app.pid)
        AXUIElementSetMessagingTimeout(axApp, 0.3)
        guard var windows = attribute(axApp, kAXWindowsAttribute) as? [AXUIElement] else { return [] }
        // The list only has this Space's windows and minimized ones, but the main window, the one used last, can be
        // reached even when it's on another Space or in full screen.
        if let main = attribute(axApp, kAXMainWindowAttribute), CFGetTypeID(main) == AXUIElementGetTypeID() {
            windows.insert(main as! AXUIElement, at: 0)
        }

        var seen = Set<CGWindowID>()
        return windows.enumerated().compactMap { index, window in
            AXUIElementSetMessagingTimeout(window, 0.3)
            let subrole = attribute(window, kAXSubroleAttribute) as? String
            guard subrole == kAXStandardWindowSubrole || subrole == kAXDialogSubrole else { return nil }
            var windowID: CGWindowID = 0
            _AXUIElementGetWindow(window, &windowID)
            guard windowID == 0 || seen.insert(windowID).inserted else { return nil } // the main window, listed again
            return row(for: window, windowID: windowID, id: "\(app.pid)-\(windowID)-\(index)", of: app)
        }
    }

    private static func row(for window: AXUIElement, windowID: CGWindowID, id: String, of app: AppInfo) -> WindowItem {
        WindowItem(
            id: id,
            pid: app.pid,
            appName: app.name,
            title: attribute(window, kAXTitleAttribute) as? String ?? "",
            element: window,
            isMinimized: attribute(window, kAXMinimizedAttribute) as? Bool ?? false,
            isAppHidden: app.isHidden,
            windowID: windowID
        )
    }

    /// The app's front window as a row `focus` can raise, or an app-only row if Accessibility can't see one.
    static func frontWindow(of pid: pid_t) -> WindowItem {
        let app = NSRunningApplication(processIdentifier: pid)
        let info = AppInfo(pid: pid, name: app?.localizedName ?? "Unknown", isHidden: app?.isHidden ?? false, recency: 0)
        return (Accessibility.isTrusted ? windows(of: info).first : nil)
            ?? WindowItem(id: "app-\(pid)", pid: pid, appName: info.name, title: "",
                          element: nil, isMinimized: false, isAppHidden: info.isHidden)
    }

    private static func attribute(_ element: AXUIElement, _ name: String) -> AnyObject? {
        var value: CFTypeRef?
        guard AXUIElementCopyAttributeValue(element, name as CFString, &value) == .success else { return nil }
        return value
    }

    static func focus(_ item: WindowItem) {
        let app = NSRunningApplication(processIdentifier: item.pid)
        if app?.isHidden == true { app?.unhide() }

        if let window = item.element {
            if item.isMinimized {
                AXUIElementSetAttributeValue(window, kAXMinimizedAttribute as CFString, kCFBooleanFalse)
            }
            AXUIElementSetAttributeValue(window, kAXMainAttribute as CFString, kCFBooleanTrue)
            AXUIElementPerformAction(window, kAXRaiseAction as CFString)
        }
        // Our panel never activates Lightswitch, and macOS may ignore activation requests from an app that
        // isn't active. Accessibility can make the app frontmost directly; without it, go through Launch
        // Services, the same route as clicking the app in the Dock. An app's own row always goes that way too:
        // Launch Services sends a running app a reopen event, so one without windows, such as Chrome after its
        // last tab closed, opens a new window as it would from the Dock, instead of just becoming active.
        let madeFrontmost = Accessibility.isTrusted && AXUIElementSetAttributeValue(
            AXUIElementCreateApplication(item.pid), kAXFrontmostAttribute as CFString, kCFBooleanTrue
        ) == .success
        if !madeFrontmost || item.element == nil, let url = app?.bundleURL {
            let configuration = NSWorkspace.OpenConfiguration()
            configuration.activates = true
            NSWorkspace.shared.openApplication(at: url, configuration: configuration)
        }
        app?.activate()

        // Some apps reshuffle their windows on activation; raise once more after it settles.
        if let window = item.element {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) {
                AXUIElementPerformAction(window, kAXRaiseAction as CFString)
            }
        }
    }
}

// MARK: The window you came from

/// Where you've been, most recent first: windows, and in browser windows the tabs you were on, so a window can come up
/// once for each of its tabs. Plain bookkeeping, kept apart so it can be tried out without other apps.
struct VisitHistory {
    struct Visit {
        let pid: pid_t
        let windowID: CGWindowID
        var element: AXUIElement
        /// The tab a browser window was on. nil for other windows, and when it couldn't be told.
        var tab: VisitedTab?
    }

    /// At most this many windows are remembered, each with at most `tabsPerWindow` of its tabs. Every page a tab loads
    /// counts as a tab here (it changes the window's title), as does a page changing its own title.
    static let windows = 10
    static let tabsPerWindow = 20

    private(set) var visits: [Visit] = []

    /// Notes that you're at `visit` now. Being somewhere again moves it up rather than adding it twice.
    mutating func record(_ visit: Visit) {
        var visit = visit
        if let index = visits.firstIndex(where: { $0.windowID == visit.windowID && Self.isSameTab($0.tab, visit.tab) }) {
            let earlier = visits.remove(at: index)
            if let earlierTab = earlier.tab, var tab = visit.tab {
                // Accessibility only says the title: keep the address Lightswitch knew. Its title has the browser's name
                // after the tab's, which tells tabs apart better, so keep that too.
                tab.url = tab.url ?? earlierTab.url
                if earlierTab.title.hasPrefix(tab.title + " - ") { tab.title = earlierTab.title }
                visit.tab = tab
            } else if visit.tab == nil {
                visit.tab = earlier.tab
            }
        }
        visits.insert(visit, at: 0)

        var counts: [CGWindowID: Int] = [:]
        visits = visits.filter { visit in
            let count = counts[visit.windowID, default: 0]
            guard count < Self.tabsPerWindow, count > 0 || counts.count < Self.windows else { return false }
            counts[visit.windowID] = count + 1
            return true
        }
    }

    private static func isSameTab(_ a: VisitedTab?, _ b: VisitedTab?) -> Bool {
        guard let a, let b else { return true }
        return a.isSame(as: b)
    }

    mutating func forget(pid: pid_t) {
        visits.removeAll { $0.pid == pid }
    }

    /// Forgets being on `tab`, which was closed, in `window` if known, so the visit before it counts instead.
    mutating func forget(_ tab: VisitedTab, of pid: pid_t, in window: CGWindowID?) {
        visits.removeAll { $0.pid == pid && (window == nil || $0.windowID == window) && $0.tab?.isSame(as: tab) == true }
    }

    /// Moves the last window you were in, other than `current`, to just below it and marks it to be preselected, with
    /// the tab you left it on. Windows closed or put away since are passed over. One the list doesn't have, such as
    /// another window of the same app on another Space, comes from `unlisted`. The window you're in is marked too, with
    /// the tabs you were on in it since you came from that window: the switcher preselects one of those instead if it
    /// can still find it.
    func markPrevious(in items: inout [WindowItem], current: CGWindowID?, unlisted: (Visit) -> WindowItem?) {
        var currentTabs: [VisitedTab] = []
        var previous: (item: WindowItem, listed: Int?)?
        var passedOver = Set<CGWindowID>() // a window comes up once for each of its tabs
        for visit in visits {
            if visit.windowID == current {
                if let tab = visit.tab { currentTabs.append(tab) }
                continue
            }
            guard passedOver.insert(visit.windowID).inserted else { continue }
            let listed = items.firstIndex { $0.windowID == visit.windowID }
            guard var item = listed.map({ items[$0] }) ?? unlisted(visit), !item.isMinimized, !item.isAppHidden else { continue }
            item.isPrevious = true
            item.visitedTabs = visit.tab.map { [$0] } ?? []
            previous = (item, listed)
            break
        }
        if let index = current.flatMap({ id in items.firstIndex { $0.windowID == id } }) {
            items[index].isCurrent = true
            items[index].visitedTabs = currentTabs
        }
        guard let previous else { return }
        if let listed = previous.listed { items.remove(at: listed) }
        let below = current.flatMap { id in items.firstIndex { $0.windowID == id } }.map { $0 + 1 } ?? 0
        items.insert(previous.item, at: below)
    }
}

extension WindowList {
    private static var history = VisitHistory()
    private static var observers: [pid_t: AXObserver] = [:]
    /// The window of each browser whose title is watched: the one you were in last. Its title follows its current tab,
    /// so a change there is you switching tabs, or the page changing its own title, which the switcher sorts out.
    private static var titleWatched: [pid_t: AXUIElement] = [:]
    private static var pendingVisit: DispatchWorkItem?
    private static var pendingSince = Date.distantPast

    /// Lightswitch switched to `tab` in `window`, or read that it's the tab you're on there. Unlike Accessibility, it
    /// knows the tab's address, which finds the tab again after its page changes its title.
    static func visited(_ tab: VisitedTab, in window: WindowItem) {
        guard Accessibility.isTrusted, let element = window.element, window.windowID != 0 else { return }
        remember(VisitHistory.Visit(pid: window.pid, windowID: window.windowID, element: element, tab: tab))
    }

    /// `tab` was closed from the switcher.
    static func closed(_ tab: VisitedTab, of pid: pid_t, in window: WindowItem?) {
        history.forget(tab, of: pid, in: window.flatMap { $0.windowID == 0 ? nil : $0.windowID })
    }

    /// Hears when the app's focused or main window changes, so switching between its windows counts too.
    private static func watchWindows(of app: NSRunningApplication) {
        let pid = app.processIdentifier
        guard observers[pid] == nil, pid != getpid(), app.activationPolicy == .regular, Accessibility.isTrusted else { return }
        var observer: AXObserver?
        guard AXObserverCreate(pid, { _, element, notification, _ in WindowList.windowChanged(element, notification) },
                               &observer) == .success,
              let observer else { return }
        let axApp = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(axApp, 0.3)
        let added = [kAXFocusedWindowChangedNotification, kAXMainWindowChangedNotification].filter {
            AXObserverAddNotification(observer, axApp, $0 as CFString, nil) == .success
        }
        // Not while the app is still starting up. Activating it tries again.
        guard !added.isEmpty else { return }
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
        observers[pid] = observer
    }

    /// Hears when a browser window you're in changes its title, which it does when you switch tabs in it.
    private static func watchTitle(of visit: VisitHistory.Visit) {
        guard let observer = observers[visit.pid] else { return }
        if let watched = titleWatched[visit.pid] {
            if CFEqual(watched, visit.element) { return }
            AXObserverRemoveNotification(observer, watched, kAXTitleChangedNotification as CFString)
            titleWatched[visit.pid] = nil
        }
        let result = AXObserverAddNotification(observer, visit.element, kAXTitleChangedNotification as CFString, nil)
        if result == .success || result == .notificationAlreadyRegistered { titleWatched[visit.pid] = visit.element }
    }

    private static func windowChanged(_ element: AXUIElement, _ notification: CFString) {
        // A browser window you were in can change its title after you've gone to another app.
        if notification as String == kAXTitleChangedNotification {
            var pid: pid_t = 0
            guard AXUIElementGetPid(element, &pid) == .success,
                  pid == NSWorkspace.shared.frontmostApplication?.processIdentifier else { return }
        }
        recordVisitSoon()
    }

    private static func stopWatchingWindows(of pid: pid_t) {
        if let observer = observers.removeValue(forKey: pid) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer), .commonModes)
        }
        titleWatched[pid] = nil
        history.forget(pid: pid)
    }

    /// Notes where you are once a switch has settled, so its in-between states don't count. A page that keeps changing
    /// its title can't put that off for more than half a second.
    private static func recordVisitSoon() {
        if pendingVisit != nil {
            guard Date().timeIntervalSince(pendingSince) < 0.5 else { return } // it's due as it is
            pendingVisit?.cancel()
        } else {
            pendingSince = Date()
        }
        let work = DispatchWorkItem {
            pendingVisit = nil
            guard Accessibility.isTrusted, let app = NSWorkspace.shared.frontmostApplication, app.processIdentifier != getpid(),
                  let visit = windowYoureIn(of: app.processIdentifier, readsTab: BrowserTabs.isBrowser(app)) else { return }
            remember(visit)
        }
        pendingVisit = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: work)
    }

    private static func remember(_ visit: VisitHistory.Visit) {
        history.record(visit)
        if visit.tab != nil { watchTitle(of: visit) }
    }

    /// The app's focused window, or its main window while a panel or the like has focus. With `readsTab`, for a
    /// browser, its title too, which says which tab it's on.
    private static func windowYoureIn(of pid: pid_t, readsTab: Bool) -> VisitHistory.Visit? {
        let axApp = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(axApp, 0.3)
        for name in [kAXFocusedWindowAttribute, kAXMainWindowAttribute] {
            guard let value = attribute(axApp, name), CFGetTypeID(value) == AXUIElementGetTypeID() else { continue }
            let window = value as! AXUIElement
            AXUIElementSetMessagingTimeout(window, 0.3)
            let subrole = attribute(window, kAXSubroleAttribute) as? String
            guard subrole == kAXStandardWindowSubrole || subrole == kAXDialogSubrole else { continue }
            var windowID: CGWindowID = 0
            _AXUIElementGetWindow(window, &windowID)
            guard windowID != 0 else { continue }
            let title = readsTab ? attribute(window, kAXTitleAttribute) as? String ?? "" : ""
            return VisitHistory.Visit(pid: pid, windowID: windowID, element: window,
                                      tab: title.isEmpty ? nil : VisitedTab(title: title))
        }
        return nil
    }

    private static func unlistedRow(for visit: VisitHistory.Visit, apps: [AppInfo]) -> WindowItem? {
        guard let app = apps.first(where: { $0.pid == visit.pid }) else { return nil } // quit since
        AXUIElementSetMessagingTimeout(visit.element, 0.3)
        // Closed since? Closing a window usually invalidates its element; it's never ordered in any more.
        guard attribute(visit.element, kAXRoleAttribute) != nil, OrderedIn.any([visit.windowID]) ?? true else { return nil }
        return row(for: visit.element, windowID: visit.windowID, id: "\(app.pid)-\(visit.windowID)-visited", of: app)
    }
}

// MARK: Closing windows

extension WindowList {
    enum CloseOutcome {
        case closed
        /// Its close button was pressed but the window stayed, for example behind a "Save changes?" sheet.
        case stillOpen
        /// It has no close button, or one that's turned off.
        case notClosable
    }

    /// Presses the window's close button, as clicking it would, then calls back on the main thread with what happened.
    /// A window that's still there shortly after is left for the user to deal with.
    static func close(_ item: WindowItem, completion: @escaping @MainActor (CloseOutcome) -> Void) {
        DispatchQueue.global(qos: .userInitiated).async {
            var outcome = CloseOutcome.notClosable
            if let window = item.element, let value = attribute(window, kAXCloseButtonAttribute),
               CFGetTypeID(value) == AXUIElementGetTypeID() {
                let button = value as! AXUIElement
                AXUIElementSetMessagingTimeout(button, 0.3)
                // An app that asks before closing with an alert of its own doesn't answer until the user has.
                let pressed = attribute(button, kAXEnabledAttribute) as? Bool != false
                    && [.success, .cannotComplete].contains(AXUIElementPerformAction(button, kAXPressAction as CFString))
                if pressed {
                    outcome = .stillOpen
                    let deadline = Date() + 0.5
                    repeat {
                        if !isOpen(window, id: item.windowID, pid: item.pid) {
                            outcome = .closed
                            break
                        }
                        usleep(50_000)
                    } while Date() < deadline
                }
            }
            DispatchQueue.main.async { completion(outcome) }
        }
    }

    /// Whether a window is still open. Closing one usually invalidates its element; an app that keeps a closed window
    /// around takes it out of its list of windows and orders it out.
    private static func isOpen(_ window: AXUIElement, id: CGWindowID, pid: pid_t) -> Bool {
        var role: CFTypeRef?
        switch AXUIElementCopyAttributeValue(window, kAXRoleAttribute as CFString, &role) {
        case .success: break
        case .invalidUIElement: return false
        default: return true // busy, perhaps asking the user something
        }
        let axApp = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(axApp, 0.3)
        if let windows = attribute(axApp, kAXWindowsAttribute) as? [AXUIElement], windows.contains(where: { CFEqual($0, window) }) {
            return true
        }
        // The list only has this Space's windows and minimized ones.
        return id == 0 || OrderedIn.any([id]) != false
    }
}
