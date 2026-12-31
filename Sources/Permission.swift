import AppKit
import notify

/// The macOS permission that lets Lightswitch read window titles and bring a window forward. macOS has renamed it twice,
/// and since 27.3 it can cover only some apps. What macOS answers is passed in here rather than asked for, so every
/// version's behaviour can be tried on any Mac; `Accessibility` below does the asking.
enum Permission {
    /// Up to macOS 26.
    case accessibility
    /// macOS 27.0 to 27.2.
    case deviceControl
    /// macOS 27.3 and later, where "Accessibility" is a separate permission, for assistive apps only.
    case protectionOverride

    static let current = Permission(ProcessInfo.processInfo.operatingSystemVersion)

    init(_ version: OperatingSystemVersion) {
        switch (version.majorVersion, version.minorVersion) {
        case (...26, _): self = .accessibility
        case (27, ..<3): self = .deviceControl
        default: self = .protectionOverride
        }
    }

    /// What System Settings calls it.
    var name: String {
        switch self {
        case .accessibility: "Accessibility"
        case .deviceControl: "Device Control and Data Access"
        case .protectionOverride: "System & App Protection Override"
        }
    }

    /// The name as something to allow.
    var access: String { self == .accessibility ? "Accessibility access" : name }

    var menuTitle: String { self == .accessibility ? "Grant Accessibility Access…" : "Grant \(name)…" }

    /// What to do in System Settings, for the versions where there's no switch waiting to be turned on. Markdown.
    var steps: [String] {
        guard self == .protectionOverride else { return [] }
        return [
            "Click **+** and choose Lightswitch, from Applications if it isn't offered. Already listed? Remove it with **−** first.",
            "Choose **Override System Protections**. With **Choose Apps**, Lightswitch only sees the apps you pick.",
            "Click **OK** on each of the five warnings, then **Allow \(name)**.",
            "Enter your password.",
        ]
    }

    // MARK: How much is allowed

    /// The raw values are what a fresh copy of Lightswitch exits with (see `Accessibility.answerFreshCheck`), out of the
    /// way of the usual codes.
    enum Access: Int32 {
        case nothing = 20
        /// Only the apps chosen in System Settings.
        case someApps
        case allApps

        /// `trusted`: what macOS answers without being asked about particular apps, which since 27.3 is yes as soon as
        /// one app is allowed. `trustedForAll`: what it answers about all apps, or nil before 27.3, which can't be asked.
        init(trusted: Bool, trustedForAll: Bool?) {
            self = trustedForAll ?? trusted ? .allApps : trusted ? .someApps : .nothing
        }
    }

    /// What macOS says Lightswitch may do.
    struct Answer: Equatable {
        var access: Access
        /// With access to some apps, which of the ones asked about.
        var allowed: Set<String> = []
    }

    // MARK: Asking for it

    enum Request {
        /// Clears Lightswitch's own entry and has macOS ask afresh.
        case clearAndPrompt
        /// Clears the entry of the build before this one, then opens System Settings, where the user adds this one.
        case clearAndOpenSettings
        /// Only opens System Settings.
        case openSettings
    }

    /// What asking for the permission takes. Since 27.3 apps are added by hand, and clearing the entry would undo that,
    /// so it's only cleared if it's an earlier build's and `freshAccess`, what a fresh copy of Lightswitch was told, is
    /// that nothing is allowed. This copy can still be told that after the user has allowed it.
    func request(lostToUpdate: Bool, freshAccess: Access?) -> Request {
        guard self == .protectionOverride else { return .clearAndPrompt }
        return lostToUpdate && freshAccess == .nothing ? .clearAndOpenSettings : .openSettings
    }

    // MARK: Losing it to an update

    // macOS ties the permission to the app's code requirement, which for an ad-hoc signed app is that exact build. So
    // Lightswitch notes the requirement that last had access: if this build's is another, the entry in System Settings
    // is the earlier build's.

