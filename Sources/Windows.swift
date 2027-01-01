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
/// keep around, or the windows of hidden apps. A window that is ordered in but not on screen is on a Space that isn't
/// showing, or in full screen.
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

/// The elements of windows on Spaces that aren't showing and in full screen. Accessibility leaves those out of an app's
/// list of windows, but their elements still work once Lightswitch has them: from the list, while it was on their
/// Space, from you being in them, or else from going through the app's element IDs until they turn up, as AltTab
/// does. Thread-safe.
private enum OtherSpaces {
    /// Makes an element from a remote token: pid, 0, "coco", then the element's ID in its app. IDs start at 0 and
    /// go up as the app hands out elements, so a window's is usually in the first few hundred, or thousands.
    private typealias CreateWithRemoteToken = @convention(c) (CFData) -> Unmanaged<AXUIElement>?
    private static let createWithRemoteToken = privateFunction("_AXUIElementCreateWithRemoteToken", as: CreateWithRemoteToken.self)
    /// A search that hasn't found its windows by then gives up on them, until other windows go missing too.
    private static let searchTime: TimeInterval = 1

    private static let lock = NSLock()
    /// Each app's window elements by window ID, by pid.
    private static var known: [pid_t: [CGWindowID: AXUIElement]] = [:]
    /// Each app's search that ran out of time before it found all its windows, to carry on with.
    private static var searches: [pid_t: Search] = [:]
    private static var searching: Set<pid_t> = []
    /// Apps forgotten while a search of theirs was still running, whose results mustn't be kept.
    private static var forgottenWhileSearching: Set<pid_t> = []

    private struct Search {
        var windowIDs: Set<CGWindowID>
        var nextID: UInt64 = 0
        var spent: TimeInterval = 0
    }

    /// Keeps `windows`' elements. `existing` is all the app's windows, if known, so the ones that have gone since can
    /// be forgotten.
    static func remember(_ windows: [CGWindowID: AXUIElement], of pid: pid_t, existing: Set<CGWindowID>? = nil) {
        lock.lock()
        known[pid, default: [:]].merge(windows) { _, new in new }
        if let existing { known[pid] = known[pid]?.filter { existing.contains($0.key) } }
        lock.unlock()
    }

    static func forget(_ windowID: CGWindowID, of pid: pid_t) {
        lock.lock()
        known[pid]?[windowID] = nil
        lock.unlock()
    }

    static func forget(pid: pid_t) {
        lock.lock()
        known[pid] = nil
        searches[pid] = nil
        if searching.contains(pid) { forgottenWhileSearching.insert(pid) }
        lock.unlock()
    }

    /// Of `windowIDs`, the ones whose elements are known, with any others found in `budget` seconds of searching.
    static func elements(for windowIDs: [CGWindowID], of pid: pid_t, searchingFor budget: TimeInterval) -> [CGWindowID: AXUIElement] {
        lock.lock()
        var found = known[pid]?.filter { windowIDs.contains($0.key) } ?? [:]
        lock.unlock()
        let missing = Set(windowIDs).subtracting(found.keys)
        if !missing.isEmpty, budget > 0 {
            found.merge(search(for: missing, of: pid, budget: budget)) { known, _ in known }
        }
        return found
    }

    /// Whether some of `windowIDs` aren't known, other than ones a search has given up on.
    static func lacks(_ windowIDs: [CGWindowID], of pid: pid_t) -> Bool {
        lock.lock()
        defer { lock.unlock() }
        let missing = Set(windowIDs.filter { known[pid]?[$0] == nil })
        guard !missing.isEmpty else { return false }
        guard let search = searches[pid], search.spent >= searchTime else { return true }
        return !missing.isSubset(of: search.windowIDs)
    }

