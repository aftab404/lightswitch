import AppKit
import SQLite3

// Checks what a search offers on the web, with a made-up browser history, windows and tabs. Nothing is shown or opened.
// From the repository's folder:
//   swiftc -swift-version 5 -D DEMO -o /tmp/check $(ls Sources/*.swift | grep -v main.swift) tests/main.swift && /tmp/check

var failed = 0
func check<T: Equatable>(_ what: String, _ got: T, _ want: T) {
    if got != want { failed += 1 }
    print(got == want ? "ok   \(what)" : "FAIL \(what): \(got), not \(want)")
}

// MARK: Addresses

for (text, page) in [
    ("youtube.com", "https://youtube.com"), ("YouTube.com/a?b=c#d", "https://YouTube.com/a?b=c#d"), ("www.example.org", "https://www.example.org"),
    ("web.dev", "https://web.dev"), ("localhost:3000/a", "http://localhost:3000/a"), ("192.168.1.1:8080", "http://192.168.1.1:8080"),
    ("http://example.com", "http://example.com"), ("https://intranet/a", "https://intranet/a"),
    ("node.js", nil), ("README.md", nil), ("3.14", nil), ("v1.3.1", nil), ("weather", nil), ("youtube.com reviews", nil), ("pat@example.com", nil),
    ("file:///etc/hosts", nil), ("javascript:alert(1)", nil), ("mailto:pat@example.com", nil), ("https://", nil), (".", nil), ("..com", nil), ("", nil),
] as [(String, String?)] {
    check("address “\(text)”", Web.address(text)?.absoluteString, page)
}

// MARK: History

/// A history file like Chrome's. `days` is how long ago the last visit was.
func history(_ pages: [(url: String, title: String, visits: Int, typed: Int, days: Double, hidden: Int)]) -> URL {
    let file = FileManager.default.temporaryDirectory.appendingPathComponent("History \(UUID())?#%") // not only plain letters
    var database: OpaquePointer?
    sqlite3_open(file.path, &database)
    sqlite3_exec(database, "CREATE TABLE urls (id INTEGER PRIMARY KEY, url LONGVARCHAR, title LONGVARCHAR, visit_count INTEGER, typed_count INTEGER, last_visit_time INTEGER, hidden INTEGER)", nil, nil, nil)
    for page in pages {
        let time = Int64((Date().timeIntervalSince1970 - page.days * 86400 + 11_644_473_600) * 1_000_000)
        sqlite3_exec(database, "INSERT INTO urls (url, title, visit_count, typed_count, last_visit_time, hidden) VALUES ('\(page.url)', '\(page.title)', \(page.visits), \(page.typed), \(time), \(page.hidden))", nil, nil, nil)
    }
    sqlite3_close(database)
    return file
}
let file = history([
    ("https://www.youtube.com/", "YouTube", 50, 10, 1, 0), ("https://www.youtube.com/watch?v=1", "lofi beats - YouTube", 9, 0, 1, 0), ("https://www.youtube.com/watch?v=2", "jazz - YouTube", 9, 0, 2, 0),
    ("https://linear.app/acme/inbox", "Inbox – Linear", 300, 0, 1, 0), ("https://linear.app/", "Linear", 20, 3, 2, 0), ("https://linear.app/acme/issue/WEB-1", "WEB-1 Fix the cart", 5, 0, 1, 0),
    ("https://www.linkedin.com/feed/", "Feed | LinkedIn", 40, 5, 200, 0),
    ("https://mail.google.com/mail/u/0/#inbox", "Inbox (3) - Gmail", 80, 0, 1, 0), ("https://mail.google.com/mail/u/0/#inbox/a", "Inbox (3) - Gmail", 5, 0, 1, 0),
    ("https://www.google.com/search?q=lofi", "lofi - Google Search", 9, 0, 1, 0),
    ("http://localhost:3000/cart", "webshop", 30, 2, 1, 0), ("https://example.com/just-now", "Just now", 1, 0, 1, 0),
    ("https://example.com/once", "Once, long ago", 1, 0, 60, 0), ("https://example.com/redirect", "Redirect", 90, 0, 1, 1), ("chrome://settings/", "Settings", 90, 9, 1, 0),
    ("https://docs.example.com/%C3%BCbersicht", "Übersicht", 10, 0, 5, 0), ("https://example.com/untitled", "", 10, 0, 5, 0),
])
let pages = BrowserHistory.read(file) ?? []
check("read, without the Google search, the one visited once, the hidden one and Chrome's own, and Gmail once", pages.count, 12)
check("the likeliest first", pages.first?.address, "linear.app/acme/inbox")
check("no title: the address", pages.first { $0.address == "example.com/untitled" }?.title, "example.com/untitled")
check("not a history file", BrowserHistory.read(URL(fileURLWithPath: "/etc/hosts")) == nil, true)
check("no file", BrowserHistory.read(URL(fileURLWithPath: "/nowhere/History")) == nil, true)
try? FileManager.default.removeItem(at: file)

