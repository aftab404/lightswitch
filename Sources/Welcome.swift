import AppKit
import Carbon.HIToolbox
import SwiftUI

/// The setup window, which is the settings window later on. Setup is shown on first launch, and again whenever Lightswitch starts without
/// permission to read windows (macOS asks afresh after every update of an app that isn't notarized). It takes the place of
/// the separate prompts and alerts a new user used to get, with a page for each step, and shows live which are done.
/// The settings are the same things on one page.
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
            model.prepareForShow(greeting: !isCompleted ? .firstRun : Accessibility.access == .nothing ? .welcomeBack : .settings)
            model.maxHeight = (NSScreen.main ?? NSScreen.screens.first).map { $0.visibleFrame.height - 20 } ?? 700
            let frontmost = NSWorkspace.shared.frontmostApplication
            previousApp = frontmost == .current ? nil : frontmost
            if window == nil {
                window = makeWindow()
                window?.center()
            }
            window?.title = model.title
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
        window.titlebarAppearsTransparent = true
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
    enum Greeting { case firstRun, welcomeBack, settings }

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
    /// The steps, by their name in the bar at the top, and the one that's shown, from 1.
    static let steps = ["Access", "Shortcut", "Browsers", "Try It"]
    @Published var step = 1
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
        step = 1
    }

    func isDone(_ step: Int) -> Bool {
        switch step {
        case 1: hasAllAccess
        case 2: shortcutIsReady
        case 3: browsersAreDone
        default: hasOpenedSwitcher
        }
    }

    /// Goes to the next step, or after the last one closes the window.
    func advance() {
        guard step < Self.steps.count else { return onDone() }
        // After an update only what macOS dropped is left to do, and the shortcut isn't.
        step = greeting == .welcomeBack && step == 1 && shortcutIsReady ? 3 : step + 1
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
        case .settings: "Lightswitch Settings"
        }
    }

    var permissionTitle: String {
        if needsRelaunch { return "Relaunch to finish" }
        return switch access {
        case .allApps: "Lightswitch can see your windows"
        case .someApps: "Lightswitch only sees some apps"
        case .nothing: "Let Lightswitch see your windows\(greeting == .welcomeBack ? " again" : "")"
        }
    }

    /// What System Settings calls the permission.
    var permissionName: String { permission.name }

    var permissionDetail: String {
        if needsRelaunch { return "macOS has the change, but this copy of Lightswitch still gets the old answer." }
        switch access {
        case .allApps:
            return "\(permission.name) is on, so Lightswitch can read window titles and bring the window you pick to the front."
        case .someApps:
            return "Lightswitch sees the windows of the apps you chose, and lists the others by name. In System Settings, choose more "
                + "with ⓘ, or for all of them remove Lightswitch with − and add it again with Override System Protections."
        case .nothing:
            let macOS = switch (greeting, permission) {
            case (.welcomeBack, .protectionOverride): "macOS asks again after every update, and warns about all an app could do. "
            case (.welcomeBack, _): "macOS asks again after every update. "
            case (_, .protectionOverride): "macOS warns about everything an app could do with this. "
            default: ""
            }
            return macOS + "Lightswitch reads window titles, sees which window you're in, and brings forward, minimizes or closes the one "
                + "you pick. What it reads never leaves your Mac."
        }
    }

    /// What to do in System Settings, if that takes more than turning on a switch.
    var permissionSteps: [String] { access == .nothing && !needsRelaunch ? permission.steps : [] }

    /// Whether System Settings lists Lightswitch with a switch to turn on, which it doesn't since macOS 27.3.
    var permissionHasSwitch: Bool { permission != .protectionOverride }

    var shortcutTitle: String {
        shortcutIsReady ? "Your shortcut" : isShortcutTaken ? "\(shortcut) is taken" : "\(shortcut) doesn't work"
    }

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
            : "Attach a browser to find its open tabs and the websites you visit. Lightswitch reads them when you open it, and "
                + "what it reads never leaves your Mac."
    }
}

// MARK: Views

