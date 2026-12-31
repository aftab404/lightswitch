import AppKit
import CryptoKit
import SQLite3

/// The pages visited most in the default browser, which its address bar suggests too. They're read from its history when the
/// panel opens, if the user turned that on, and only ever kept in memory. Its state is only touched on the main thread.
enum BrowserHistory {
    struct Page {
        let url: URL
        let title: String
        let address: String
        /// How likely it's the one that's wanted, before anything is typed.
        let score: Double
        fileprivate(set) var lastVisit: Date
        fileprivate let titleText: Fuzzy.Text
        fileprivate let addressText: Fuzzy.Text
        fileprivate let topLevelDomain: Range<Int>?
        fileprivate let domainLength: Int

        init(url: URL, title: String, score: Double, lastVisit: Date = .distantPast) {
            let address = PageAddress(url.absoluteString)
            self.url = url
            self.address = address.text
            self.title = title.isEmpty ? address.text : title
            self.score = score
            self.lastVisit = lastVisit
            titleText = Fuzzy.Text(Array(title)) // empty if it hasn't one: the address is searched anyway
            addressText = Fuzzy.Text(Array(address.text))
            topLevelDomain = address.topLevelDomain
            domainLength = address.domain.count
        }
    }

    struct Browser {
        let name: String
        fileprivate let folder: URL
    }

    /// Called after its pages were read.
    static var onUpdate: @MainActor () -> Void = {}
    /// The likeliest first.
    private(set) static var pages: [Page] = []
    private static var lastRead: Date?
    private static var isReading = false
    /// The likeliest ones have about everything that's searched for, and each costs time with every letter typed.
    private static let maxPages = 2000

    private static let isOnKey = "suggestsWebsites"

    /// Off unless the user turns it on in Setup.
    static var isOn: Bool {
        get { UserDefaults.standard.bool(forKey: isOnKey) }
        set {
            UserDefaults.standard.set(newValue, forKey: isOnKey)
            lastRead = nil
            if newValue { refreshIfChanged() } else { pages = [] }
        }
    }

    /// The default browser, which is where pages open too. nil if its history isn't kept the way Chrome does.
    static var browser: Browser? {
        guard let app = NSWorkspace.shared.urlForApplication(toOpen: URL(string: "https://example.com")!),
              let id = Bundle(url: app)?.bundleIdentifier, let folder = folders[id] else { return nil }
        let support = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Application Support")
        return Browser(name: app.deletingPathExtension().lastPathComponent, folder: support.appendingPathComponent(folder))
    }

    private static let folders = [
        "com.google.Chrome": "Google/Chrome", "com.brave.Browser": "BraveSoftware/Brave-Browser", "com.microsoft.edgemac": "Microsoft Edge",
        "com.vivaldi.Vivaldi": "Vivaldi", "org.chromium.Chromium": "Chromium",
    ]

    /// Whether macOS lets Lightswitch read it. From macOS 27 that takes a switch in System Settings, which lists
    /// Lightswitch once it has tried.
    static func isReadable(_ browser: Browser) -> Bool {
        Accessibility.clearOldDataEntry()
        let file = open(historyFile(of: browser).path, O_RDONLY)
        if file >= 0 { close(file) }
        return file >= 0
    }

    /// The one of the profile that was used last, where pages open.
    private static func historyFile(of browser: Browser) -> URL {
        struct State: Decodable {
            struct Profile: Decodable { let last_used: String? }
            let profile: Profile?
        }
        let state = (try? Data(contentsOf: browser.folder.appendingPathComponent("Local State"))).flatMap { try? JSONDecoder().decode(State.self, from: $0) }
        let profile = state?.profile?.last_used.flatMap { $0.isEmpty ? nil : $0 } ?? "Default"
        return browser.folder.appendingPathComponent(profile).appendingPathComponent("History")
    }

    /// Reads it in the background, if it changed since the last time.
    static func refreshIfChanged() {
        guard isOn, !isReading, let browser else { return }
        Accessibility.clearOldDataEntry()
        isReading = true
        let last = lastRead
        DispatchQueue.global(qos: .userInitiated).async {
            let file = historyFile(of: browser)
            let changed = (try? FileManager.default.attributesOfItem(atPath: file.path))?[.modificationDate] as? Date
            let read = changed != nil && changed == last ? nil : read(file)
            DispatchQueue.main.async {
                isReading = false
                // Turned off meanwhile. Or it couldn't be read, maybe because the browser was just writing it: next time, then.
                guard isOn, let read else { return }
                lastRead = changed
                let removed = removed
                pages = removed.isEmpty ? read : read.filter { !isRemoved($0, in: removed) }
                onUpdate()
            }
        }
    }

    /// The pages in a history file, or nil if it can't be read.
    static func read(_ file: URL, now: Date = Date()) -> [Page]? {
        var database: OpaquePointer?
        defer { sqlite3_close(database) }
        // The browser keeps it locked. "Immutable" reads it regardless, and never writes anything next to it.
        let path = file.path.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) ?? ""
        guard sqlite3_open_v2("file:\(path)?mode=ro&immutable=1", &database, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nil) == SQLITE_OK else { return nil }

        // Times are in microseconds since 1601. The same pages Chrome suggests: typed, visited often, or just now.
        let epoch = 11_644_473_600.0
        let recent = Int64((now.timeIntervalSince1970 - 3 * 86400 + epoch) * 1_000_000)
        var statement: OpaquePointer?
        defer { sqlite3_finalize(statement) }
        guard sqlite3_prepare_v2(database, """
            SELECT url, title, visit_count, typed_count, last_visit_time FROM urls
            WHERE hidden = 0 AND url LIKE 'http%' AND (typed_count > 0 OR visit_count > 3 OR last_visit_time > ?)
            """, -1, &statement, nil) == SQLITE_OK, sqlite3_bind_int64(statement, 1, recent) == SQLITE_OK else { return nil }