    /// Goes through `pid`'s element IDs for the windows `windowIDs` for up to `budget` seconds, carrying on from where
    /// the last search stopped if it was for these windows too. One answer per ID, so it's quick for an app that
    /// answers, but it is a message to the app each time: it runs only for windows that haven't turned up otherwise,
    /// one search per app at a time, and gives up after `searchTime` in all.
    private static func search(for windowIDs: Set<CGWindowID>, of pid: pid_t, budget: TimeInterval) -> [CGWindowID: AXUIElement] {
        guard let createWithRemoteToken, let token = CFDataCreateMutable(nil, 20) else { return [:] }
        lock.lock()
        var search = searches[pid].flatMap { windowIDs.isSubset(of: $0.windowIDs) ? $0 : nil } ?? Search(windowIDs: windowIDs)
        guard search.spent < searchTime, searching.insert(pid).inserted else {
            lock.unlock()
            return [:]
        }
        lock.unlock()

        CFDataSetLength(token, 20)
        let bytes = UnsafeMutableRawPointer(CFDataGetMutableBytePtr(token)!)
        bytes.storeBytes(of: pid, as: pid_t.self)
        bytes.storeBytes(of: 0, toByteOffset: 4, as: Int32.self)
        bytes.storeBytes(of: 0x636f_636f, toByteOffset: 8, as: Int32.self)
        var remaining = windowIDs
        var found: [CGWindowID: AXUIElement] = [:]
        var id = search.nextID
        let start = ProcessInfo.processInfo.systemUptime
        while !remaining.isEmpty, ProcessInfo.processInfo.systemUptime - start < budget {
            bytes.storeBytes(of: id, toByteOffset: 12, as: UInt64.self)
            guard let element = createWithRemoteToken(token)?.takeRetainedValue() else {
                id += 1
                continue
            }
            AXUIElementSetMessagingTimeout(element, 0.1)
            var windowID: CGWindowID = 0
            // Busy: try this ID again next time.
            if _AXUIElementGetWindow(element, &windowID) == .cannotComplete { break }
            id += 1
            // Everything in a window answers with its window's ID, so it has to be the window itself.
            var role: CFTypeRef?
            guard remaining.contains(windowID),
                  AXUIElementCopyAttributeValue(element, kAXRoleAttribute as CFString, &role) == .success,
                  role as? String == kAXWindowRole else { continue }
            found[windowID] = element
            remaining.remove(windowID)
        }
        search.windowIDs = remaining
        search.nextID = id
        search.spent += ProcessInfo.processInfo.systemUptime - start

        lock.lock()
        searching.remove(pid)
        if forgottenWhileSearching.remove(pid) == nil {
            known[pid, default: [:]].merge(found) { _, new in new }
            searches[pid] = remaining.isEmpty ? nil : search
        }
        lock.unlock()
        return found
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
    var isMinimized: Bool
    var isAppHidden: Bool
    var icon: NSImage?
    /// 0 for a row that stands for the app.
    var windowID: CGWindowID = 0
    /// What the browser's scripting calls the window, if its Accessibility element says.
    var browserWindowID: String?
    /// The window you were in before the one you're in now, which the switcher preselects.
    var isPrevious = false
    /// The window you're in.
    var isCurrent = false
    /// For a browser window, the tabs you were on in it, most recent first: in the window you're in, the ones since you
    /// came from the previous window; in that one, the tab you left it on.
    var visitedTabs: [VisitedTab] = []

    var displayTitle: String { title.isEmpty ? appName : title }

    var badge: String? {
        if isMinimized { return "Minimized" }
        if isAppHidden { return "Hidden" }
        return element == nil ? "App" : nil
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
            recentPIDs.removeAll { $0 == app.processIdentifier }
            BrowserTabs.forget(pid: app.processIdentifier)
            stopWatchingWindows(of: app.processIdentifier)
        }
        center.addObserver(forName: NSWorkspace.activeSpaceDidChangeNotification, object: nil, queue: .main) { _ in
            lookAroundSoon()
        }
        lookAroundSoon()
    }

    private static var pendingLookAround: DispatchWorkItem?
    private static let lookingAround = DispatchQueue(label: "Lightswitch.looking-around", qos: .utility)

