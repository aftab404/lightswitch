import AppKit
import Carbon.HIToolbox
import SwiftUI

/// The setup window. It's shown on first launch, again whenever Lightswitch starts without permission to read
/// windows (macOS asks afresh after every update of an app that isn't notarized), and from the menu. It takes the place of
/// the separate prompts and alerts a new user used to get, and shows live which steps are done.
@MainActor
final class WelcomeWindow: NSObject, NSWindowDelegate {
    private static let completedKey = "welcomeCompleted"

    let model = WelcomeModel()
    private var window: NSWindow?
    private var poll: Timer?
    private var previousApp: NSRunningApplication?

    var isVisible: Bool { window?.isVisible ?? false }

    /// Whether the user has been through it, in this version or an earlier one.
    var isCompleted: Bool { UserDefaults.standard.bool(forKey: Self.completedKey) }

    /// On first launch, and whenever Lightswitch starts without the permission, which it can't list windows without. Not
    /// if it's only for some apps, which can be what the user wants.
    var isNeededAtLaunch: Bool { !isCompleted || Accessibility.access == .nothing }

    override init() {
        super.init()
        model.onDone = { [weak self] in self?.window?.close() }
        model.onStepDoneElsewhere = { [weak self] in self?.bringBack() }
    }

    func show() {
        if !isVisible {
            model.prepareForShow(greeting: !isCompleted ? .firstRun : Accessibility.access == .nothing ? .welcomeBack : .setup)
            model.maxHeight = (NSScreen.main ?? NSScreen.screens.first).map { $0.visibleFrame.height - 20 } ?? 700
            let frontmost = NSWorkspace.shared.frontmostApplication
            previousApp = frontmost == .current ? nil : frontmost
            if window == nil {
                window = makeWindow()
                window?.center()
            }
            // Permissions and shortcuts change in System Settings, which tells nobody.
            poll?.invalidate() // the window can be open but hidden
            poll = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
                MainActor.assumeIsolated { self?.model.refresh() }
            }
        }
        NSApp.activate()
        window?.makeKeyAndOrderFront(nil)
        // At login macOS may not let Lightswitch activate, which would leave the window behind the user's.
        window?.orderFrontRegardless()
    }

    /// Re-reads the shortcut right away, after it was changed from elsewhere.
    func refresh() {
        guard isVisible else { return }
        model.refresh(announcing: false)
    }

    func switcherDidOpen() {
        guard isVisible else { return }
        model.switcherDidOpen()
    }

    private func makeWindow() -> NSWindow {
        let window = NSWindow(contentRect: .zero, styleMask: [.titled, .closable, .fullSizeContentView],
                              backing: .buffered, defer: true)
        window.title = "Welcome to Lightswitch"
        window.titlebarAppearsTransparent = true
        window.titleVisibility = .hidden
        window.isMovableByWindowBackground = true
        window.isReleasedWhenClosed = false
        window.collectionBehavior = .moveToActiveSpace
        window.standardWindowButton(.miniaturizeButton)?.isHidden = true
        window.standardWindowButton(.zoomButton)?.isHidden = true
        window.delegate = self
        let content = NSHostingView(rootView: WelcomeView(model: model))
        window.contentView = content
        window.setContentSize(content.fittingSize)
        return window
    }

    /// Once the user has done a step in System Settings, so they see it ticked off and what's left.
    private func bringBack() {
        guard let window, window.isVisible, !NSApp.isActive else { return }
        NSApp.activate()
        window.orderFrontRegardless()
    }

    func windowDidBecomeKey(_ notification: Notification) {
        // The user may have changed them in System Settings.
        model.checkBrowsers()
        Accessibility.checkForChange()
    }

    func windowWillClose(_ notification: Notification) {
        UserDefaults.standard.set(true, forKey: Self.completedKey)
        poll?.invalidate()
        poll = nil
        // An agent app doesn't hand focus back by itself when its last window closes.
        if NSApp.isActive { previousApp?.activate() }
        previousApp = nil
    }
}

// MARK: Model