struct WelcomeView: View {
    @ObservedObject var model: WelcomeModel
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        Group {
            if model.greeting == .settings { settings } else { setup }
        }
        .frame(width: 560)
        .frame(maxHeight: model.maxHeight)
        .fixedSize(horizontal: false, vertical: true)
    }

    private var settings: some View {
        VStack(alignment: .leading, spacing: 0) {
            ViewThatFits(in: .vertical) {
                sections
                ScrollView { sections }
            }
            Divider()
            HStack {
                login
                Spacer(minLength: 12)
                Button("Done") { model.onDone() }
                    .keyboardShortcut(.defaultAction)
            }
            .padding(.horizontal, 28)
            .padding(.vertical, 16)
        }
    }

    private var sections: some View {
        VStack(alignment: .leading, spacing: 20) {
            shortcut
            Divider()
            browsers("Browsers", size: 15)
            Divider()
            permission
        }
        .padding(.horizontal, 28)
        .padding(.vertical, 20)
    }

    private var setup: some View {
        VStack(alignment: .leading, spacing: 0) {
            progress
                .padding(.horizontal, 28)
                .padding(.top, 12) // the title bar is above it
            ViewThatFits(in: .vertical) {
                page
                ScrollView { page }
            }
            Divider()
            footer
                .padding(.horizontal, 28)
                .padding(.vertical, 16)
        }
        // The page changes away from where VoiceOver is.
        .onChange(of: model.step) { _, step in
            NSAccessibility.post(element: NSApp as Any, notification: .announcementRequested, userInfo: [
                .announcement: "Step \(step) of \(WelcomeModel.steps.count), \(WelcomeModel.steps[step - 1])",
                .priority: NSAccessibilityPriorityLevel.high.rawValue,
            ])
        }
    }

    /// Where you are and what's done. Each step can be clicked, too.
    private var progress: some View {
        HStack(spacing: 10) {
            ForEach(1...WelcomeModel.steps.count, id: \.self) { step in
                if step > 1 {
                    Rectangle().fill(Color(nsColor: .separatorColor)).frame(height: 1)
                }
                let name = WelcomeModel.steps[step - 1], isCurrent = step == model.step, isDone = model.isDone(step)
                Button { model.step = step } label: {
                    HStack(spacing: 7) {
                        StepMark(number: step, isCurrent: isCurrent, isDone: isDone)
                        Text(name)
                            .font(.system(size: 12.5, weight: isCurrent ? .semibold : .regular))
                            .foregroundStyle(isCurrent ? .primary : .secondary)
                            .fixedSize()
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .accessibilityLabel("Step \(step), \(name)\(isDone ? ", done" : "")")
                .accessibilityAddTraits(isCurrent ? .isSelected : [])
            }
        }
    }

    private var page: some View {
        ZStack { // the page only fades in inside of something that stays
            Group {
                switch model.step {
                case 1: permissionStep
                case 2: shortcutStep
                case 3: browsers("Your browsers", size: 22)
                default: tryStep
                }
            }
            .id(model.step)
            .transition(.asymmetric(insertion: .opacity, removal: .identity))
        }
        .animation(reduceMotion ? nil : .easeOut(duration: 0.2), value: model.step)
        .frame(maxWidth: .infinity, minHeight: 282, alignment: .topLeading) // so the buttons mostly stay where they are
        .padding(.horizontal, 28)
        .padding(.vertical, 24)
    }

    private var permissionStep: some View {
        Page(title: model.permissionTitle) {
            Detail(model.permissionDetail)
            if !model.permissionSteps.isEmpty {
                VStack(alignment: .leading, spacing: 7) {
                    Text("Allow Access… opens System Settings. There:")
                        .font(.system(size: 13, weight: .semibold))
                    permissionSteps
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .card()
            } else if model.permissionHasSwitch {
                VStack(spacing: 12) {
                    SwitchPicture(pane: model.permissionName, isOn: model.access == .allApps)
                    if model.access == .nothing { Text("Turn on Lightswitch in System Settings.").font(.system(size: 13)) }
                }
                .frame(maxWidth: .infinity, minHeight: 156)
                .card()
            } else if model.access == .someApps, !model.needsRelaunch {
                Button("Open Settings…") { model.openPermissionSettings() }
                    .padding(.top, 2)
            }
        }
    }

    private var permissionSteps: some View {
        ForEach(Array(model.permissionSteps.enumerated()), id: \.offset) { index, step in
            HStack(alignment: .firstTextBaseline, spacing: 6) {
                Text("\(index + 1).").monospacedDigit()
                Text(LocalizedStringKey(step)).fixedSize(horizontal: false, vertical: true)
            }
            .font(.system(size: 13))
        }
    }

    /// The same in the settings, with its buttons.
    private var permission: some View {
        Page(title: "Access", size: 15) {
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
                permissionSteps
            }
        }
    }

    private func note(_ text: String) -> some View {
        Text(text)
            .font(.system(size: 12))
            .foregroundStyle(.secondary)
    }

    private var shortcutStep: some View {
        Page(title: model.shortcutTitle) {
            Detail(model.shortcutDetail)
            VStack(spacing: 20) {
                Keys(model.shortcut, size: 30)
                HStack(spacing: 8) { shortcutButtons }
                shortcutProblem
            }
            .frame(maxWidth: .infinity, minHeight: 156)
            .card()
        }
    }

    /// The same in the settings.
    private var shortcut: some View {
        Page(title: "Shortcut", size: 15) {
            Keys(model.shortcut, size: 15)
                .padding(.vertical, 4)
            Detail(model.shortcutDetail)
            HStack(spacing: 8) { shortcutButtons }
                .controlSize(model.shortcutIsReady ? .small : .regular)
                .padding(.top, 2)
            shortcutProblem
        }
    }

    /// Without the one that's at the bottom of the setup (see `needed`).
    @ViewBuilder private var shortcutButtons: some View {
        let isSetup = model.greeting != .settings
        if model.shortcutIsReady {
            Button("Change Shortcut…") { model.changeShortcut() }
        } else {
            if model.canUseAlternative, !isSetup {
                Button("Use \(WelcomeModel.alternative.description)") { model.useAlternative() }
                    .prominent(model.nextStep == 2)
            }
            if model.canUseAlternative || !isSetup {
                Button("Choose Another…") { model.changeShortcut() }
            }
            if model.isShortcutTaken {
                Button("Open Keyboard Settings") { model.openKeyboardSettings() }
            }
        }
    }

    @ViewBuilder private var shortcutProblem: some View {
        if let problem = model.shortcutProblem, !model.shortcutIsReady {
            Text(problem)
                .font(.system(size: 12))
                .foregroundStyle(.red)
                .fixedSize(horizontal: false, vertical: true)
        }
    }

    private func browsers(_ title: String, size: CGFloat) -> some View {
        Page(title: title, size: size) {
            Detail(model.browsersDetail)
            if !model.browsers.isEmpty {
                VStack(spacing: 9) {
                    ForEach(model.browsers) { row in
                        if row.id != model.browsers.first?.id { Divider() }
                        BrowserRowView(row: row, model: model)
                    }
                }
                .card()
            }
        }
    }

    private var tryStep: some View {
        Page(title: model.hasOpenedSwitcher ? "You're all set" : "Try it") {
            if model.hasOpenedSwitcher {
                Detail("Tab or the arrow keys pick a row, Return takes you there and Esc closes the panel.")
            } else if model.shortcutIsReady {
                Detail("Press \(model.shortcut) anywhere and type a few letters of a window, tab or app.")
            } else {
                Detail("Once \(model.shortcut) works, press it and type a few letters of a window, tab or app.")
            }
            HStack(spacing: 18) {
                Keys(model.shortcut, size: 18)
                Image(systemName: "arrow.right")
                    .font(.system(size: 15, weight: .medium))
                    .foregroundStyle(.secondary)
                    .accessibilityHidden(true)
                PanelPicture(browser: model.browsers.first?.browser)
            }
            .frame(maxWidth: .infinity, minHeight: 156)
            .card()
            login
                .padding(.top, 6)
        }
    }

    @ViewBuilder private var login: some View {
        if let opensAtLogin = model.opensAtLogin {
            Toggle("Launch Lightswitch at login", isOn: Binding(get: { opensAtLogin }, set: { model.setOpensAtLogin($0) }))
                .toggleStyle(.checkbox)
        } else {
            Detail("Move Lightswitch to Applications so it can launch at login.")
        }
    }

    private var footer: some View {
        HStack {
            if model.step > 1 {
                Button("Back") { model.step -= 1 }
            }
            Spacer(minLength: 12)
            if let needed {
                Button("Not Now") { model.advance() }
                Button(needed.title, action: needed.action)
                    .prominent(true)
                    // Return mustn't change the shortcut of someone who's only pressing it to get through.
                    .keyboardShortcut(model.step == 2 ? nil : .defaultAction)
            } else {
                Button(model.step == WelcomeModel.steps.count ? "Done" : "Continue") { model.advance() }
                    .keyboardShortcut(.defaultAction)
            }
        }
        .controlSize(.large)
    }

    /// What's to be done on this page, if Lightswitch can't do without it. It takes Continue's place, so Return doesn't skip it.
    private var needed: (title: String, action: () -> Void)? {
        switch model.step {
        case 1 where model.needsRelaunch: ("Relaunch Lightswitch", model.relaunch)
        case 1 where model.access == .nothing: ("Allow Access…", model.requestAccess)
        case 2 where model.shortcutIsReady: nil
        case 2 where model.canUseAlternative: ("Use \(WelcomeModel.alternative)", model.useAlternative)
        case 2: ("Choose Another…", model.changeShortcut)
        default: nil
        }
    }
}

/// A step's number, which turns into a check mark once it's done. Filled for the one that's shown.
private struct StepMark: View {
    let number: Int
    let isCurrent: Bool
    let isDone: Bool

    var body: some View {
        ZStack {
            if isCurrent || isDone {
                Circle().fill(isCurrent ? Color(nsColor: SelectedRowColors.background) : .green)
            } else {
                Circle().strokeBorder(.secondary.opacity(0.6), lineWidth: 1.5)
            }
            Group {
                if isDone {
                    Image(systemName: "checkmark").font(.system(size: 9, weight: .bold))
                } else {
                    Text("\(number)").font(.system(size: 11, weight: .semibold))
                }
            }
            .foregroundStyle(isCurrent ? Color(nsColor: SelectedRowColors.text) : isDone ? .white : .secondary)
        }
        .frame(width: 20, height: 20)
        .accessibilityHidden(true) // the check mark would make VoiceOver call the step selected
    }
}

/// The switch to look for in System Settings, whose pane is called `pane`.
private struct SwitchPicture: View {
    let pane: String
    let isOn: Bool
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 5) {
                ForEach(0..<3) { _ in Circle().fill(.quaternary).frame(width: 7, height: 7) }
                Text(pane)
                    .font(.system(size: 11, weight: .semibold))
                    .padding(.leading, 6)
                Spacer()
            }
            .padding(10)
            Divider()
            HStack(spacing: 8) {
                Image(nsImage: NSApp.applicationIconImage)
                    .resizable()
                    .interpolation(.high)
                    .frame(width: 26, height: 26)
                Text("Lightswitch")
                    .font(.system(size: 13))
                Spacer()
                Capsule()
                    .fill(isOn ? AnyShapeStyle(Color.accentColor) : AnyShapeStyle(.tertiary))
                    .frame(width: 36, height: 20)
                    .overlay(alignment: isOn ? .trailing : .leading) {
                        Circle().fill(.white).padding(2)
                    }
                    .overlay(alignment: .bottomTrailing) {
                        if !isOn {
                            Image(systemName: "cursorarrow")
                                .font(.system(size: 17))
                                .offset(x: 4, y: 12)
                        }
                    }
            }
            .padding(12)
        }
        .frame(width: 320)
        .pictureFrame()
        .animation(reduceMotion ? nil : .easeInOut(duration: 0.25), value: isOn)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel("Lightswitch's switch under \(pane), \(isOn ? "on" : "off")")
        .accessibilityAddTraits(.isImage)
    }
}