        var found: [(url: URL, title: String, score: Double, lastVisit: Date)] = []
        var status = sqlite3_step(statement)
        while status == SQLITE_ROW {
            if let text = sqlite3_column_text(statement, 0).map({ String(cString: $0) }), let url = URL(string: text), !isGoogleSearch(url) {
                let title = sqlite3_column_text(statement, 1).map { String(cString: $0) } ?? ""
                let visits = Double(sqlite3_column_int64(statement, 2)), typed = Double(sqlite3_column_int64(statement, 3))
                let lastVisit = Date(timeIntervalSince1970: Double(sqlite3_column_int64(statement, 4)) / 1_000_000 - epoch)
                let days = now.timeIntervalSince(lastVisit) / 86400
                let recency = days < 4 ? 1 : days < 14 ? 0.7 : days < 31 ? 0.5 : days < 90 ? 0.3 : 0.1
                found.append((url, title, (visits + 5 * typed).squareRoot() * recency, lastVisit))
            }
            status = sqlite3_step(statement)
        }
        guard status == SQLITE_DONE else { return nil }

        // Pages that would look the same, like an inbox with something different open, are listed once.
        var places: [String: Int] = [:]
        var pages: [Page] = []
        for (url, title, score, lastVisit) in found.sorted(by: { $0.score > $1.score }) where pages.count < maxPages {
            let page = Page(url: url, title: title, score: score, lastVisit: lastVisit)
            if let place = places["\(page.address)\n\(page.title)"] {
                pages[place].lastVisit = max(pages[place].lastVisit, lastVisit)
            } else {
                places["\(page.address)\n\(page.title)"] = pages.count
                pages.append(page)
            }
        }
        return pages
    }

    /// What was searched for before can be searched for again, and would crowd out the pages.
    private static func isGoogleSearch(_ url: URL) -> Bool {
        url.path == "/search" && PageAddress(url.absoluteString).domain.hasPrefix("google.")
    }

    // MARK: Removing

    /// When pages were removed, by their fingerprint.
    private static var removed: [String: Date] {
        get { UserDefaults.standard.dictionary(forKey: "removedWebsites") as? [String: Date] ?? [:] }
        set { UserDefaults.standard.set(newValue, forKey: "removedWebsites") }
    }

    /// Doesn't suggest the page any more, until it's visited again. The browser's own history stays as it is.
    static func remove(_ url: URL) {
        removed[fingerprint(of: url)] = Date()
        pages.removeAll { $0.url == url }
    }

    static func isRemoved(_ page: Page, in removed: [String: Date]) -> Bool {
        removed[fingerprint(of: page.url)].map { page.lastVisit <= $0 } ?? false
    }

    /// What's saved of a removed page, so its address isn't written down. It's the same whatever comes after "#", which in
    /// Gmail, say, is the message that's open.
    static func fingerprint(of url: URL) -> String {
        let address = url.absoluteString.prefix { $0 != "#" }
        return SHA256.hash(data: Data(address.utf8)).map { String(format: "%02x", $0) }.joined()
    }

    // MARK: Searching

    struct Match {
        let page: Page
        let titleHits: Set<Int>
        let addressHits: Set<Int>
        /// Whether the address starts with one of the terms, as when typing it in an address bar.
        let startsAddress: Bool
    }

    /// The likeliest `limit` of `pages` that have every term.
    static func search(_ pages: [Page], for terms: [[Character]], limit: Int) -> [Match] {
        var found: [(score: Double, match: Match)] = []
        for page in pages {
            var score = page.score
            var titleHits: Set<Int> = [], addressHits: Set<Int> = []
            var isSite = true, startsAddress = false
            let isMatch = terms.allSatisfy { term in
                let unbroken = Fuzzy.substringMatch(term, in: page.addressText) { start in
                    // Anywhere in the domain, but not from ".com" on, and at the start of a word after it.
                    start < page.domainLength ? page.topLevelDomain?.contains(start) != true : page.addressText.bonus[start] > 0
                }
                if unbroken?.positions[0] == 0 { startsAddress = true }
                let inAddress = unbroken ?? lettersOfDomain(term, of: page)
                let inTitle = Fuzzy.substringMatch(term, in: page.titleText) { page.titleText.bonus[$0] > 0 }
                titleHits.formUnion(inTitle?.positions ?? [])
                addressHits.formUnion(inAddress?.positions ?? [])
                // As in an address bar, the start of the address counts most, then the rest of the domain.
                let start = inAddress?.positions[0] ?? page.domainLength
                score *= start == 0 ? 4 : start < page.domainLength ? 2 : 1
                if start >= page.domainLength { isSite = false }
                return inAddress != nil || inTitle != nil
            }
            guard isMatch else { continue }
            // The site itself before the pages on it, if that's all that was typed.
            if isSite, page.address.count == page.domainLength { score *= 4 }
            found.append((score, Match(page: page, titleHits: titleHits, addressHits: addressHits, startsAddress: startsAddress)))
        }
        return found.sorted { $0.score > $1.score }.prefix(limit).map(\.match)
    }

    /// Letters picked from the domain, from its first one on, as in "yt" for "youtube.com".
    private static func lettersOfDomain(_ term: [Character], of page: Page) -> Fuzzy.Match? {
        guard term.count > 1, let end = page.topLevelDomain?.lowerBound,
              let match = Fuzzy.match(term, in: page.addressText.part(0 ..< end)), match.positions[0] == 0 else { return nil }
        return match
    }
}