@MainActor
final class WelcomeModel: ObservableObject {
    enum Greeting { case firstRun, welcomeBack, setup }

    /// Whether Lightswitch may read a browser's tabs.
    enum Access {
        case checking, notAsked, asking, allowed, denied

        init(_ permission: BrowserTabs.Permission) {
            switch permission {
            case .allowed: self = .allowed
            case .denied: self = .denied
            case .notAsked, .unknown: self = .notAsked // asking will tell
            }
        }
    }

    struct BrowserRow: Identifiable {
        let browser: Browser
        var isAttached: Bool
        /// What's turned on, which it only counts if it's attached.
        var tabs: Bool, websites: Bool
        /// nil while it isn't running: macOS can't be asked about its tabs then.
        var pid: pid_t?
        var tabsAccess = Access.checking
        /// nil until it's known.
        var historyIsReadable: Bool?
        var id: String { browser.id }

        /// What's still to be allowed in macOS. One at a time, the tabs first.
        var missing: Browser.Feature? {
            guard isAttached else { return nil }
            if tabs, pid != nil, ![.allowed, .checking].contains(tabsAccess) { return .tabs }
            return websites && historyIsReadable == false ? .websites : nil
        }

        var isDone: Bool { missing == nil && !(tabs && pid != nil && tabsAccess == .checking) && !(websites && historyIsReadable == nil) }
    }

    /// The usual choice for keeping Spotlight on ⌘Space.
    static let alternative = Shortcut(keyCode: UInt32(kVK_Space), modifiers: UInt32(optionKey))

    /// How tall the window may get, so its buttons stay on screen. The steps scroll if they don't fit.
    @Published var maxHeight = CGFloat.infinity
    @Published private(set) var greeting = Greeting.firstRun
    /// How much Lightswitch may read.
    @Published private(set) var access = Permission.Access.nothing
    /// Whether the user has changed that, but macOS won't say so until Lightswitch is relaunched.
    @Published private(set) var needsRelaunch = false
    @Published private(set) var hasAskedForAccess = false
    @Published private(set) var shortcut = Shortcut.standard
    /// Registered, and not one of macOS's own shortcuts, which would beat it.
    @Published private(set) var shortcutIsReady = false
    @Published private(set) var isShortcutTaken = false
    /// The macOS feature that has the shortcut, if it's one of the common ones.
    @Published private(set) var shortcutOwner: (section: String, name: String)?
    @Published private(set) var canUseAlternative = false
    @Published private(set) var shortcutProblem: String?
    /// The browsers on this Mac.
    @Published private(set) var browsers: [BrowserRow] = []
    @Published private(set) var hasOpenedSwitcher = false
    /// nil while Lightswitch isn't in an Applications folder, the only place it opens at login from.
    @Published private(set) var opensAtLogin: Bool?

    var currentShortcut: () -> Shortcut = { .saved }
    var isShortcutRegistered: () -> Bool = { false }
    /// Tries a shortcut. Returns why it can't be used, or nil once it's in use.
    var onUseShortcut: (Shortcut) -> String? = { _ in nil }
    var onChangeShortcut: () -> Void = {}
    var loginItemState: () -> Bool? = { nil }
    var onSetOpensAtLogin: (Bool) -> Void = { _ in }
    var onDone: () -> Void = {}
    /// When the permission or the shortcut becomes ready while Lightswitch isn't the active app.
    var onStepDoneElsewhere: () -> Void = {}

    /// Has a relaunched Lightswitch open this window again.
    static let relaunchArgument = "--setup"

    private let permission = Permission.current
    private var grantedAccess = Permission.Access.nothing
    /// Browsers with a permission check in flight.
    private var checking: Set<String> = []

    /// The first of the steps Lightswitch can't do without that's still to do. Its button is the prominent one.
    var nextStep: Int? { access == .nothing || needsRelaunch ? 1 : !shortcutIsReady ? 2 : nil }
    var hasAllAccess: Bool { access == .allApps && !needsRelaunch }
    var browsersAreDone: Bool { browsers.contains(where: \.isAttached) && browsers.allSatisfy { $0.isDone || !$0.isAttached } }
    var isAsking: Bool { browsers.contains { $0.tabsAccess == .asking } }

