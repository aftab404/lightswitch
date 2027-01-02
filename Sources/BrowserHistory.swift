import AppKit
import CryptoKit
import SQLite3

/// The pages visited most in the attached browsers, which their address bars suggest too. They're read from their histories
/// when the panel opens, if that's turned on, and only ever kept in memory. Its state is only touched on the main thread.
enum BrowserHistory {
    struct Page {
        let url: URL
        /// Whose history it's in, which is where it opens.
        let browser: Browser?
        let title: String
        let address: String
        /// How likely it's the one that's wanted, before anything is typed.
        let score: Double
        fileprivate(set) var lastVisit: Date
        /// The addresses of the pages that look the same, which are listed as this one.
        fileprivate(set) var twins: [URL] = []
        fileprivate let titleText: Fuzzy.Text
        fileprivate let addressText: Fuzzy.Text
        fileprivate let topLevelDomain: Range<Int>?
        fileprivate let domainLength: Int

        init(url: URL, title: String, score: Double, lastVisit: Date = .distantPast, browser: Browser? = nil) {
            let address = PageAddress(url.absoluteString)
            self.url = url
            self.browser = browser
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

    /// Called after a browser's pages were read.
    static var onUpdate: @MainActor () -> Void = {}
    /// Every browser's, the likeliest first.
    private(set) static var pages: [Page] = []
    /// What was read from each browser, by bundle ID, and when its history had last changed then.
    private static var histories: [String: (changed: Date?, pages: [Page])] = [:] {
        didSet { pages = merged(histories.values.map(\.pages)) }
    }
    private static var reading: Set<String> = []
    /// The likeliest ones have about everything that's searched for, and each costs time with every letter typed.
    private static let maxPages = 2000

    /// Whether macOS lets Lightswitch read a browser's. From macOS 27 that takes a switch in System Settings, which lists
    /// Lightswitch once it has tried. Calls back on the main thread.
    static func checkAccess(to browser: Browser, completion: @escaping @MainActor (Bool) -> Void) {
        Accessibility.clearOldDataEntry()
        DispatchQueue.global(qos: .userInitiated).async {
            // A browser that was never opened has no files yet, and nothing to allow. "Local State" says whose history it is,
            // so that has to be readable too.
            let history = historyFile(of: browser)
            let state = history?.deletingLastPathComponent().deletingLastPathComponent().appendingPathComponent("Local State")
            let isReadable = [state, history].allSatisfy { [nil, ENOENT].contains(openError($0)) }
            DispatchQueue.main.async { completion(isReadable) }
        }
    }

    /// Why `file` can't be read, or nil if it can. Only opening it says what macOS allows.
    private static func openError(_ file: URL?) -> Int32? {
        guard let file else { return EINVAL }
        let opened = open(file.path, O_RDONLY)
        guard opened < 0 else { return close(opened) == 0 ? nil : errno }
        return errno
    }

    /// The one of the profile that was used last, where pages open.
    private static func historyFile(of browser: Browser) -> URL? {
        guard let folder = Browser.known[browser.id]?.history else { return nil }
        let profiles = FileManager.default.homeDirectoryForCurrentUser.appendingPathComponent("Library/Application Support/\(folder)")
        struct State: Decodable {
            struct Profile: Decodable { let last_used: String? }
            let profile: Profile?
        }
        let state = (try? Data(contentsOf: profiles.appendingPathComponent("Local State"))).flatMap { try? JSONDecoder().decode(State.self, from: $0) }
        let profile = state?.profile?.last_used.flatMap { $0.isEmpty ? nil : $0 } ?? "Default"
        return profiles.appendingPathComponent(profile).appendingPathComponent("History")
    }

    /// Reads the ones that changed since the last time, in the background, and lets go of the ones that were turned off.
    static func refresh() {
        let browsers = Browser.with(.websites)
        let on = Set(browsers.map(\.id))
        if !on.isSuperset(of: histories.keys) { histories = histories.filter { on.contains($0.key) } }
        if !browsers.isEmpty { Accessibility.clearOldDataEntry() }
        for browser in browsers where reading.insert(browser.id).inserted {
            let last = histories[browser.id]?.changed
            DispatchQueue.global(qos: .userInitiated).async {
                let file = historyFile(of: browser)
                let changed = file.flatMap { (try? FileManager.default.attributesOfItem(atPath: $0.path))?[.modificationDate] as? Date }
                let read = changed != nil && changed == last ? nil : file.flatMap { read($0, of: browser) }
                let isGone = read == nil && openError(file) != nil
                DispatchQueue.main.async {
                    reading.remove(browser.id)
                    guard Browser.isOn(.websites, in: browser.id) else { return } // turned off meanwhile
                    guard let read else {
                        // Deleted or not allowed any more. Otherwise the browser may just have been writing it: next time, then.
                        if isGone, histories.removeValue(forKey: browser.id) != nil { onUpdate() }
                        return
                    }
                    let removed = removed
                    histories[browser.id] = (changed, removed.isEmpty ? read : read.filter { !isRemoved($0, in: removed) })
                    onUpdate()
                }
            }
        }
    }

    /// The likeliest of all browsers' pages. One that's in several opens in the browser it's visited most in.
    static func merged(_ histories: [[Page]]) -> [Page] {
        guard histories.count > 1 else { return histories.first ?? [] }
        var seen: Set<URL> = []
        return Array(histories.joined().sorted { $0.score > $1.score }.filter { seen.insert($0.url).inserted }.prefix(maxPages))
    }

    /// The pages in a history file, or nil if it can't be read.
    static func read(_ file: URL, of browser: Browser? = nil, now: Date = Date()) -> [Page]? {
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
            if let text = sqlite3_column_text(statement, 0).map({ String(cString: $0) }), let url = Web.url(text), !isSearch(url) {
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
            let page = Page(url: url, title: title, score: score, lastVisit: lastVisit, browser: browser)
            if let place = places["\(page.address)\n\(page.title)"] {
                pages[place].lastVisit = max(pages[place].lastVisit, lastVisit)
                pages[place].twins.append(url)
            } else {
                places["\(page.address)\n\(page.title)"] = pages.count
                pages.append(page)
            }
        }
        return pages
    }

    /// What was searched for before can be searched for again, and would crowd out the pages. Opening a question to ChatGPT
    /// would ask it again.
    private static func isSearch(_ url: URL) -> Bool {
        let domain = PageAddress(url.absoluteString).domain
        return url.path == "/search" && domain.hasPrefix("google.") || url.path == "/results" && domain == "youtube.com"
            || domain == "chatgpt.com" && url.query?.contains("q=") == true
    }

    // MARK: Removing

    /// When pages were removed, by their fingerprint.
    private static var removed: [String: Date] {
        get { UserDefaults.standard.dictionary(forKey: "removedWebsites") as? [String: Date] ?? [:] }
        set { UserDefaults.standard.set(newValue, forKey: "removedWebsites") }
    }

    /// Doesn't suggest the page any more, until it's visited again. The browser's own history stays as it is.
    static func remove(_ url: URL) {
        // With the ones that are listed as this one: any of them can be the likeliest the next time.
        let twins = histories.values.flatMap(\.pages).filter { $0.url == url }.flatMap(\.twins)
        removed.merge(([url] + twins).map { (fingerprint(of: $0), Date()) }) { $1 }
        histories = histories.mapValues { ($0.changed, $0.pages.filter { $0.url != url }) }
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
        /// Whether every term starts a word of the title or the address, rather than being somewhere in the domain.
        let isExact: Bool
    }

    /// The likeliest `limit` of `pages` that have every term, the ones that only have some inside their domain last.
    static func search(_ pages: [Page], for terms: [[Character]], limit: Int) -> [Match] {
        var found: [(score: Double, match: Match)] = []
        for page in pages {
            var score = page.score
            var titleHits: Set<Int> = [], addressHits: Set<Int> = []
            var isSite = true, startsAddress = false, isExact = true
            let isMatch = terms.allSatisfy { term in
                // Anywhere in the domain, but not from ".com" on, and at the start of a word after it. Where it counts most,
                // even if a capital further on ("github.com/acme/GitHub") scores a point more.
                func inDomain(_ start: Int) -> Bool { start < page.domainLength && page.topLevelDomain?.contains(start) != true }
                var unbroken = Fuzzy.substringMatch(term, in: page.addressText) { start in
                    start < page.domainLength ? inDomain(start) : page.addressText.bonus[start] > 0
                }
                if let found = unbroken, found.positions[0] > 0 {
                    unbroken = Fuzzy.substringMatch(term, in: page.addressText) { $0 == 0 }
                        ?? Fuzzy.substringMatch(term, in: page.addressText, allowedStart: inDomain) ?? found
                }
                if unbroken?.positions[0] == 0 { startsAddress = true }
                let inAddress = unbroken ?? lettersOfDomain(term, of: page)
                let inTitle = Fuzzy.substringMatch(term, in: page.titleText, allowedStart: page.titleText.startsWord)
                titleHits.formUnion(inTitle?.positions ?? [])
                addressHits.formUnion(inAddress?.positions ?? [])
                if inTitle == nil, unbroken == nil || Fuzzy.substringMatch(term, in: page.addressText, allowedStart: {
                    page.addressText.bonus[$0] > 0 && page.topLevelDomain?.contains($0) != true
                }) == nil { isExact = false }
                // As in an address bar, the start of the address counts most, then the rest of the domain.
                let start = inAddress?.positions[0] ?? page.domainLength
                score *= start == 0 ? 4 : start < page.domainLength ? 2 : 1
                if start >= page.domainLength { isSite = false }
                return inAddress != nil || inTitle != nil
            }
            guard isMatch else { continue }
            // The site itself before the pages on it, if that's all that was typed.
            if isSite, page.address.count == page.domainLength { score *= 4 }
            found.append((score, Match(page: page, titleHits: titleHits, addressHits: addressHits, startsAddress: startsAddress, isExact: isExact)))
        }
        return found.sorted {
            let fits = ($0.match.isExact || $0.match.startsAddress, $1.match.isExact || $1.match.startsAddress)
            return fits.0 == fits.1 ? $0.score > $1.score : fits.0
        }.prefix(limit).map(\.match)
    }

    /// Letters picked from the domain, from its first one on, as in "yt" for "youtube.com".
    private static func lettersOfDomain(_ term: [Character], of page: Page) -> Fuzzy.Match? {
        guard term.count > 1, let end = page.topLevelDomain?.lowerBound, end > 0, Fuzzy.normalized(term[0]) == page.addressText.normalized[0],
              let rest = Fuzzy.match(Array(term.dropFirst()), in: page.addressText.part(1 ..< end)) else { return nil }
        return Fuzzy.Match(score: rest.score, positions: [0] + rest.positions.map { $0 + 1 })
    }
}