/// The panel after typing a few letters, with a window, a tab and an app.
private struct PanelPicture: View {
    let browser: Browser?

    var body: some View {
        VStack(alignment: .leading, spacing: 2) {
            HStack(spacing: 7) {
                Image(systemName: "magnifyingglass").foregroundStyle(.secondary)
                Text("not")
                Rectangle().fill(Color.accentColor).frame(width: 1.5, height: 15).padding(.leading, -6)
            }
            .font(.system(size: 14))
            .padding(.horizontal, 8)
            .padding(.vertical, 6)
            row(icon(of: "TextEdit"), "Travel ", "not", "es", "TextEdit", isSelected: true)
            if let browser { row(browser.icon, "Release ", "not", "es", browser.name) }
            row(icon(of: "Notes"), "", "Not", "es", "Open")
        }
        .padding(6)
        .frame(width: 250)
        .pictureFrame()
        .accessibilityHidden(true) // the text says it
    }

    private func icon(of app: String) -> NSImage { NSWorkspace.shared.icon(forFile: "/System/Applications/\(app).app") }

    private func row(_ icon: NSImage, _ before: String, _ hit: String, _ after: String, _ detail: String, isSelected: Bool = false) -> some View {
        HStack(spacing: 7) {
            Image(nsImage: icon)
                .resizable()
                .interpolation(.high)
                .frame(width: 18, height: 18)
            Text("\(before)\(Text(hit).bold())\(after)")
                .font(.system(size: 12))
            Spacer(minLength: 8)
            Text(detail)
                .font(.system(size: 10))
                .opacity(isSelected ? 1 : 0.6)
        }
        .padding(.horizontal, 8)
        .padding(.vertical, 5)
        .foregroundStyle(isSelected ? Color(nsColor: SelectedRowColors.text) : .primary)
        .background(RoundedRectangle(cornerRadius: 6, style: .continuous)
            .fill(isSelected ? Color(nsColor: SelectedRowColors.background) : .clear))
    }
}