    /// Noted for a version from before Lightswitch kept track, whose requirement isn't known.
    static let earlierVersion = "earlier version"
    /// Noted when no build has had access that System Settings could still list.
    static let noBuild = ""

    /// What to note the first time Lightswitch keeps track.
    static func firstNote(hasRunBefore: Bool) -> String { hasRunBefore ? earlierVersion : noBuild }

    static func isLostToUpdate(noted: String?, requirement: String?) -> Bool {
        guard let noted, noted != noBuild, let requirement else { return false }
        return noted != requirement
    }

    // MARK: What to tell the user

    enum Notice: Equatable {
        /// Nothing is allowed.
        case needed
        /// Only some apps are.
        case partial
        /// The user has changed what's allowed, but macOS still gives this copy of Lightswitch the old answer.
        case relaunch

        /// The panel's line about it, and its button.
        func line(for permission: Permission) -> (text: String, button: String) {
            switch self {
            case .needed: ("Allow \(permission.access) to see window titles", "Allow…")
            case .partial: ("Lightswitch can only see some apps", "Open Settings…")
            case .relaunch: ("Relaunch Lightswitch to finish changing its access", "Relaunch")
            }
        }
    }

    /// `fresh` is what a fresh copy of Lightswitch was told about the same apps, if there was a reason to ask one.
    static func notice(for answer: Answer, fresh: Answer? = nil) -> Notice? {
        if let fresh, fresh != answer { return .relaunch }
        switch answer.access {
        case .nothing: return .needed
        case .someApps: return .partial
        case .allApps: return nil
        }
    }
}

/// What macOS lets Lightswitch do with other apps, and asking for it. Main thread only, except `access` and `allows`.
enum Accessibility {
    // MARK: What's allowed

    /// Nothing asks other apps anything over Accessibility until they're allowed: an app that turned down a request
    /// from Lightswitch keeps refusing it after access is granted, until Lightswitch restarts.
    static var access: Permission.Access {
        #if DEMO
        return .allApps // demo recordings use sample windows and never touch other apps
        #else
        return Permission.Access(trusted: AXIsProcessTrusted(), trustedForAll: Target.all.flatMap(isTrusted))
        #endif
    }

    /// Whether Lightswitch may ask the app anything. Pass `access` when going through several apps.
    static func allows(_ bundleID: String?, given access: Permission.Access = access) -> Bool {
        switch access {
        case .nothing: false
        case .someApps: bundleID.flatMap { isTrusted(for: $0 as CFString) } ?? false
        case .allApps: true
        }
    }

    /// Asks about one app, or all of them. nil before macOS 27.3.
    private static func isTrusted(for target: CFString) -> Bool? {
        Target.key.map { AXIsProcessTrustedWithOptions([$0: target] as CFDictionary) }
    }

    /// New in macOS 27.3, so they're looked up at run time: Lightswitch still builds with older SDKs and runs on older
    /// systems, where they're nil.
    private enum Target {
        static let key = constant("kAXTrustedCheckOptionTargetBundleIdentifier")
        static let all = constant("kAXTrustedCheckTargetAllApplications")

        private static func constant(_ name: String) -> CFString? {
            let everywhere = UnsafeMutableRawPointer(bitPattern: -2) // RTLD_DEFAULT, which Swift doesn't import
            return dlsym(everywhere, name)?.assumingMemoryBound(to: CFString.self).pointee
        }
    }

    // MARK: Changes while Lightswitch runs

    /// What a fresh copy was told after the permission changed, while that's not what this one is told.
    private static var fresh: (answer: Permission.Answer, apps: [String])?
    private static var token = NOTIFY_TOKEN_INVALID
    private static var pendingCheck: DispatchWorkItem?

    /// What to tell the user about the permission right now, if anything.
    static var notice: Permission.Notice? {
        let access = access
        if access != .nothing { noteGrant() }
        guard let known = fresh else { return Permission.notice(for: Permission.Answer(access: access)) }
        let notice = Permission.notice(for: answer(about: known.apps), fresh: known.answer)
        if notice != .relaunch { fresh = nil } // macOS caught up
        return notice
    }