    func prepareForShow(greeting: Greeting) {
        self.greeting = greeting
        hasAskedForAccess = false
        hasOpenedSwitcher = false
        browsers = Browser.installed.map(row)
        shortcutProblem = nil
        refresh(announcing: false)
        checkBrowsers()
    }

    /// Reads what may have changed outside the window. Called every second while it's open.
    func refresh(announcing: Bool = true) {
        let hadAccess = grantedAccess, wasReady = shortcutIsReady
        needsRelaunch = Accessibility.notice == .relaunch
        access = Accessibility.access
        grantedAccess = Accessibility.grantedAccess
        shortcut = currentShortcut()
        isShortcutTaken = shortcut.isTakenBySystem
        shortcutOwner = isShortcutTaken ? shortcut.systemOwner : nil
        shortcutIsReady = !isShortcutTaken && isShortcutRegistered()
        canUseAlternative = shortcut != Self.alternative && !Self.alternative.isTakenBySystem
        if shortcutIsReady { shortcutProblem = nil }
        opensAtLogin = loginItemState()
        for row in browsers { check(row, all: !announcing) }
        // With access to some apps only, the user may still be choosing more.
        if announcing && ((grantedAccess == .allApps && hadAccess != .allApps) || (shortcutIsReady && !wasReady)) {
            onStepDoneElsewhere()
        }
    }

    func switcherDidOpen() {
        hasOpenedSwitcher = true
    }

    // MARK: Actions

    func requestAccess() {
        hasAskedForAccess = true
        Accessibility.request()
    }

    func openPermissionSettings() {
        Accessibility.openSettings()
    }

    func relaunch() {
        Accessibility.relaunch(with: Self.relaunchArgument)
    }

    func useAlternative() {
        shortcutProblem = onUseShortcut(Self.alternative)
        refresh(announcing: false)
    }

    func changeShortcut() {
        onChangeShortcut()
    }

    func openKeyboardSettings() {
        NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.Keyboard-Settings.extension")!)
    }

    func openAutomationSettings() {
        NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Automation")!)
    }

    /// Turns on everything the browser has, and shows macOS's prompt for its tabs if it's running.
    func attach(_ browser: Browser) {
        browser.attach()
        changed(browser)
        ask(browser.id)
    }

    func detach(_ browser: Browser) {
        browser.detach()
        changed(browser)
    }

    func turn(_ feature: Browser.Feature, on: Bool, in browser: Browser) {
        browser.turn(feature, on: on)
        changed(browser)
        if feature == .tabs, on { ask(browser.id) }
    }

    /// Shows macOS's prompt for letting Lightswitch control the browser, if it hasn't been answered.
    func ask(_ id: String) {
        guard let pid = browsers.first(where: { $0.id == id })?.pid else { return }
        update(id) { $0.tabsAccess = .asking }
        BrowserTabs.permission(of: pid, ask: true) { [weak self] permission in
            self?.update(id) { $0.tabsAccess = Access(permission) }
        }
    }

    func openFilesAndFoldersSettings() {
        NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_FilesAndFolders")!)
    }

    func setOpensAtLogin(_ on: Bool) {
        onSetOpensAtLogin(on)
        opensAtLogin = loginItemState()
    }

    func done() {
        onDone()
    }

    // MARK: Browsers

    /// Checks every attached browser again, without prompting.
    func checkBrowsers() {
        for row in browsers { check(row, all: true) }
    }

    private func row(for browser: Browser) -> BrowserRow {
        BrowserRow(browser: browser, isAttached: browser.isAttached, tabs: Browser.isOn(.tabs, in: browser.id),
                   websites: Browser.isOn(.websites, in: browser.id), pid: pid(of: browser))
    }

    private func pid(of browser: Browser) -> pid_t? {
        NSRunningApplication.runningApplications(withBundleIdentifier: browser.id).first { !$0.isTerminated }?.processIdentifier
    }