private struct Page<Content: View>: View {
    let title: String
    var size: CGFloat = 22
    @ViewBuilder var content: () -> Content

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(title)
                .font(.system(size: size, weight: .semibold))
                .accessibilityAddTraits(.isHeader)
            content()
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }
}

private extension View {
    /// What a page is about, set off from its text.
    func card() -> some View {
        padding(14)
            .background(RoundedRectangle(cornerRadius: 12, style: .continuous).fill(Color(nsColor: .quaternarySystemFill)))
            .padding(.top, 8)
    }

    /// A small window in a picture.
    func pictureFrame() -> some View {
        background(RoundedRectangle(cornerRadius: 10, style: .continuous).fill(Color(nsColor: .controlColor).opacity(0.5)))
            .overlay(RoundedRectangle(cornerRadius: 10, style: .continuous).strokeBorder(Color(nsColor: .separatorColor)))
    }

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
        font(.system(size: 13))
            .foregroundStyle(.secondary)
            .fixedSize(horizontal: false, vertical: true)
    }
}

/// A shortcut drawn as the keys to press.
private struct Keys: View {
    let shortcut: Shortcut
    let size: CGFloat

    init(_ shortcut: Shortcut, size: CGFloat) {
        self.shortcut = shortcut
        self.size = size
    }