func found(_ query: String) -> [String] { BrowserHistory.search(pages, for: query.split(separator: " ").map(Array.init), limit: 5).map(\.page.address) }
check("part of a name: the site before its pages", found("lin"), ["linear.app", "linear.app/acme/inbox", "linear.app/acme/issue/WEB-1", "linkedin.com/feed/"])
check("letters of a name", found("yt").first, "youtube.com")
check("in the title", found("gmail"), ["mail.google.com/mail/u/0/"])
check("a page of a site", found("lofi youtube"), ["youtube.com/watch"])
check("any order", found("youtube lofi"), ["youtube.com/watch"])
check("in the address", found("web-1"), ["linear.app/acme/issue/WEB-1"])
check("accents", found("ubersicht").count, 1)
check("a port", found("localhost:3000"), ["localhost:3000/cart"])
check("not by “.com”", found("com"), [])
check("nor by letters here and there", found("lnbx"), [])
check("every term has to be there", found("linear jazz"), [])

let inbox = BrowserHistory.fingerprint(of: URL(string: "https://mail.example.com/u/0/#inbox")!)
check("removed is removed, whatever is open on the page", BrowserHistory.fingerprint(of: URL(string: "https://mail.example.com/u/0/#inbox/a")!), inbox)
check("but only that page", BrowserHistory.fingerprint(of: URL(string: "https://mail.example.com/u/1/#inbox")!) == inbox, false)
check("and its address isn't saved", inbox.contains("mail"), false)
let youtube = pages.first { $0.address == "youtube.com" }! // last visited yesterday
func isRemoved(daysAgo: Double) -> Bool { BrowserHistory.isRemoved(youtube, in: [BrowserHistory.fingerprint(of: youtube.url): Date(timeIntervalSinceNow: -daysAgo * 86400)]) }
check("it's back once it was visited again", [isRemoved(daysAgo: 0), isRemoved(daysAgo: 0.9), isRemoved(daysAgo: 1.1)], [true, true, false])
check("and never gone if it wasn't removed", BrowserHistory.isRemoved(youtube, in: [inbox: Date()]), false)

// Two browsers' histories.
let site = URL(string: "https://linear.app/")!
func page(_ url: URL, _ title: String, _ score: Double) -> BrowserHistory.Page { .init(url: url, title: title, score: score) }
check("a page in both is listed once, as where it's visited most", BrowserHistory.merged([[page(site, "rarely", 2), page(youtube.url, "YouTube", 1)], [page(site, "often", 9)]]).map(\.title), ["often", "YouTube"])
check("one history stays as it is", BrowserHistory.merged([pages]).count, pages.count)

// MARK: Attached browsers

// Updating from 1.3 keeps what was on. Nothing is read from or saved in the preferences here.
let chrome = "com.google.Chrome", safari = "com.apple.Safari"
func carried(tabs: Bool, websites: Bool, default id: String) -> [String: [String]] { Browser.carriedOver(installed: [chrome, safari], default: id, tabs: tabs, websites: websites) }
check("tabs stay on in every browser", carried(tabs: true, websites: false, default: chrome), [chrome: ["tabs"], safari: ["tabs"]])
check("websites only in the default one", carried(tabs: true, websites: true, default: chrome), [chrome: ["tabs", "websites"], safari: ["tabs"]])
check("which can be one without", carried(tabs: true, websites: true, default: safari), [chrome: ["tabs"], safari: ["tabs"]])
check("tabs turned off stay off", carried(tabs: false, websites: true, default: chrome), [chrome: ["websites"]])
check("with nothing on, nothing is attached", carried(tabs: false, websites: false, default: chrome), [:])

// MARK: The list

