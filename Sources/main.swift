import AppKit
import ServiceManagement

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate, NSMenuItemValidation {
    private static let loginItemOffKey = "launchAtLoginTurnedOff"
    private static let loginItemPathKey = "launchAtLoginPath"

    private let model = SwitcherModel()
    private var panel: SwitcherPanel!
    private var shortcut = Shortcut.saved
    private var hotKey: HotKey?
    private let recorder = ShortcutRecorder()
    private let welcome = WelcomeWindow()
    private var shortcutWatch: Timer?
    private var statusItem: NSStatusItem!
    private var showItem: NSMenuItem!
    private var shortcutItem: NSMenuItem!
    private var loginItem: NSMenuItem!
    private var permissionItem: NSMenuItem!
    private var updatesItem: NSMenuItem!
    /// Browsers whose tabs are still being read for this opening, and the window list if it's waiting for them.
    private var tabReads: Set<pid_t> = [] {
        didSet { model.unreadBrowsers = tabReads }
    }
    private var heldWindows: [WindowItem]?
    /// Each browser's tab closes in this opening, by pid, so a slow window fetch for an earlier one can't put back a tab
    /// a later one closed.
    private var tabCloses: [pid_t: Int] = [:]
    /// Apps told to hide that haven't yet.
    private var hiding: Set<pid_t> = []
    private var panelX: CGFloat = 0
    private var panelTop: CGFloat = 0

    func applicationDidFinishLaunching(_ notification: Notification) {
        panel = SwitcherPanel(model: model)
        model.onConfirm = { [weak self] item in self?.confirm(item) }
        model.onSwitchToTab = { [weak self] tab, window in self?.switchTo(tab, window: window) }
        model.onOpen = { [weak self] app in self?.open(app) }
        model.onOpenPage = { [weak self] url, browser in self?.open(url, in: browser) }
        model.onCancel = { [weak self] in self?.hide() }
        model.onHeightChange = { [weak self] height in self?.resize(to: height) }
        recorder.onRecord = { [weak self] shortcut in self?.use(shortcut) }

        #if DEMO
        // `./build.sh demo`: play a scripted session with sample windows for screen recordings.
        Demo.run(app: self)
        #else
        Accessibility.start(hasRunBefore: welcome.isCompleted)
        Browser.carryOver(hasRunBefore: welcome.isCompleted)
        // Not in demo recordings, which mustn't show yours.
        model.pins = Pin.saved
        model.onPinsChange = { Pin.save($0) }
        model.onPermissionNotice = { [weak self] notice in self?.act(on: notice) }
        model.onSuggest = { [weak self] engine, text in
            // Nothing's sent anymore once the panel has closed.
            self?.panel.isVisible == true ? await engine.suggestions(for: text) : []
        }
        registerHotKey()
        WindowList.startTrackingRecency()
        InstalledApps.onUpdate = { [weak self] in
            // A rescan that finishes while the panel is open (opening it starts one when the list is stale).
            guard let self, self.panel.isVisible else { return }
            self.model.apps = InstalledApps.launchable
        }
        InstalledApps.refreshIfStale()
        BrowserHistory.onUpdate = { [weak self] in
            guard let self, self.panel.isVisible else { return }
            self.model.pages = BrowserHistory.pages
        }
        BrowserHistory.refresh()
        BrowserTabs.onUpdate = { [weak self] pid, tabs in
            // Possibly from a read started by an earlier opening that took a while; it's still recent.
            guard let self, self.panel.isVisible else { return }
            if let tabs { self.model.setTabs(tabs, of: pid) }
            self.tabReads.remove(pid)
            if self.tabReads.isEmpty { self.showHeldWindows() }
        }
        // Not in demo recordings, whose sample rows stand in for windows of real apps.
        model.onCloseWindow = { [weak self] item in self?.close(item) }
        model.onCloseTab = { [weak self] tab in self?.close(tab) }
        model.onRemovePage = { BrowserHistory.remove($0) }
        model.onQuit = { pid in
            if NSRunningApplication(processIdentifier: pid)?.terminate() != true { NSSound.beep() }
        }
        model.onMinimize = { [weak self] item in self?.minimize(item) }
        model.onHide = { [weak self] pid in
            // `hide` says false for apps it does hide, so see what comes of it.
            self?.hiding.insert(pid)
            NSRunningApplication(processIdentifier: pid)?.hide()
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [weak self] in
                if self?.hiding.remove(pid) != nil { NSSound.beep() }
            }
        }
        // Hidden with ⌘H from the panel, or some other way while it's open.
        NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didHideApplicationNotification, object: nil, queue: .main
        ) { [weak self] note in
            guard let pid = (note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication)?.processIdentifier
            else { return }
            MainActor.assumeIsolated {
                self?.hiding.remove(pid)
                guard let self, self.panel.isVisible else { return }
                self.model.appHidden(pid)
            }
        }
        // Quit with ⌘Q from the panel, or some other way while it's open. An app that asks about unsaved changes
        // first quits once the user has answered, if they let it.
        NSWorkspace.shared.notificationCenter.addObserver(
            forName: NSWorkspace.didTerminateApplicationNotification, object: nil, queue: .main
        ) { [weak self] note in
            guard let pid = (note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication)?.processIdentifier
            else { return }
            MainActor.assumeIsolated {
                guard let self, self.panel.isVisible else { return }
                self.model.appQuit(pid)
                self.model.apps = InstalledApps.launchable // to open it again
            }
        }
        // The panel's place is worked out for the screen it opened on, which may have gone or changed size.
        NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification, object: nil, queue: .main
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.hide() }
        }
        setUpStatusItem()
        syncLoginItem()
        setUpWelcome()

        // One window for the permission, the shortcut and browser tabs, rather than a prompt and an alert of their own.
        if welcome.isNeededAtLaunch || CommandLine.arguments.contains(WelcomeModel.relaunchArgument) { welcome.show() }
        checkShortcut()
        if CommandLine.arguments.contains("--show") { show() }
        #endif
    }

    // Launching the app again (Finder, `open`) shows the switcher, or brings back the welcome window if it's open.
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        welcome.isVisible ? welcome.show() : show()
        return false
    }

    // MARK: Panel

    private func toggle() {
        panel.isVisible ? hide() : show()
    }

    @objc private func show() {
        // An alert of Lightswitch's has to be answered first: until then the panel gets no keys, and its list may not arrive.
        if let alert = NSApp.modalWindow {
            NSApp.activate()
            alert.makeKeyAndOrderFront(nil)
            return
        }
        let mouse = NSEvent.mouseLocation
        // There can be no screen for a moment while displays are being connected or put to sleep.
        guard let screen = NSScreen.screens.first(where: { NSMouseInRect(mouse, $0.frame, false) })
            ?? NSScreen.main ?? NSScreen.screens.first else { return }
        show(on: screen)
    }

    /// Shows the panel on `screen`, listing `items` if given, otherwise the windows open right now.
    func show(on screen: NSScreen, items: [WindowItem]? = nil) {
        guard !panel.isVisible else { return }
        panelX = screen.visibleFrame.midX - Layout.width / 2
        panelTop = Layout.cardTop(on: screen)

        // The panel never activates Lightswitch, so the frontmost app is still the one the user was in.
        model.prepareForShow(currentApp: NSWorkspace.shared.frontmostApplication?.processIdentifier)
        resize(to: model.height)
        panel.focusSearchField()
        panel.makeKeyAndOrderFront(nil)
        welcome.switcherDidOpen()

        if let items {
            model.items = items
            return
        }
        model.apps = InstalledApps.launchable
        InstalledApps.refreshIfStale()
        model.pages = BrowserHistory.pages
        BrowserHistory.refresh()
        // The welcome window asks about each browser itself, so trying the shortcut from there doesn't bring up prompts.
        tabReads = BrowserTabs.refresh(askingPermission: !welcome.isVisible)
        heldWindows = nil
        tabCloses = [:]
        let opening = model.showCount
        // A browser doesn't answer as long as macOS asks the user about it. What waits for its tabs goes ahead without them.
        DispatchQueue.main.asyncAfter(deadline: .now() + 2) { [weak self] in
            guard let self, self.panel.isVisible, self.model.showCount == opening, !self.tabReads.isEmpty else { return }
            self.tabReads = []
        }
        WindowList.fetch { [weak self] items in
            // A slower fetch from an earlier opening mustn't replace this one's list.
            guard let self, self.panel.isVisible, self.model.showCount == opening else { return }
            guard !self.tabReads.isEmpty else {
                self.model.items = items
                return
            }
            // Browsers usually answer before the window list is ready. If one hasn't, give it a moment, so the list
            // comes up with its windows already split into tabs instead of rearranging itself just after.
            self.heldWindows = items
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.1) { [weak self] in
                guard let self, self.panel.isVisible, self.model.showCount == opening else { return }
                self.showHeldWindows()
            }
        }
    }

    #if DEMO
    /// The demo adds sample tabs and apps to the sample windows it shows, and plays out Return itself.
    var switcherModel: SwitcherModel { model }
    #endif

    private func showHeldWindows() {
        guard let windows = heldWindows else { return }
        heldWindows = nil
        model.items = windows
    }

    func hide() {
        panel.orderOut(nil)
    }

    private func confirm(_ item: WindowItem) {
        recordCurrentTab()
        hide()
        WindowList.focus(item)
    }

    private func switchTo(_ tab: BrowserTab, window: WindowItem?) {
        recordCurrentTab()
        hide()
        let opening = model.showCount, front = NSWorkspace.shared.frontmostApplication?.processIdentifier, start = Date()
        BrowserTabs.select(tab) { [weak self] selected in
            // If the browser took long to answer, you may have gone somewhere else meanwhile.
            let now = NSWorkspace.shared.frontmostApplication?.processIdentifier
            if Date().timeIntervalSince(start) > 1, self?.model.showCount != opening || now != front && now != tab.pid { return }
            // Once the browser has put the tab's window in front of its others, so its front window is that one. If
            // the tab couldn't be found, its window still comes forward, but you weren't taken to the tab.
            if !selected { NSSound.beep() }
            let window = window ?? WindowList.frontWindow(of: tab.pid)
            WindowList.focus(window)
            if selected { WindowList.visited(VisitedTab(tab), in: window) }
        }
    }

    private func open(_ app: InstalledApp) {
        recordCurrentTab()
        hide()
        InstalledApps.open(app)
    }

    private func open(_ page: URL, in browser: Browser?) {
        recordCurrentTab()
        hide()
        guard let browser else {
            if !NSWorkspace.shared.open(page) { NSSound.beep() }
            return
        }
        NSWorkspace.shared.open([page], withApplicationAt: browser.app, configuration: NSWorkspace.OpenConfiguration()) { _, error in
            if error != nil { NSSound.beep() }
        }
    }

    /// Before you leave a tab, notes its address, which finds it again if its page changes its title meanwhile.
    private func recordCurrentTab() {
        guard let (window, tab) = model.currentTab else { return }
        WindowList.visited(VisitedTab(tab), in: window)
    }

    // The panel stays open while windows and tabs close or minimize, so several can be done in a row.

    private func close(_ item: WindowItem) {
        let opening = model.showCount
        WindowList.close(item) { [weak self] outcome in
            if outcome == .notClosable { NSSound.beep() }
            guard let self, self.model.showCount == opening else { return }
            if outcome == .closed { self.model.unpinClosed(item.id) }
            guard self.panel.isVisible else { return }
            guard outcome == .closed else {
                self.model.closeEnded(item.id)
                return
            }
            self.model.windowClosed(item)
            // A browser window's tabs went with it.
            if NSRunningApplication(processIdentifier: item.pid).map(BrowserTabs.reads) == true {
                BrowserTabs.refresh(askingPermission: false)
            }
        }
    }

    private func minimize(_ item: WindowItem) {
        let opening = model.showCount
        WindowList.minimize(item) { [weak self] isMinimized in
            if !isMinimized { NSSound.beep() }
            guard let self, isMinimized, self.panel.isVisible, self.model.showCount == opening else { return }
            self.model.windowMinimized(item)
        }
    }

    private func close(_ tab: BrowserTab) {
        let opening = model.showCount
        let window = model.window(of: tab)
        BrowserTabs.close(tab) { [weak self] outcome, tabs in
            switch outcome {
            case .closed: WindowList.closed(VisitedTab(tab), of: tab.pid, in: window)
            case .stillOpen: break
            case .notClosed: NSSound.beep()
            }
            guard let self, self.model.showCount == opening else { return }
            if outcome == .closed { self.model.unpinClosed(tab.id) }
            guard self.panel.isVisible else { return }
            guard let tabs else {
                self.model.closeEnded(tab.id)
                return
            }
            // Closing its last tab closes a window, and closing the one it shows changes its title. Closes in a browser
            // run one at a time but these fetches don't, so only the one for its latest close may put its tabs in.
            let close = self.tabCloses[tab.pid, default: 0] + 1
            self.tabCloses[tab.pid] = close
            WindowList.fetch { [weak self] windows in
                guard let self, self.panel.isVisible, self.model.showCount == opening else { return }
                guard self.tabCloses[tab.pid] == close else { return self.model.closeEnded(tab.id) }
                self.model.tabClosed(tab, leaving: tabs, windows: windows)
            }
        }
    }

    private func resize(to height: CGFloat) {
        panel.setCardFrame(NSRect(x: panelX, y: panelTop - height, width: Layout.width, height: height))
    }

    // MARK: Shortcut

    /// Registers `shortcut` with macOS. False if it refused.
    @discardableResult
    private func registerHotKey() -> Bool {
        hotKey = nil // unregister the old one first
        hotKey = HotKey(keyCode: shortcut.keyCode, modifiers: shortcut.modifiers) { [weak self] in
            // While recording, pressing the current shortcut just keeps it.
            guard let self, !self.recorder.isRecording else { return }
            self.toggle()
        }
        return hotKey != nil
    }

    /// macOS's own shortcuts beat ours, so if one of them has ours, say so and take it over once it's freed.
    private func checkShortcut() {
        guard shortcut.isTakenBySystem else { return }
        shortcutItem.title = "\(shortcut) Is Used by \(shortcut.systemOwner?.section ?? "a macOS Shortcut")…"
        shortcutItem.isHidden = false
        // The welcome window explains this itself; the alert is for later launches.
        if !welcome.isVisible { DispatchQueue.main.async { self.showShortcutAlert() } }

        shortcutWatch = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] timer in
            MainActor.assumeIsolated {
                guard let self, !self.shortcut.isTakenBySystem else { return }
                timer.invalidate()
                self.shortcutItem.isHidden = true
                self.registerHotKey()
            }
        }
    }

    @objc private func showShortcutAlert() {
        let owner = shortcut.systemOwner
        let fix = owner.map { "In Keyboard Shortcuts → \($0.section), turn off “\($0.name)” or give it another shortcut." }
            ?? "In Keyboard Shortcuts, turn off the one that uses \(shortcut) or give it another shortcut."
        let alert = NSAlert()
        alert.messageText = "\(shortcut) is still used by \(owner?.section ?? "a macOS shortcut")"
        alert.informativeText = "macOS gives its own shortcuts priority, so Lightswitch can't open with \(shortcut) yet. \(fix) "
            + "Lightswitch takes over \(shortcut) as soon as it's free, or you can give Lightswitch a different shortcut."
        alert.addButton(withTitle: "Open Keyboard Settings")
        alert.addButton(withTitle: "Change Shortcut…")
        alert.addButton(withTitle: "Not Now")
        NSApp.activate()
        switch alert.runModal() {
        case .alertFirstButtonReturn:
            NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.Keyboard-Settings.extension")!)
        case .alertSecondButtonReturn:
            changeShortcut()
        default:
            break
        }
    }

    @objc private func changeShortcut() {
        recorder.show(current: shortcut)
    }

    /// Makes `new` the global shortcut, or says why it can't be.
    private func use(_ new: Shortcut) -> String? {
        if new.isTakenBySystem {
            let owner = new.systemOwner.map { "\($0.section) (“\($0.name)”)" } ?? "a macOS shortcut"
            return "\(new) is used by \(owner). Pick another, or turn that one off in Keyboard Shortcuts first."
        }
        let old = shortcut
        shortcut = new
        guard registerHotKey() else {
            shortcut = old
            registerHotKey()
            return "macOS wouldn't register \(new). Pick another."
        }
        new.save()
        shortcutWatch?.invalidate()
        shortcutItem.isHidden = true
        welcome.refresh()
        return nil
    }

    // MARK: Welcome

    private func setUpWelcome() {
        let model = welcome.model
        model.currentShortcut = { [weak self] in self?.shortcut ?? .standard }
        model.isShortcutRegistered = { [weak self] in self?.hotKey != nil }
        model.onUseShortcut = { [weak self] shortcut in self?.use(shortcut) }
        model.onChangeShortcut = { [weak self] in self?.changeShortcut() }
        model.loginItemState = { [weak self] in
            guard let self, self.isInstalledCopy else { return nil }
            return SMAppService.mainApp.status == .enabled
        }
        model.onSetOpensAtLogin = { [weak self] on in
            guard (SMAppService.mainApp.status == .enabled) != on else { return }
            self?.toggleLoginItem()
        }
    }

    @objc private func showWelcome() {
        welcome.show()
    }

    // MARK: Menu bar

    private func setUpStatusItem() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        statusItem.button?.image = NSImage(systemSymbolName: "lightswitch.on", accessibilityDescription: "Lightswitch")

        let menu = NSMenu()
        menu.delegate = self
        showItem = NSMenuItem(title: "Show Switcher", action: #selector(show as () -> Void), keyEquivalent: "")
        showItem.target = self
        menu.addItem(showItem)
        menu.addItem(.separator())

        shortcutItem = NSMenuItem(title: "", action: #selector(showShortcutAlert), keyEquivalent: "")
        shortcutItem.target = self
        shortcutItem.isHidden = true
        menu.addItem(shortcutItem)

        permissionItem = NSMenuItem(title: "", action: #selector(choosePermissionItem), keyEquivalent: "")
        permissionItem.target = self
        menu.addItem(permissionItem)

        let settingsItem = NSMenuItem(title: "Settings…", action: #selector(showWelcome), keyEquivalent: ",")
        settingsItem.target = self
        menu.addItem(settingsItem)

        let changeItem = NSMenuItem(title: "Change Shortcut…", action: #selector(changeShortcut), keyEquivalent: "")
        changeItem.target = self
        menu.addItem(changeItem)

        loginItem = NSMenuItem(title: "Launch at Login", action: #selector(toggleLoginItem), keyEquivalent: "")
        loginItem.target = self
        menu.addItem(loginItem)
        menu.addItem(.separator())

        let aboutItem = NSMenuItem(title: "About Lightswitch", action: #selector(showAbout), keyEquivalent: "")
        aboutItem.target = self
        menu.addItem(aboutItem)

        updatesItem = NSMenuItem(title: "Check for Updates…", action: #selector(checkForUpdates), keyEquivalent: "")
        updatesItem.target = self
        menu.addItem(updatesItem)

        let problemItem = NSMenuItem(title: "Report a Problem…", action: #selector(reportProblem), keyEquivalent: "")
        problemItem.target = self
        menu.addItem(problemItem)
        menu.addItem(.separator())
        menu.addItem(NSMenuItem(title: "Quit Lightswitch", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q"))
        statusItem.menu = menu
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        showItem.keyEquivalent = shortcut.keyEquivalent
        showItem.keyEquivalentModifierMask = shortcut.modifierFlags
        loginItem.state = SMAppService.mainApp.status == .enabled ? .on : .off
        let notice = Accessibility.notice
        permissionItem.isHidden = notice == nil || notice == .partial // the panel and the settings say when it's partial
        permissionItem.title = notice == .relaunch ? "Relaunch to Finish Changing Access" : Permission.current.menuTitle
        updatesItem.title = Updates.isChecking ? "Checking for Updates…" : "Check for Updates…"
    }

    func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
        menuItem !== updatesItem || !Updates.isChecking
    }

    @objc private func choosePermissionItem() {
        if let notice = Accessibility.notice { act(on: notice) }
    }

    private func act(on notice: Permission.Notice) {
        switch notice {
        case .needed:
            // Where there are steps to follow, the welcome window has them.
            if !Permission.current.steps.isEmpty { welcome.show() }
            Accessibility.request()
        case .partial:
            Accessibility.openSettings()
        case .relaunch:
            Accessibility.relaunch(with: "--show")
        }
    }

    @objc private func showAbout() {
        About.showPanel()
    }

    /// Only ever when the user chooses it. Lightswitch's only other network requests are for `Web.Engine.suggestions(for:)`.
    @objc private func checkForUpdates() {
        Updates.check()
    }

    @objc private func reportProblem() {
        About.reportProblem()
    }

    // MARK: Login item

    @objc private func toggleLoginItem() {
        let service = SMAppService.mainApp
        let turnOn = service.status != .enabled
        UserDefaults.standard.set(!turnOn, forKey: Self.loginItemOffKey)
        do {
            if turnOn {
                try service.register()
                UserDefaults.standard.set(Bundle.main.bundlePath, forKey: Self.loginItemPathKey)
            } else {
                try service.unregister()
            }
        } catch {
            NSLog("Lightswitch: login item change failed: \(error)")
        }
    }

    /// The point of the app is to be one shortcut away, so it starts at login unless turned off from the menu.
    /// Only an installed copy registers: one running from the disk image, Downloads or a translocated
    /// path would leave login pointing at a copy that's about to disappear. Runs on every launch, so
    /// moving the app re-points the login item.
    private func syncLoginItem() {
        let defaults = UserDefaults.standard
        guard isInstalledCopy, !defaults.bool(forKey: Self.loginItemOffKey) else { return }
        let service = SMAppService.mainApp
        let path = Bundle.main.bundlePath
        if service.status == .enabled {
            guard defaults.string(forKey: Self.loginItemPathKey) != path else { return }
            try? service.unregister() // registered from another copy
        }
        do {
            try service.register()
            defaults.set(path, forKey: Self.loginItemPathKey)
        } catch {
            NSLog("Lightswitch: could not register the login item: \(error)")
        }
    }

    private var isInstalledCopy: Bool {
        let path = Bundle.main.bundleURL.resolvingSymlinksInPath().path
        let userApplications = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Applications").path
        return path.hasPrefix("/Applications/") || path.hasPrefix(userApplications + "/")
    }
}

Accessibility.answerFreshCheck()

MainActor.assumeIsolated {
    let app = NSApplication.shared
    let delegate = AppDelegate()
    app.delegate = delegate
    app.setActivationPolicy(.accessory)
    app.run()
}
