import AppKit

/// What a search offers on the web, below what's open: the pages visited most, and a Google search. Lightswitch only makes
/// the addresses. A page opens in the browser it was visited in, and the others in the default one.
enum Web {
    /// The page at `query` if that's an address, and the `limit` likeliest of `pages`. `sites` are the ones whose address
    /// starts with what was typed. The search is always the last of the others.
    static func rows(for query: String, in pages: [BrowserHistory.Page], limit: Int) -> (sites: [SwitcherModel.Result], others: [SwitcherModel.Result]) {
        let text = query.trimmingCharacters(in: .whitespaces)
        let icon = browserIcon
        let typed = address(text).map { SwitcherModel.Result(page: $0, name: "Open \(text)", icon: icon) }
        let terms = text.split(whereSeparator: \.isWhitespace).map { Array($0) }
        let visited = BrowserHistory.search(pages, for: terms, limit: limit).filter { $0.page.address != typed?.subtitle }
        func rows(_ matches: [BrowserHistory.Match]) -> [SwitcherModel.Result] {
            matches.map { .init($0.page, icon: $0.page.browser?.icon ?? icon, titleHits: $0.titleHits, subtitleHits: $0.addressHits) }
        }
        // Everything but letters and digits: URLQueryItem leaves "+" as it is, which would search for "c  " instead of "c++".
        let encoded = text.addingPercentEncoding(withAllowedCharacters: .alphanumerics) ?? ""
        let search = SwitcherModel.Result(page: URL(string: "https://www.google.com/search?q=" + encoded)!,
                                          name: "Search Google", searchingFor: text, icon: icon)
        return ((typed.map { [$0] } ?? []) + rows(visited.filter(\.startsAddress)), rows(visited.filter { !$0.startsAddress }) + [search])
    }

    /// The page at `text`, if that's an address rather than something to search for: "youtube.com" or "localhost:3000".
    static func address(_ text: String) -> URL? {
        guard !text.contains(where: \.isWhitespace) else { return nil }
        let hasScheme = ["http://", "https://"].contains { text.lowercased().hasPrefix($0) }
        guard var parts = URLComponents(string: hasScheme ? text : "https://" + text),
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
