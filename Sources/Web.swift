import AppKit

/// What a search offers on the web, below what's open: the pages visited most, and a search on Google, on
/// YouTube or with ChatGPT. Lightswitch only makes the addresses. A page opens in the browser it was visited in, and the others in the default one.
/// Only once Google or YouTube was chosen does it ask for something itself: suggestions for what's typed there.
enum Web {
    /// The page at `query` if that's an address, and the `limit` likeliest of `pages`. `sites` are the ones whose address
    /// starts with what was typed, and `exact` the others that have it at the start of a word. The search is always
    /// the last of the rest. `visited` are the pages with the ones that are open, which aren't offered.
    static func rows(for query: String, in pages: [BrowserHistory.Page], visited all: [BrowserHistory.Page]? = nil, limit: Int)
        -> (sites: [SwitcherModel.Result], exact: [SwitcherModel.Result], others: [SwitcherModel.Result]) {
        let text = query.trimmingCharacters(in: .whitespaces)
        let icon = browserIcon
        var page = address(text)
        // A site that was only ever visited over http may not have https.
        if let https = page, https.scheme == "https", !text.lowercased().hasPrefix("https://") {
            let domain = PageAddress(https.absoluteString.lowercased()).domain
            let visited = (all ?? pages).filter { $0.address == domain || $0.address.hasPrefix(domain + "/") }
            if !visited.isEmpty, visited.allSatisfy({ ([$0.url] + $0.twins).allSatisfy { $0.scheme == "http" } }) { page = url("http://" + text) }
        }
        let typed = page.map { SwitcherModel.Result(page: $0, name: "Open \(text)", icon: icon) }
        // Without the page that was typed. Ones that only differ after the "?", like videos, are others.
        let visited = BrowserHistory.search(pages, for: Fuzzy.terms(text), limit: limit).filter { match in
            match.page.address != typed?.subtitle
                || match.page.address.contains("/") && match.page.url.query != nil && match.page.url.absoluteString != typed?.id
        }
        func rows(_ matches: [BrowserHistory.Match]) -> [SwitcherModel.Result] {
            matches.map { .init($0.page, icon: $0.page.browser?.icon ?? icon, titleHits: $0.titleHits, subtitleHits: $0.addressHits) }
        }
        // What Return does. The row has the keys for all three.
        let engine = text.hasSuffix("?") ? Engine.chatGPT : .google
        var search = SwitcherModel.Result(page: engine.page(for: text), name: engine.action,
                                          title: engine.action + (engine == .chatGPT ? " “\(text)”" : " for “\(text)”"), icon: icon)
        search.isSearch = true
        return ((typed.map { [$0] } ?? []) + rows(visited.filter(\.startsAddress)), rows(visited.filter { !$0.startsAddress && $0.isExact }),
                rows(visited.filter { !$0.startsAddress && !$0.isExact }) + [search])
    }

    /// Where to look for what was typed, each with a key that goes there with ⌘ at any time.
    enum Engine: String, CaseIterable {
        case google = "g", youTube = "y", chatGPT = "c"

        var name: String {
            switch self {
            case .google: "Google"
            case .youTube: "YouTube"
            case .chatGPT: "ChatGPT"
            }
        }

        var verb: String { self == .chatGPT ? "Ask" : "Search" }
        var action: String { "\(verb) \(name)" }

        /// The page with the results, or if there's nothing to look for, its start.
        func page(for text: String) -> URL {
            let (home, search) = switch self {
            case .google: ("https://www.google.com/", "search?q=")
            case .youTube: ("https://www.youtube.com/", "results?search_query=")
            case .chatGPT: ("https://chatgpt.com/", "?q=")
            }
            return URL(string: text.isEmpty ? home : home + search + Self.encoded(text))!
        }

        /// Everything but letters and digits: URLQueryItem leaves "+" as it is, which would search for "c  " instead of "c++".
        private static func encoded(_ text: String) -> String {
            text.addingPercentEncoding(withAllowedCharacters: .alphanumerics) ?? ""
        }