    var body: some View {
        let modifiers = Shortcut.symbols(for: shortcut.modifierFlags)
        HStack(spacing: size * 0.25) {
            ForEach(modifiers.map(String.init) + [String(shortcut.description.dropFirst(modifiers.count))], id: \.self) { key in
                Text(key)
                    .font(.system(size: size, weight: .medium))
                    .fixedSize()
                    .padding(.horizontal, size * 0.5)
                    .padding(.vertical, size * 0.3)
                    .background(RoundedRectangle(cornerRadius: size * 0.35, style: .continuous).fill(Color(nsColor: .controlColor).opacity(0.5)))
                    .overlay(RoundedRectangle(cornerRadius: size * 0.35, style: .continuous).strokeBorder(Color(nsColor: .separatorColor)))
            }
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(shortcut.description)
        .accessibilityAddTraits(.isStaticText)
    }
}

private struct BrowserRowView: View {
    let row: WelcomeModel.BrowserRow
    @ObservedObject var model: WelcomeModel

    private var browser: Browser { row.browser }

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 8) {
                Image(nsImage: browser.icon)
                    .resizable()
                    .interpolation(.high)
                    .frame(width: 22, height: 22)
                    .accessibilityHidden(true)
                Text(browser.name)
                    .font(.system(size: 13))
                Spacer(minLength: 8)
                let hasHistory = browser.features.contains(.websites)
                if row.isAttached {
                    toggle(.tabs, "Tabs", isOn: row.tabs)
                    if hasHistory { toggle(.websites, "History", isOn: row.websites) }
                } else {
                    Text(hasHistory ? "Tabs and history" : "Tabs")
                        .font(.system(size: 12))
                        .foregroundStyle(.secondary)
                }
                Button(row.isAttached ? "Detach" : "Attach") { row.isAttached ? model.detach(browser) : model.attach(browser) }
                    .controlSize(.small)
                    .padding(.leading, 6)
                    .accessibilityLabel("\(row.isAttached ? "Detach" : "Attach") \(browser.name)")
            }
            missing
                .padding(.leading, 30)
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