MainActor.assumeIsolated {
    _ = NSApplication.shared
    let model = SwitcherModel()
    let window = WindowItem(id: "w0", pid: 100, appName: "Notes", title: "Q4 roadmap", element: AXUIElementCreateApplication(getpid()), isMinimized: false, isAppHidden: false)
    var opened: [String] = []
    model.onOpenPage = { page, _ in opened.append(page.absoluteString) }
    @MainActor func titles() -> [String] { model.results.map(\.title) }
    let google = "https://www.google.com/search?q="
    let enter = #selector(NSResponder.insertNewline(_:))

    // Return mustn't open or search for something that's open but not listed yet.
    model.prepareForShow(currentApp: nil); model.pages = pages
    model.query = "lin"; check("nothing of the web before the windows are there", titles(), [])
    model.unreadBrowsers = [900]; model.items = [window]; check("nor before the tabs are", titles(), [])
    model.unreadBrowsers = []; check("then pages and a search", titles(), ["Linear", "Inbox – Linear", "WEB-1 Fix the cart", "Feed | LinkedIn", "Search Google for “lin”"])
    check("under a title of their own", model.sectionTitles, [0: "Web"])

    model.apps = [InstalledApp(url: URL(fileURLWithPath: "/Applications/Linear.app"), path: "/Applications/Linear.app", name: "Linear", searchText: Array("Linear"))]
    model.items = [window, WindowItem(id: "w1", pid: 900, appName: "Google Chrome", title: "Linear", element: window.element, isMinimized: false, isAppHidden: false)]
    model.setTabs(BrowserTab.samples(pid: 900, browserName: "Google Chrome", icon: nil, windowOrder: 0, tabs: [("Linear", "https://linear.app/")], active: 1), of: 900)
    check("what's open first, then apps, then the web without what's open", model.results.map { "\($0.title) \($0.badge ?? "")" },
          ["Linear ", "Linear Open", "Inbox – Linear ", "WEB-1 Fix the cart ", "Feed | LinkedIn ", "Search Google for “lin” "])
    check("in sections", model.sectionTitles, [1: "Applications", 2: "Web"])

    model.move(1); model.move(1); model.items = model.items
    check("windows arriving again leave the selection", model.results[model.selection].title, "Inbox – Linear")
    _ = model.handle(enter); check("Return opens it", opened.last, "https://linear.app/acme/inbox")
    model.query = "web.dev"; _ = model.handle(enter); check("an address opens", [model.results[0].title, opened.last], ["Open web.dev", "https://web.dev"])
    model.query = "youtube.com"; check("and is listed once", titles(), ["Open youtube.com", "lofi beats - YouTube", "jazz - YouTube", "Search Google for “youtube.com”"])
    model.query = "c++ & ü#1"; _ = model.handle(enter); check("anything else is searched for", opened.last, google + "c%2B%2B%20%26%20%C3%BC%231")
    check("VoiceOver doesn't repeat what's typed", model.results.last?.spokenLabel, "Search Google")
    model.query = " "; check("a space changes nothing", titles(), ["Q4 roadmap", "Linear"])
    model.query = ""; check("nor is the web there before something's typed", titles(), ["Q4 roadmap", "Linear"])
    // Sites that start with what was typed come before windows, tabs and apps that only have its letters somewhere.
    func app(_ name: String) -> InstalledApp { InstalledApp(url: URL(fileURLWithPath: "/Applications/\(name).app"), path: "/Applications/\(name).app", name: name, searchText: Array(name)) }
    model.apps = [app("Line"), app("Slideshow Editor")]
    model.items = [window, WindowItem(id: "w1", pid: 900, appName: "Google Chrome", title: "Weather Berlin", element: window.element, isMinimized: false, isAppHidden: false)]
    model.setTabs(BrowserTab.samples(pid: 900, browserName: "Google Chrome", icon: nil, windowOrder: 0, tabs: [("Weather Berlin", "https://weather.example.com/"), ("Release list 9", "https://example.com/r"), ("Reading: linear algebra", "https://example.com/m")], active: 1), of: 900)
    model.query = "lin"
    check("clear matches, then apps, then sites, then the rest, with the search last", titles(),
          ["Reading: linear algebra", "Line", "Linear", "Inbox – Linear", "WEB-1 Fix the cart", "Feed | LinkedIn", "Weather Berlin", "Search Google for “lin”"])
    check("in sections", model.sectionTitles, [1: "Applications", 2: "Web", 6: "Other Matches"])
    model.query = "berl"; check("without such a site, as before", titles(), ["Weather Berlin", "Search Google for “berl”"])
    model.query = "linear algebra"; check("every term has to be clear", titles().first, "Reading: linear algebra")
    var removed: [String] = []; model.onRemovePage = { removed.append($0.absoluteString) }
    model.query = "lin"; model.selection = 3; model.closeSelected()
    check("⌘W removes a page and selects the next", [removed, [model.results[model.selection].title]], [["https://linear.app/acme/inbox"], ["WEB-1 Fix the cart"]])
    model.query = "linear"; check("it's gone from other searches too", titles().contains("Inbox – Linear"), false)
    model.pages = []; model.query = "yt lofi"; check("without history, only the search", titles(), ["Search Google for “yt lofi”"])
}
print(failed == 0 ? "All passed" : "\(failed) failed")
exit(failed == 0 ? 0 : 1)