    private func update(_ id: String, _ change: (inout BrowserRow) -> Void) {
        guard let index = browsers.firstIndex(where: { $0.id == id }) else { return }
        change(&browsers[index])
    }

    /// After something was turned on or off.
    private func changed(_ browser: Browser) {
        update(browser.id) {
            let old = $0
            $0 = row(for: browser)
            ($0.tabsAccess, $0.historyIsReadable) = (old.tabsAccess, old.historyIsReadable)
        }
        BrowserHistory.refresh()
        if let row = browsers.first(where: { $0.id == browser.id }) { check(row, all: true) }
    }

    /// Finds out what macOS allows in the browser. Without `all`, its tabs only if it didn't before, or if the browser was
    /// opened. Its history can turn up at any time.
    private func check(_ row: BrowserRow, all: Bool) {
        guard row.isAttached else { return }
        let id = row.id, pid = pid(of: row.browser)
        if pid != row.pid { update(id) { ($0.pid, $0.tabsAccess) = (pid, .checking) } }
        // One that started before the user clicked Allow… mustn't hide the prompt's progress.
        if row.tabs, let pid, row.tabsAccess != .asking, all || pid != row.pid || row.tabsAccess != .allowed, checking.insert(id).inserted {
            BrowserTabs.permission(of: pid, ask: false) { [weak self] permission in
                self?.checking.remove(id)
                self?.update(id) { if $0.tabsAccess != .asking { $0.tabsAccess = Access(permission) } }
            }
        }
        if row.websites, checking.insert(id + " history").inserted {
            BrowserHistory.checkAccess(to: row.browser) { [weak self] isReadable in
                self?.checking.remove(id + " history")
                guard isReadable != row.historyIsReadable else { return }
                self?.update(id) { $0.historyIsReadable = isReadable }
                guard isReadable else { return }
                BrowserHistory.refresh()
                if !all { self?.onStepDoneElsewhere() } // turned on in System Settings
            }
        }
    }

    // MARK: Text

    var title: String {
        switch greeting {
        case .firstRun: "Welcome to Lightswitch"
        case .welcomeBack: "Welcome back"
        case .setup: "Lightswitch Setup"
        }
    }

    var subtitle: String {
        switch greeting {
        case .firstRun: "A few quick steps, then \(shortcut) takes you to any window, tab or app."
        case .welcomeBack: "Lightswitch can't read window titles right now. macOS asks again after every update, so allow \(permission.access) below."
        case .setup: "What Lightswitch may do, and the shortcut that opens it."
        }
    }

    var permissionTitle: String { "Allow \(permission.access)" }

    var permissionDetail: String {
        if needsRelaunch { return "macOS has the change, but this copy of Lightswitch still gets the old answer. Relaunch it to finish." }
        switch access {
        case .allApps:
            return "Allowed. Lightswitch can read window titles and bring the window you pick to the front."
        case .someApps:
            return "Lightswitch can only see the apps you chose. The others are listed by name, without their windows. In System "
                + "Settings, choose more with ⓘ, or for all of them remove Lightswitch with − and add it again with Override "
                + "System Protections."
        case .nothing where permission == .protectionOverride:
            return "macOS only lets apps read window titles and bring a window to the front through this permission. Its warnings "
                + "list everything an app could do with it. Lightswitch uses it to read window titles and see which window "
                + "you're in, and to bring forward, minimize or close the one you pick. What it reads never leaves your Mac."
        case .nothing:
            return "macOS only lets apps read window titles and bring a window to the front through \(permission.name). "
                + "Lightswitch uses it to read window titles and see which window you're in, and to bring forward, minimize or "
                + "close the one you pick."
        }
    }

    /// What to do in System Settings, if that takes more than turning on a switch.
    var permissionSteps: [String] { access == .nothing && !needsRelaunch ? permission.steps : [] }