    /// At launch and after a Space change: keeps the elements of the windows on the Space you're on while
    /// Accessibility lists them, and looks for windows elsewhere that haven't turned up yet, so the switcher has them
    /// when it opens. Apps whose windows are all known are left alone.
    private static func lookAroundSoon() {
        pendingLookAround?.cancel()
        let work = DispatchWorkItem {
            pendingLookAround = nil
            let access = Accessibility.access
            guard access != .nothing else { return }
            let apps = NSWorkspace.shared.runningApplications.filter {
                $0.activationPolicy == .regular && $0.processIdentifier != getpid() && !$0.isTerminated && !$0.isHidden
                    && Accessibility.allows($0.bundleIdentifier, given: access)
            }.map { AppInfo(pid: $0.processIdentifier, name: $0.localizedName ?? "Unknown", isHidden: false, recency: 0) }
            lookingAround.async {
                let windowServer = windowServerWindows(of: Set(apps.map(\.pid)))
                DispatchQueue.concurrentPerform(iterations: apps.count) { i in
                    let pid = apps[i].pid
                    let elsewhere = windowServer.elsewhere[pid] ?? []
                    guard OtherSpaces.lacks((windowServer.onScreen[pid] ?? []) + elsewhere, of: pid) else { return }
                    _ = windows(of: apps[i], elsewhere: elsewhere, existing: windowServer.all[pid], searchingFor: 0.25)
                }
            }
        }
        pendingLookAround = work
        // Once the switch has settled.
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5, execute: work)
    }

    private struct AppInfo {
        let pid: pid_t
        let name: String
        let isHidden: Bool
        /// 0 for the app used last.
        let recency: Int
        var bundleID: String?
    }

    /// An app's windows that Accessibility could reach.
    private struct AppWindows {
        /// The app's own list of windows, which only has the ones on this Space and minimized ones, with its main
        /// window first, wherever that is.
        var listed: [WindowItem] = []
        /// Its other windows on other Spaces and in full screen, the ones you were in most recently first.
        var elsewhere: [WindowItem] = []
    }

    /// What the window server says about every app's normal-level windows.
    private struct WindowServerWindows {
        /// The stacking order of the windows on screen, front first.
        var stacking: [CGWindowID: Int] = [:]
        /// Each app's windows on screen, by pid.
        var onScreen: [pid_t: [CGWindowID]] = [:]
        /// Each app's windows that aren't on screen, from every Space, by pid.
        var offScreen: [pid_t: [CGWindowID]] = [:]
        /// Of those, the ones on a Space that isn't showing or in full screen, by pid. None if the window server
        /// won't say.
        var elsewhere: [pid_t: [CGWindowID]] = [:]
        /// All of each app's windows, by pid.
        var all: [pid_t: Set<CGWindowID>] = [:]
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
                recency: recent.firstIndex(of: app.processIdentifier) ?? (recent.count + index),
                bundleID: app.bundleIdentifier
            )
        }
        let icons = Dictionary(running.map { ($0.processIdentifier, $0.icon) }, uniquingKeysWith: { a, _ in a })
        // The panel never activates Lightswitch, so the frontmost app is still the one you're in.
        let frontmost = NSWorkspace.shared.frontmostApplication.flatMap { $0.processIdentifier == getpid() ? nil : $0 }
        if let frontmost { watchWindows(of: frontmost) } // in case that failed when it was activated
        let readsTab = frontmost.map(BrowserTabs.reads) ?? false
        let visited = history
        let access = Accessibility.access
        let readable = frontmost.flatMap { Accessibility.allows($0.bundleIdentifier, given: access) ? $0 : nil }

        DispatchQueue.global(qos: .userInteractive).async {
            let windowServer = windowServerWindows(of: Set(apps.map(\.pid)))
            let visitOrder = visited.windowOrder
            var perApp = [AppWindows](repeating: AppWindows(), count: apps.count)
            let lock = NSLock()
            DispatchQueue.concurrentPerform(iterations: access == .nothing ? 0 : apps.count) { i in
                guard Accessibility.allows(apps[i].bundleID, given: access) else { return }
                let pid = apps[i].pid
                // Windows elsewhere that Lightswitch hasn't come across yet get a short search; one that runs out
                // of time carries on the next time.
                let found = windows(of: apps[i], elsewhere: windowServer.elsewhere[pid] ?? [], existing: windowServer.all[pid],
                                    visitOrder: visitOrder, searchingFor: 0.05)
                lock.lock()
                perApp[i] = found
                lock.unlock()
            }
            var items = arrange(perApp, of: apps, windowServer: windowServer)
            let current = readable.flatMap { windowYoureIn(of: $0.processIdentifier, readsTab: readsTab) }
            visited.markPrevious(in: &items, current: current?.windowID) { unlistedRow(for: $0, apps: apps) }

            DispatchQueue.main.async {
                // Only if you're still in that app: a fetch that took a while mustn't put back a window you've left
                // since, or one of an app that has quit.
                if let current, NSWorkspace.shared.frontmostApplication?.processIdentifier == current.pid { remember(current) }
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
    /// recently. Its main window, the one it used last, comes before its windows here too, and its other windows
    /// elsewhere after them. Minimized windows, hidden apps and apps without windows were put away and stay below all
    /// the on-screen windows.
    private static func arrange(_ perApp: [AppWindows], of apps: [AppInfo], windowServer: WindowServerWindows) -> [WindowItem] {
        var onScreen: [(z: Int, recency: Int, item: WindowItem)] = []
        // Keyed by app recency, then the app's own row before its windows. Those that lead go before their app's
        // windows on screen.
        var elsewhere: [(key: (Int, Int), leads: Bool, item: WindowItem)] = []
        var putAway: [(key: (Int, Int), item: WindowItem)] = []

        for (appIndex, app) in apps.enumerated() {
            let found = perApp[appIndex]
            var hasWindowToShow = false
            for (windowIndex, window) in (found.listed + found.elsewhere).enumerated() {
                let key = (app.recency, 1 + windowIndex)
                if window.isMinimized || app.isHidden {
                    putAway.append((key, window))
                } else if let z = windowServer.stacking[window.windowID] {
                    onScreen.append((z, app.recency, window))
                    hasWindowToShow = true
                } else {
                    // The app's list only has its main window from elsewhere.
                    elsewhere.append((key, windowIndex < found.listed.count, window))
                    hasWindowToShow = true
                }
            }
            guard !hasWindowToShow else { continue }

            // A row for the app itself, which activating takes to a Space with its windows if it has some there that
            // Accessibility couldn't reach. An app with minimized windows only is listed by those. If the window
            // server won't say, an app without windows we could reach is taken to have some elsewhere.
            let isEmpty = found.listed.isEmpty
            let isElsewhere = !app.isHidden && (OrderedIn.any(windowServer.offScreen[app.pid] ?? []) ?? isEmpty)
            guard isElsewhere || isEmpty else { continue }
            let item = WindowItem(id: "app-\(app.pid)", pid: app.pid, appName: app.name, title: "",
                                  element: nil, isMinimized: false, isAppHidden: app.isHidden)
            if isElsewhere {
                elsewhere.append(((app.recency, 0), true, item))
            } else {
                putAway.append(((app.recency, 0), item))
            }
        }

        onScreen.sort { $0.z < $1.z }
        elsewhere.sort { $0.key < $1.key }
        // An app's windows on screen still to come, which its windows elsewhere that don't lead wait for.
        var toCome = Dictionary(onScreen.map { ($0.item.pid, 1) }, uniquingKeysWith: +)
        var arranged: [WindowItem] = []
        for window in onScreen {
            func goesBefore(_ entry: (key: (Int, Int), leads: Bool, item: WindowItem)) -> Bool {
                (entry.key.0 < window.recency || entry.key.0 == window.recency && entry.leads)
                    && (entry.leads || toCome[entry.item.pid, default: 0] == 0)
            }
            arranged += elsewhere.filter(goesBefore).map(\.item)
            elsewhere.removeAll(where: goesBefore)
            arranged.append(window.item)
            toCome[window.item.pid, default: 0] -= 1
        }
        let rest = (elsewhere.map { ($0.key, $0.item) } + putAway).sorted { $0.key < $1.key }
        return arranged + rest.map(\.item)
    }

    /// About the windows of the apps `pids`.
    private static func windowServerWindows(of pids: Set<pid_t>) -> WindowServerWindows {
        var windows = WindowServerWindows()
        let onScreen: CGWindowListOption = [.optionOnScreenOnly, .excludeDesktopElements]
        for (index, info) in (CGWindowListCopyWindowInfo(onScreen, kCGNullWindowID) as? [[String: Any]] ?? []).enumerated() {
            if let id = info[kCGWindowNumber as String] as? CGWindowID { windows.stacking[id] = index }
        }
        let all: CGWindowListOption = [.optionAll, .excludeDesktopElements]
        for info in CGWindowListCopyWindowInfo(all, kCGNullWindowID) as? [[String: Any]] ?? [] {
            guard info[kCGWindowLayer as String] as? Int == 0,
                  let id = info[kCGWindowNumber as String] as? CGWindowID,
                  let pid = info[kCGWindowOwnerPID as String] as? pid_t, pids.contains(pid)
            else { continue }
            windows.all[pid, default: []].insert(id)
            guard windows.stacking[id] == nil else {
                windows.onScreen[pid, default: []].append(id)
                continue
            }
            windows.offScreen[pid, default: []].append(id)
            // A window in full screen comes with a see-through strip for its title bar.
            var bounds = CGRect.zero
            if let dictionary = info[kCGWindowBounds as String] as? NSDictionary {
                CGRectMakeWithDictionaryRepresentation(dictionary, &bounds)
            }
            if info[kCGWindowAlpha as String] as? Double ?? 1 > 0, bounds.width >= 50, bounds.height >= 50,
               OrderedIn.any([id]) == true {
                windows.elsewhere[pid, default: []].append(id)
            }
        }
        return windows
    }

    /// The app's windows that Accessibility lists, and of `elsewhere`, the ones it doesn't, as far as they can be
    /// reached: they're looked for for up to `budget` seconds if they haven't turned up before. `existing` is all the
    /// app's windows, so the ones that have gone since can be forgotten.
    private static func windows(of app: AppInfo, elsewhere: [CGWindowID] = [], existing: Set<CGWindowID>? = nil,
                                visitOrder: [CGWindowID: Int] = [:], searchingFor budget: TimeInterval = 0) -> AppWindows {
        // Don't let a hung app stall the switcher. The timeout is per element, so every window gets one too.
        let axApp = AXUIElementCreateApplication(app.pid)
        AXUIElementSetMessagingTimeout(axApp, 0.3)
        guard var windows = attribute(axApp, kAXWindowsAttribute) as? [AXUIElement] else { return AppWindows() }
        // The list only has this Space's windows and minimized ones, but the main window, the one used last, can be
        // reached even when it's on another Space or in full screen.
        if let main = attribute(axApp, kAXMainWindowAttribute), CFGetTypeID(main) == AXUIElementGetTypeID() {
            windows.insert(main as! AXUIElement, at: 0)
        }

        var found = AppWindows()
        var seen = Set<CGWindowID>()
        var listed: [CGWindowID: AXUIElement] = [:]
        for (index, window) in windows.enumerated() {
            AXUIElementSetMessagingTimeout(window, 0.3)
            var windowID: CGWindowID = 0
            _AXUIElementGetWindow(window, &windowID)
            guard windowID == 0 || seen.insert(windowID).inserted else { continue } // the main window, listed again
            if windowID != 0 { listed[windowID] = window }
            guard isWindow(window) else { continue }
            found.listed.append(row(for: window, windowID: windowID, id: "\(app.pid)-\(windowID)-\(index)", of: app))
        }
        // Kept for when they're on a Space that isn't showing.
        OtherSpaces.remember(listed, of: app.pid, existing: existing)

        let missing = elsewhere.filter { !seen.contains($0) }
        guard !missing.isEmpty else { return found }
        let elements = OtherSpaces.elements(for: missing, of: app.pid, searchingFor: budget)
        found.elsewhere = missing.compactMap { windowID -> WindowItem? in
            guard let window = elements[windowID] else { return nil }
            AXUIElementSetMessagingTimeout(window, 0.3)
            guard isWindow(window) else {
                OtherSpaces.forget(windowID, of: app.pid) // perhaps the app made a new element for it
                return nil
            }
            return row(for: window, windowID: windowID, id: "\(app.pid)-\(windowID)-elsewhere", of: app)
        }
        // Stable, so windows you haven't been in keep the window server's order.
        found.elsewhere = found.elsewhere.enumerated()
            .sorted { (visitOrder[$0.element.windowID] ?? .max, $0.offset) < (visitOrder[$1.element.windowID] ?? .max, $1.offset) }
            .map(\.element)
        return found
    }

    /// Whether `element` is a window to list, rather than, say, a panel.
    private static func isWindow(_ element: AXUIElement) -> Bool {
        let subrole = attribute(element, kAXSubroleAttribute) as? String
        return subrole == kAXStandardWindowSubrole || subrole == kAXDialogSubrole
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
            windowID: windowID,
            browserWindowID: BrowserTabs.namesWindows(app.bundleID)
                ? (attribute(window, kAXIdentifierAttribute) as? String).flatMap(BrowserTabs.windowID(inIdentifier:)) : nil
        )
    }

    /// The app's front window as a row `focus` can raise, or an app-only row if Accessibility can't see one.
    static func frontWindow(of pid: pid_t) -> WindowItem {
        let app = NSRunningApplication(processIdentifier: pid)
        let info = AppInfo(pid: pid, name: app?.localizedName ?? "Unknown", isHidden: app?.isHidden ?? false, recency: 0)
        return (Accessibility.allows(app?.bundleIdentifier) ? windows(of: info).listed.first : nil)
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
        let element = AXUIElementCreateApplication(item.pid)
        AXUIElementSetMessagingTimeout(element, 0.3) // it may hang
        let madeFrontmost = Accessibility.allows(app?.bundleIdentifier) && AXUIElementSetAttributeValue(
            element, kAXFrontmostAttribute as CFString, kCFBooleanTrue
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

    /// Each window's place among the windows you've been in, the most recent first.
    var windowOrder: [CGWindowID: Int] {
        var order: [CGWindowID: Int] = [:]
        for visit in visits where order[visit.windowID] == nil { order[visit.windowID] = order.count }
        return order
    }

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
        visits.removeAll { visit in
            guard visit.pid == pid, window == nil || visit.windowID == window, let visited = visit.tab else { return false }
            return visited.isSame(as: tab) || visited.url != nil && visited.url == tab.url // whatever its title was then
        }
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
        guard let element = window.element, window.windowID != 0, Accessibility.access != .nothing else { return }
        remember(VisitHistory.Visit(pid: window.pid, windowID: window.windowID, element: element, tab: tab))
    }

    /// `tab` was closed from the switcher.
    static func closed(_ tab: VisitedTab, of pid: pid_t, in window: WindowItem?) {
        history.forget(tab, of: pid, in: window.flatMap { $0.windowID == 0 ? nil : $0.windowID })
    }

    /// Hears when the app's focused or main window changes, so switching between its windows counts too.
    private static func watchWindows(of app: NSRunningApplication) {
        let pid = app.processIdentifier
        guard observers[pid] == nil, pid != getpid(), app.activationPolicy == .regular,
              Accessibility.allows(app.bundleIdentifier) else { return }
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
        OtherSpaces.forget(pid: pid)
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
            guard let app = NSWorkspace.shared.frontmostApplication, app.processIdentifier != getpid(),
                  Accessibility.allows(app.bundleIdentifier),
                  let visit = windowYoureIn(of: app.processIdentifier, readsTab: BrowserTabs.reads(app)) else { return }
            remember(visit)
        }
        pendingVisit = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15, execute: work)
    }

    private static func remember(_ visit: VisitHistory.Visit) {
        history.record(visit)
        OtherSpaces.remember([visit.windowID: visit.element], of: visit.pid)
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

// MARK: Minimizing windows

extension WindowList {
    /// Minimizes the window, then calls back on the main thread with whether it did. One in full screen can't be, nor one
    /// whose minimize button is turned off.
    static func minimize(_ item: WindowItem, completion: @escaping @MainActor (Bool) -> Void) {
        DispatchQueue.global(qos: .userInitiated).async {
            var isMinimized = false
            if let window = item.element, canMinimize(window) {
                AXUIElementSetAttributeValue(window, kAXMinimizedAttribute as CFString, kCFBooleanTrue)
                // It only says so once it's in the Dock, which takes about half a second.
                let deadline = Date() + 2
                repeat {
                    isMinimized = attribute(window, kAXMinimizedAttribute) as? Bool ?? false
                    if isMinimized { break }
                    usleep(50_000)
                } while Date() < deadline
            }
            DispatchQueue.main.async { completion(isMinimized) }
        }
    }

    private static func canMinimize(_ window: AXUIElement) -> Bool {
        if attribute(window, "AXFullScreen") as? Bool == true { return false }
        // Some windows that draw their own title bar have no button, but minimize all the same.
        guard let value = attribute(window, kAXMinimizeButtonAttribute), CFGetTypeID(value) == AXUIElementGetTypeID() else { return true }
        let button = value as! AXUIElement
        AXUIElementSetMessagingTimeout(button, 0.3)
        return attribute(button, kAXEnabledAttribute) as? Bool != false
    }
}