    /// How much the user has allowed, even if this copy has to be relaunched to get it.
    static var grantedAccess: Permission.Access { fresh?.answer.access ?? access }

    private static func answer(about apps: [String]) -> Permission.Answer {
        let access = access
        return Permission.Answer(access: access, allowed: access == .someApps ? Set(apps.filter { allows($0, given: access) }) : [])
    }

    /// Call at launch, before the welcome window, with whether an earlier launch got through that.
    static func start(hasRunBefore: Bool) {
        let defaults = UserDefaults.standard
        if defaults.string(forKey: grantedKey) == nil {
            defaults.set(Permission.firstNote(hasRunBefore: hasRunBefore), forKey: grantedKey)
        }
        if access != .nothing { noteGrant() }
        // Before 27.3 macOS gives a running app the new answer.
        guard Permission.current == .protectionOverride else { return }
        // Undocumented, but what macOS's own sandboxd listens to. It's posted when any app's permissions change, and can
        // come before System Settings has saved which apps were chosen, so this waits a little.
        notify_register_dispatch("com.apple.tcc.access.changed", &token, .main) { _ in
            pendingCheck?.cancel()
            let check = DispatchWorkItem { checkForChange() }
            pendingCheck = check
            DispatchQueue.main.asyncAfter(deadline: .now() + 1, execute: check)
        }
    }

    /// Finds out whether macOS tells a fresh copy of Lightswitch something else than this one, which it can after the
    /// user changes what's allowed.
    static func checkForChange() {
        guard Permission.current == .protectionOverride else { return }
        let apps = Set(NSWorkspace.shared.runningApplications.filter { $0.activationPolicy == .regular }.compactMap(\.bundleIdentifier))
            .sorted()
        askFreshCopy(about: apps) { answer in
            guard let answer else { return }
            fresh = answer == self.answer(about: apps) ? nil : (answer, apps)
        }
    }

    private static let freshCheckArgument = "--check-access"

    /// In a copy that was only started to be asked: prints which of the apps it was given are allowed and exits with how
    /// much is. Otherwise does nothing.
    static func answerFreshCheck() {
        let arguments = CommandLine.arguments.dropFirst()
        guard arguments.first == freshCheckArgument else { return }
        let answer = answer(about: Array(arguments.dropFirst()))
        print(answer.allowed.sorted().joined(separator: "\n"))
        exit(answer.access.rawValue)
    }

    /// Starts another copy of Lightswitch just to ask it what it's allowed to do. Calls back on the main thread, with
    /// nil if it didn't say.
    private static func askFreshCopy(about apps: [String], completion: @escaping (Permission.Answer?) -> Void) {
        DispatchQueue.global(qos: .userInitiated).async {
            let answer = Bundle.main.executableURL.flatMap { freshAnswer(from: $0, about: apps) }
            DispatchQueue.main.async { completion(answer) }
        }
    }

    static func freshAnswer(from executable: URL, about apps: [String]) -> Permission.Answer? {
        let copy = Process(), output = Pipe()
        copy.executableURL = executable
        copy.arguments = [freshCheckArgument] + apps
        copy.standardOutput = output
        do { try copy.run() } catch { return nil }
        // One that hangs, or an older version put in this one's place, which would just run.
        let timeout = DispatchWorkItem { copy.terminate() }
        DispatchQueue.global().asyncAfter(deadline: .now() + 3, execute: timeout)
        let allowed = output.fileHandleForReading.readDataToEndOfFile()
        copy.waitUntilExit()
        timeout.cancel()
        guard copy.terminationReason == .exit, let access = Permission.Access(rawValue: copy.terminationStatus) else { return nil }
        return Permission.Answer(access: access, allowed: Set(String(decoding: allowed, as: UTF8.self).split(separator: "\n").map(String.init)))
    }