    var shortcutDetail: String {
        if shortcutIsReady { return "Press it anywhere to open Lightswitch." }
        guard isShortcutTaken else { return "macOS wouldn't register it, so another app may be using it. Choose another." }
        guard let owner = shortcutOwner else {
            return "A macOS shortcut uses it, and macOS's own shortcuts come first. Choose another, or turn that one off "
                + "under Keyboard Shortcuts… in Keyboard Settings."
        }
        if owner.section == "Spotlight" {
            let keep = canUseAlternative ? "use \(Self.alternative)" : "choose another shortcut"
            return "Spotlight has it, and macOS's own shortcuts come first. Keep Spotlight and \(keep), or, since Lightswitch "
                + "opens apps too, untick “\(owner.name)” in Keyboard Settings → Keyboard Shortcuts… → Spotlight."
        }
        return "\(owner.section) uses it for “\(owner.name)”, and macOS's own shortcuts come first. Choose another, or turn "
            + "that off in Keyboard Settings → Keyboard Shortcuts… → \(owner.section)."
    }

    var browsersDetail: String {
        browsers.isEmpty
            ? "Lightswitch works with Chrome, Safari, Brave, Dia, Edge, Vivaldi and Chromium. None is on this Mac."
            : "Attach a browser to find its open tabs and, except in Safari and Dia, the websites you visit. Lightswitch reads them "
                + "when you open it and saves only what you pin or remove. What it reads never leaves your Mac."
    }
}

// MARK: Views

