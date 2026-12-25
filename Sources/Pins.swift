import AppKit

/// A row pinned to the top of the list with ⌘P: a window, a browser tab, or an app if neither is set. When its window or
/// tab is gone it stands for the app, so its row, and with it its number, stays where it is.
struct Pin: Codable, Equatable {
    /// There are as many as ⌘1 to ⌘9 reach.
    static let limit = 9

    var id = UUID()
    /// The app's bundle, as `InstalledApp.path` has it.
    let app: String
    let appName: String
    /// The process the window and tab IDs are from. Another one's can have the same IDs.
    var pid: pid_t?
    var windowID: CGWindowID?
    /// Finds the window again once its app has restarted, if it has the same title then.
    var windowTitle: String?
    /// Finds the tab again after it has gone to another page. Safari's tabs don't have one.
    var tabID: String?
    var url: String?

    /// How much of `other` is the same as the pinned tab's address, to tell a site's tabs apart.
    func sharedAddress(with other: String) -> Int {
        (url ?? "").commonPrefix(with: other).count
    }
}

/// Pins outlast Lightswitch and the Mac being restarted. They're kept in its preferences, on this Mac only.
extension Pin {
    private static let key = "pins"

    static var saved: [Pin] {
        UserDefaults.standard.data(forKey: key).flatMap { try? JSONDecoder().decode([Pin].self, from: $0) } ?? []
    }

    static func save(_ pins: [Pin]) {
        UserDefaults.standard.set(pins.isEmpty ? nil : try? JSONEncoder().encode(pins), forKey: key)
    }
}