    // MARK: The build that has it

    private static let grantedKey = "buildWithAccess"
    private static var hasNotedGrant = false

    private static func noteGrant() {
        #if !DEMO
        guard !hasNotedGrant, let requirement else { return }
        hasNotedGrant = true
        UserDefaults.standard.set(requirement, forKey: grantedKey)
        #endif
    }

    /// This build's code requirement: what macOS knows it by.
    private static let requirement: String? = {
        var code: SecCode?, onDisk: SecStaticCode?, requirement: SecRequirement?, text: CFString?
        guard SecCodeCopySelf([], &code) == errSecSuccess, let code,
              SecCodeCopyStaticCode(code, [], &onDisk) == errSecSuccess, let onDisk,
              SecCodeCopyDesignatedRequirement(onDisk, [], &requirement) == errSecSuccess, let requirement,
              SecRequirementCopyString(requirement, [], &text) == errSecSuccess else { return nil }
        return text as String?
    }()

    // MARK: Asking

    /// Asks for access, in whatever way this macOS has.
    static func request() {
        let permission = Permission.current
        let lost = Permission.isLostToUpdate(noted: UserDefaults.standard.string(forKey: grantedKey), requirement: requirement)
        guard permission == .protectionOverride, lost else {
            return perform(permission.request(lostToUpdate: lost, freshAccess: nil))
        }
        askFreshCopy(about: []) { perform(permission.request(lostToUpdate: lost, freshAccess: $0?.access)) }
    }

    /// Changes nothing.
    static func openSettings() {
        NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility")!)
    }

    private static func perform(_ request: Permission.Request) {
        switch request {
        case .clearAndPrompt:
            // After an update, macOS keeps the old build's entry in the list, still switched on but no longer matching
            // this build, and won't prompt again. Clearing our own entry makes it ask afresh.
            clearEntry()
            _ = AXIsProcessTrustedWithOptions(["AXTrustedCheckOptionPrompt": true] as CFDictionary)
        case .clearAndOpenSettings:
            clearEntry()
            // Whatever is listed from here on is this build's.
            UserDefaults.standard.set(Permission.noBuild, forKey: grantedKey)
            openSettings()
        case .openSettings:
            openSettings()
        }
    }

    /// Before this build first tries to read another app's data, which macOS 27 has a switch for under Files & Folders. It
    /// turns a switch left by an older build off again as soon as this one tries, however often the user turns it on.
    static func clearOldDataEntry() {
        #if !DEMO
        let key = "buildThatReadData"
        guard let requirement, UserDefaults.standard.string(forKey: key) != requirement else { return }
        clearEntry(of: "SystemPolicyAppDataDetailed")
        UserDefaults.standard.set(requirement, forKey: key)
        #endif
    }

    private static func clearEntry(of service: String = "Accessibility") {
        let reset = Process()
        reset.executableURL = URL(fileURLWithPath: "/usr/bin/tccutil")
        reset.arguments = ["reset", service, Bundle.main.bundleIdentifier ?? "com.aftabkhan.lightswitch"]
        do {
            try reset.run()
            reset.waitUntilExit()
        } catch {
            NSLog("Lightswitch: could not reset the \(service) entry: \(error)")
        }
    }

    // MARK: Relaunching

    /// Quits, and opens Lightswitch again once it has, with `argument`.
    @MainActor
    static func relaunch(with argument: String) {
        let opener = Process()
        opener.executableURL = URL(fileURLWithPath: "/bin/sh")
        opener.arguments = ["-c", "while kill -0 \"$0\" 2>/dev/null; do sleep 0.1; done; exec /usr/bin/open \"$1\" --args \"$2\"",
                            String(getpid()), Bundle.main.bundlePath, argument]
        do { try opener.run() } catch { return NSSound.beep() }
        NSApp.terminate(nil)
    }
}