struct WelcomeView: View {
    @ObservedObject var model: WelcomeModel

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            header
                .padding(.horizontal, 28)
                .padding(.top, 30) // below the transparent title bar
                .padding(.bottom, 20)
            Divider()
            ViewThatFits(in: .vertical) {
                steps
                ScrollView { steps }
            }
            Divider()
            footer
                .padding(.horizontal, 28)
                .padding(.vertical, 16)
        }
        .frame(width: 560)
        .frame(maxHeight: model.maxHeight)
        .fixedSize(horizontal: false, vertical: true)
    }

    private var steps: some View {
        VStack(alignment: .leading, spacing: 0) {
            permissionStep
            Divider().padding(.leading, 38)
            shortcutStep
            Divider().padding(.leading, 38)
            browsersStep
            Divider().padding(.leading, 38)
            tryStep
        }
        .padding(.horizontal, 28)
        .padding(.vertical, 4)
    }

    private var header: some View {
        HStack(spacing: 16) {
            Image(nsImage: NSApp.applicationIconImage)
                .resizable()
                .interpolation(.high)
                .frame(width: 64, height: 64)
            VStack(alignment: .leading, spacing: 4) {
                Text(model.title)
                    .font(.system(size: 22, weight: .semibold))
                Text(model.subtitle)
                    .font(.system(size: 13))
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
    }

    private var permissionStep: some View {
        Step(number: 1, title: model.permissionTitle, isDone: model.hasAllAccess) {
            Detail(model.permissionDetail)
            if model.needsRelaunch {
                Button("Relaunch Lightswitch") { model.relaunch() }
                    .prominent(true)
                    .padding(.top, 2)
            } else if model.access == .someApps {
                Button("Open Settings…") { model.openPermissionSettings() }
                    .controlSize(.small)
                    .padding(.top, 2)
            } else if model.access == .nothing {
                HStack(spacing: 10) {
                    Button("Allow Access…") { model.requestAccess() }
                        .prominent(model.nextStep == 1)
                    if !model.permissionSteps.isEmpty {
                        note("Then, in System Settings:")
                    } else if model.hasAskedForAccess {
                        note("Then switch on Lightswitch in System Settings.")
                    }
                }
                .padding(.top, 2)
                ForEach(Array(model.permissionSteps.enumerated()), id: \.offset) { index, step in
                    HStack(alignment: .firstTextBaseline, spacing: 6) {
                        Text("\(index + 1).").detailStyle().monospacedDigit()
                        Text(LocalizedStringKey(step)).detailStyle()
                    }
                }
            }
        }
    }

    private func note(_ text: String) -> some View {
        Text(text)
            .font(.system(size: 12))
            .foregroundStyle(.secondary)
    }

    private var shortcutStep: some View {
        Step(number: 2, title: "Your shortcut", isDone: model.shortcutIsReady, accessory: { Keys(model.shortcut) }) {
            Detail(model.shortcutDetail)
            if model.shortcutIsReady {
                Button("Change Shortcut…") { model.changeShortcut() }
                    .controlSize(.small)
                    .padding(.top, 2)
            } else {
                HStack(spacing: 8) {
                    if model.canUseAlternative {
                        Button("Use \(WelcomeModel.alternative.description)") { model.useAlternative() }
                            .prominent(model.nextStep == 2)
                    }
                    Button("Choose Another…") { model.changeShortcut() }
                    if model.isShortcutTaken {
                        Button("Open Keyboard Settings") { model.openKeyboardSettings() }
                    }
                }
                .padding(.top, 2)
                if let problem = model.shortcutProblem {
                    Text(problem)
                        .font(.system(size: 12))
                        .foregroundStyle(.red)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
        }
    }

    private var browsersStep: some View {
        Step(number: 3, title: "Browsers", isDone: model.browsersAreDone) {
            Detail(model.browsersDetail)
            VStack(spacing: 10) {
                ForEach(model.browsers) { row in
                    BrowserRowView(row: row, model: model)
                }
            }
            .padding(.top, 4)
        }
    }

    private var tryStep: some View {
        Step(number: 4, title: "Try it", isDone: model.hasOpenedSwitcher) {
            let keys = Text(model.shortcut.description).fontWeight(.semibold).foregroundStyle(.primary)
            if model.hasOpenedSwitcher {
                Detail("That's it. Tab or the arrow keys pick a row, Return takes you there and Esc closes the panel.")
            } else if model.shortcutIsReady {
                Text("Press \(keys) anywhere and type a few letters of a window, tab or app.")
                    .detailStyle()
            } else {
                Text("Once your shortcut works, press it anywhere and type a few letters of a window, tab or app.")
                    .detailStyle()
            }
        }
    }

    private var footer: some View {
        HStack {
            if let opensAtLogin = model.opensAtLogin {
                Toggle("Launch Lightswitch at login", isOn: Binding(get: { opensAtLogin }, set: { model.setOpensAtLogin($0) }))
                    .toggleStyle(.checkbox)
            } else {
                Text("Move Lightswitch to Applications so it can launch at login.")
                    .font(.system(size: 12))
                    .foregroundStyle(.secondary)
            }
            Spacer(minLength: 12)
            // Return only closes the window once Lightswitch has what it needs.
            Button("Done") { model.done() }
                .keyboardShortcut(model.nextStep == nil ? .defaultAction : nil)
        }
    }
}

/// A numbered step that turns into a check mark once it's done.
private struct Step<Accessory: View, Content: View>: View {
    let number: Int
    let title: String
    let isDone: Bool
    @ViewBuilder var accessory: () -> Accessory
    @ViewBuilder var content: () -> Content

    init(number: Int, title: String, isDone: Bool,
         @ViewBuilder accessory: @escaping () -> Accessory = { EmptyView() },
         @ViewBuilder content: @escaping () -> Content) {
        self.number = number
        self.title = title
        self.isDone = isDone
        self.accessory = accessory
        self.content = content
    }

    var body: some View {
        HStack(alignment: .top, spacing: 14) {
            ZStack {
                if isDone {
                    Circle().fill(Color.green)
                    Image(systemName: "checkmark")
                        .font(.system(size: 11, weight: .bold))
                        .foregroundStyle(.white)
                } else {
                    Circle().strokeBorder(Color.secondary.opacity(0.6), lineWidth: 1.5)
                    Text("\(number)")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.secondary)
                }
            }
            .frame(width: 24, height: 24)

            VStack(alignment: .leading, spacing: 6) {
                HStack(spacing: 8) {
                    Text(title)
                        .font(.system(size: 14, weight: .semibold))
                    accessory()
                }
                .frame(minHeight: 24)
                content()
            }
            .frame(maxWidth: .infinity, alignment: .leading)
        }
        .padding(.vertical, 12)
    }
}

private extension View {
    @ViewBuilder
    func prominent(_ isProminent: Bool) -> some View {
        if isProminent {
            buttonStyle(.borderedProminent)
        } else {
            buttonStyle(.bordered)
        }
    }
}

private struct Detail: View {
    let text: String

    init(_ text: String) {
        self.text = text
    }

    var body: some View {
        Text(text).detailStyle()
    }
}

private extension Text {
    func detailStyle() -> some View {
        font(.system(size: 12.5))
            .foregroundStyle(.secondary)
            .fixedSize(horizontal: false, vertical: true)
    }
}

/// A shortcut drawn like keys, as in the shortcut recorder.
private struct Keys: View {
    let shortcut: Shortcut

    init(_ shortcut: Shortcut) {
        self.shortcut = shortcut
    }

    var body: some View {
        Text(shortcut.description)
            .font(.system(size: 12, weight: .medium))
            .padding(.horizontal, 7)
            .padding(.vertical, 2)
            .background(RoundedRectangle(cornerRadius: 5, style: .continuous).fill(Color(nsColor: .quaternarySystemFill)))
            .overlay(RoundedRectangle(cornerRadius: 5, style: .continuous).strokeBorder(Color(nsColor: .separatorColor)))
    }
}

private struct BrowserRowView: View {
    let row: WelcomeModel.BrowserRow
    @ObservedObject var model: WelcomeModel

    private var browser: Browser { row.browser }

    var body: some View {
        HStack(alignment: .top, spacing: 8) {
            Image(nsImage: browser.icon)
                .resizable()
                .interpolation(.high)
                .frame(width: 20, height: 20)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 5) {
                Text(browser.name)
                    .font(.system(size: 13))
                    .frame(minHeight: 20)
                if row.isAttached {
                    HStack(spacing: 16) {
                        toggle(.tabs, "Tabs", isOn: row.tabs)
                        if browser.features.contains(.websites) { toggle(.websites, "History", isOn: row.websites) }
                    }
                    missing
                }
            }
            Spacer(minLength: 8)
            Button(row.isAttached ? "Detach" : "Attach") { row.isAttached ? model.detach(browser) : model.attach(browser) }
                .controlSize(.small)
                .accessibilityLabel("\(row.isAttached ? "Detach" : "Attach") \(browser.name)")
        }
    }

    private func toggle(_ feature: Browser.Feature, _ title: String, isOn: Bool) -> some View {
        Toggle(title, isOn: Binding(get: { isOn }, set: { model.turn(feature, on: $0, in: browser) }))
            .toggleStyle(.checkbox)
            .font(.system(size: 12))
            .accessibilityLabel("\(title) in \(browser.name)")
    }

    /// What's left to do in macOS, which is everything after each update.
    @ViewBuilder private var missing: some View {
        switch row.missing {
        case .tabs where row.tabsAccess == .asking:
            HStack(spacing: 6) {
                ProgressView().controlSize(.small)
                Detail("Waiting for your answer")
            }
        case .tabs where row.tabsAccess == .denied:
            step("Tabs: turn on \(browser.name) under Automation → Lightswitch.", "Open Settings…") { model.openAutomationSettings() }
        case .tabs:
            step("Tabs: macOS asks whether Lightswitch may read them.", "Allow…") { model.ask(browser.id) }
                .disabled(model.isAsking)
        case .websites:
            step("History: click Lightswitch under Files & Folders and turn on \(browser.name).", "Open Settings…") { model.openFilesAndFoldersSettings() }
        case nil:
            EmptyView()
        }
    }

    private func step(_ text: String, _ button: String, action: @escaping () -> Void) -> some View {
        VStack(alignment: .leading, spacing: 5) {
            Detail(text)
            Button(button, action: action)
                .controlSize(.small)
                .accessibilityLabel("\(button) \(browser.name)")
        }
    }
}