        /// What people search for on Google or YouTube that starts like `text`. Google answers for both. It doesn't document
        /// this for other apps, so it can end any day. Without an answer there just are no suggestions.
        func suggestions(for text: String) async -> [String] {
            let address = "https://suggestqueries.google.com/complete/search?client=firefox&oe=utf-8\(self == .youTube ? "&ds=yt" : "")&q="
            var request = URLRequest(url: URL(string: address + Self.encoded(text))!)
            request.setValue("Lightswitch/\(AppInfo.version)", forHTTPHeaderField: "User-Agent") // the default one also names the macOS version
            guard let (data, response) = try? await Self.session.data(for: request), (response as? HTTPURLResponse)?.statusCode == 200 else { return [] }
            return Self.suggestions(in: data)
        }

        /// The answer is a list of what was asked, a list of the suggestions, and more.
        static func suggestions(in answer: Data) -> [String] {
            let parts = (try? JSONSerialization.jsonObject(with: answer)) as? [Any] ?? []
            // For "2+2" the first one is "= 4", which is nothing to search for.
            return (parts.dropFirst().first as? [String] ?? []).filter { !$0.hasPrefix("= ") }
        }

        /// Without cookies, which would tell Google that what's typed today and tomorrow comes from the same person.
        private static let session: URLSession = {
            let configuration = URLSessionConfiguration.ephemeral
            configuration.httpCookieStorage = nil
            configuration.urlCache = nil
            configuration.timeoutIntervalForResource = 5
            return URLSession(configuration: configuration)
        }()
    }

    /// Browsers leave characters like "[" and "|" in addresses. `URL(string:)` encodes those, and then every "%" in the same
    /// part once more.
    static func url(_ text: String) -> URL? {
        text.contains("%") && text.allSatisfy(\.isASCII) ? URL(dataRepresentation: Data(text.utf8), relativeTo: nil) : URL(string: text)
    }

    /// The page at `text`, if that's an address rather than something to search for: "youtube.com" or "localhost:3000".
    static func address(_ text: String) -> URL? {
        guard !text.contains(where: \.isWhitespace) else { return nil }
        let hasScheme = ["http://", "https://"].contains { text.lowercased().hasPrefix($0) }
        guard var parts = url(hasScheme ? text : "https://" + text).flatMap({ URLComponents(url: $0, resolvingAgainstBaseURL: false) }),
              let host = parts.host, !host.isEmpty, parts.user == nil else { return nil }
        if hasScheme { return parts.url }
        let labels = host.lowercased().split(separator: ".").map(String.init)
        if labels == ["localhost"] || labels.count == 4 && labels.allSatisfy({ UInt8($0) != nil }) {
            parts.scheme = "http"
            return parts.url
        }
        guard labels.count > 1, let ending = labels.last, newEndings.contains(ending) || isLink(host) else { return nil }
        return parts.url
    }

    /// shortcut: the endings macOS doesn't know that are typed most, add to them when one is missed. Not ones that are
    /// also files', like "md" and "py".
    private static let newEndings: Set = ["app", "dev", "gg", "sh", "page", "blog", "shop", "cloud", "design", "wiki", "news", "new", "studio", "chat"]
    private static let linkDetector = try? NSDataDetector(types: NSTextCheckingResult.CheckingType.link.rawValue)

    /// Whether macOS takes `host` for a link, which it does by its ending: "youtube.com", but not "node.js".
    private static func isLink(_ host: String) -> Bool {
        let all = NSRange(host.startIndex..., in: host)
        return linkDetector?.firstMatch(in: host, range: all)?.range == all
    }

    /// The default browser's icon.
    private static var browserIcon: NSImage? {
        NSWorkspace.shared.urlForApplication(toOpen: URL(string: "https://example.com")!)
            .map { NSWorkspace.shared.icon(forFile: $0.path) }
    }
}
