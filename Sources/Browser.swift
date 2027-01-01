import AppKit

/// A browser Lightswitch can be attached to. Until the user attaches it in the setup or the settings, nothing of it is read: its windows are
/// listed like any other app's. What they turned on there is all that's saved. Whether macOS allows it is asked every time,
/// since that's gone after each update.
struct Browser: Identifiable {
    enum Feature: String {
        /// Its open tabs, over Apple Events.
        case tabs
        /// The pages in its history.
        case websites
    }

    /// How its tabs are read.
    enum Family { case chromium, safari, arc, dia }

    /// The browsers there are, by bundle ID. `history` is the folder in Application Support that has its profiles, if it
    /// keeps its history the way Chrome does. Safari's would take access to the whole disk.
    static let known: [String: (family: Family, history: String?)] = [
        "com.google.Chrome": (.chromium, "Google/Chrome"),
        "com.brave.Browser": (.chromium, "BraveSoftware/Brave-Browser"),
        "com.microsoft.edgemac": (.chromium, "Microsoft Edge"),
        "com.vivaldi.Vivaldi": (.chromium, "Vivaldi"),
        "org.chromium.Chromium": (.chromium, "Chromium"),
        "company.thebrowser.dia": (.dia, nil),
        "com.apple.Safari": (.safari, nil),
    ]

    /// Its bundle ID.
    let id: String
    let app: URL
    let name: String
    let icon: NSImage

    /// nil if it isn't installed, or isn't one Lightswitch knows.
    init?(id: String) {
        guard Self.known[id] != nil, let app = NSWorkspace.shared.urlForApplication(withBundleIdentifier: id) else { return nil }
        self.id = id
        self.app = app
        name = app.deletingPathExtension().lastPathComponent
        icon = NSWorkspace.shared.icon(forFile: app.path)
    }

    /// The ones on this Mac, the default one first.
    static var installed: [Browser] {
        let first = defaultID
        return known.keys.compactMap(Browser.init).sorted {
            ($0.id == first) != ($1.id == first) ? $0.id == first : $0.name.localizedStandardCompare($1.name) == .orderedAscending
        }
    }

    private static var defaultID: String? {
        NSWorkspace.shared.urlForApplication(toOpen: URL(string: "https://example.com")!).flatMap { Bundle(url: $0)?.bundleIdentifier }
    }

    var features: [Feature] { Self.known[id]?.history == nil ? [.tabs] : [.tabs, .websites] }

    // MARK: What's turned on

    private static let key = "browsers"
    /// The features turned on in each attached browser, by bundle ID.
    private static var attached: [String: [String]] {
        get { UserDefaults.standard.dictionary(forKey: key) as? [String: [String]] ?? [:] }
        set { UserDefaults.standard.set(newValue, forKey: key) }
    }

    static func isOn(_ feature: Feature, in id: String) -> Bool { attached[id]?.contains(feature.rawValue) == true }

    /// The attached browsers with `feature` turned on.
    static func with(_ feature: Feature) -> [Browser] { attached.keys.filter { isOn(feature, in: $0) }.compactMap(Browser.init) }

    var isAttached: Bool { Self.attached[id] != nil }

    /// Turns on everything it has.
    func attach() { Self.attached[id] = features.map(\.rawValue) }

    func detach() { Self.attached[id] = nil }

    func turn(_ feature: Feature, on: Bool) {
        Self.attached[id] = (Self.attached[id] ?? []).filter { $0 != feature.rawValue } + (on ? [feature.rawValue] : [])
    }

    // MARK: Updating from 1.3

    /// Until 1.3 there was one switch for every browser's tabs, on from the start. Keeps that for people who had it, and
    /// notes for new ones that there's nothing to keep. Once.
    static func carryOver(hasRunBefore: Bool) {
        let defaults = UserDefaults.standard
        guard defaults.object(forKey: key) == nil else { return }
        attached = hasRunBefore ? carriedOver(installed: Array(known.keys.filter { Browser(id: $0) != nil }), default: defaultID,
                                              tabs: !defaults.bool(forKey: "browserTabsTurnedOff"), websites: defaults.bool(forKey: "suggestsWebsites")) : [:]
        for old in ["browserTabsTurnedOff", "suggestsWebsites"] { defaults.removeObject(forKey: old) }
    }

    static func carriedOver(installed: [String], default: String?, tabs: Bool, websites: Bool) -> [String: [String]] {
        var attached: [String: [String]] = [:]
        for id in installed {
            let websites = websites && id == `default` && known[id]?.history != nil
            let on = (tabs ? [Feature.tabs] : []) + (websites ? [.websites] : [])
            if !on.isEmpty { attached[id] = on.map(\.rawValue) }
        }
        return attached
    }
}
