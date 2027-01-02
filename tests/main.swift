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
// Browsers leave "[" and "|" in addresses, and encoding those mustn't encode the rest again.
check("an address with “%” and “|”", Web.address("https://example.com/a%20b|c")?.absoluteString, "https://example.com/a%20b%7Cc")
check("other letters in a domain", Web.address("münchen.de/a%20b")?.absoluteString, "https://xn--mnchen-3ya.de/a%20b")
check("a path that isn't UTF-8 is still shown", PageAddress("https://example.com/caf%E9").text, "example.com/caf%E9")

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
    ("https://www.google.com/search?q=lofi", "lofi - Google Search", 9, 0, 1, 0), ("https://chatgpt.com/?q=lofi%3F", "ChatGPT", 9, 9, 1, 0), ("https://www.youtube.com/results?search_query=lofi", "lofi - YouTube", 9, 0, 1, 0),
    ("http://localhost:3000/cart", "webshop", 30, 2, 1, 0), ("https://example.com/just-now", "Just now", 1, 0, 1, 0),
    ("https://example.com/once", "Once, long ago", 1, 0, 60, 0), ("https://example.com/redirect", "Redirect", 90, 0, 1, 1), ("chrome://settings/", "Settings", 90, 9, 1, 0),
    ("https://docs.example.com/%C3%BCbersicht", "Übersicht", 10, 0, 5, 0), ("https://example.com/untitled", "", 10, 0, 5, 0),
    ("https://example.com/start?next=https%3A%2F%2Fexample.org&f[]=1", "Start", 9, 0, 9, 0),
])
let pages = BrowserHistory.read(file) ?? []
check("read, without the Google search, the one visited once, the hidden one and Chrome's own, and Gmail once", pages.count, 13)
check("with Gmail's other address", pages.first { $0.title.contains("Gmail") }?.twins.count, 1)
check("an address isn't encoded twice", pages.first { $0.title == "Start" }?.url.absoluteString, "https://example.com/start?next=https%3A%2F%2Fexample.org&f%5B%5D=1")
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

func ranked(_ query: String, _ pages: [(url: String, score: Double)], title: String = "") -> [String] {
    BrowserHistory.search(pages.map { page(URL(string: $0.url)!, title, $0.score) }, for: [Array(query)], limit: 5).map(\.page.address)
}
check("the start of the address counts, whatever comes after it", ranked("github", [("https://github.com/acme/GitHub", 9), ("https://github.com/acme/web", 3)]).first, "github.com/acme/GitHub")
check("letters of a name from its first one on", ["dk", "kr"].map { ranked($0, [("https://docs.docker.com/", 1)]).count }, [1, 0])
check("in a title without spaces", ["微信", "公众", "平台"].map { ranked($0, [(site.absoluteString, 1)], title: "微信公众平台").count }, [1, 1, 1])
check("after a quote or “#”, but not inside a word", ["hamlet", "general", "amlet"].map { ranked($0, [(site.absoluteString, 1)], title: "“Hamlet” in #general").count }, [1, 1, 0])

func opens(_ text: String, _ visited: String...) -> String? {
    guard case .page(let url, _, _)? = Web.rows(for: text, in: visited.map { page(URL(string: $0)!, "Site", 1) }, limit: 5).sites.first?.target else { return nil }
    return url.absoluteString
}
check("a site that was only visited over http opens that way", opens("wiki.example.com", "http://wiki.example.com/a"), "http://wiki.example.com")
check("not one that was visited over https too", opens("wiki.example.com", "http://wiki.example.com/", "https://wiki.example.com/b"), "https://wiki.example.com")
check("or that was typed with it", opens("https://wiki.example.com", "http://wiki.example.com/"), "https://wiki.example.com")
check("and with capitals", opens("Wiki.Example.com", "http://wiki.example.com/a"), "http://Wiki.Example.com")
check("in “www.” too", opens("WWW.Wiki.Example.com", "http://www.wiki.example.com/a"), "http://WWW.Wiki.Example.com")
let shop = history([("http://shop.example.com/", "Shop", 10, 9, 1, 0), ("https://shop.example.com/", "Shop", 12, 0, 1, 0)])
check("one visited both ways opens over https, even if it's listed by its http address", Web.rows(for: "shop.example.com", in: BrowserHistory.read(shop) ?? [], limit: 5).sites.first?.id, "https://shop.example.com")
try? FileManager.default.removeItem(at: shop)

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
    model.move(-1); _ = model.handle(enter); check("↑ and Return search", opened.last, google + "c%2B%2B%20%26%20%C3%BC%231")
    model.query = "why is the sky blue?"; check("a question is for ChatGPT first", titles(), ["Ask ChatGPT “why is the sky blue?”"])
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

// MARK: Whatever is pressed, and whenever it arrives

MainActor.assumeIsolated {
    let element = AXUIElementCreateApplication(getpid()), enter = #selector(NSResponder.insertNewline(_:))
    func window(_ title: String, pid: pid_t = 900, app: String = "Google Chrome") -> WindowItem {
        WindowItem(id: "w\(pid)", pid: pid, appName: app, title: title, element: element, isMinimized: false, isAppHidden: false, windowID: CGWindowID(pid))
    }
    func tabs(_ tabs: [(title: String, url: String)], active: Int = 1, ids: [String] = []) -> [BrowserTab] {
        BrowserTab.samples(pid: 900, browserName: "Google Chrome", icon: nil, windowOrder: 0, tabs: tabs, active: active, ids: ids)
    }
    func app(_ name: String) -> InstalledApp { InstalledApp(url: URL(fileURLWithPath: "/Applications/\(name).app"), path: "/Applications/\(name).app", name: name, searchText: Array(name)) }
    func visited(_ url: String, _ title: String) -> BrowserHistory.Page { page(URL(string: url)!, title, 5) }
    @MainActor func opened(_ items: [WindowItem], _ browserTabs: [BrowserTab] = [], apps: [InstalledApp] = [], pages: [BrowserHistory.Page] = [], query: String = "") -> SwitcherModel {
        let model = SwitcherModel()
        model.prepareForShow(currentApp: nil); model.apps = apps; model.pages = pages; model.items = items
        if !browserTabs.isEmpty { model.setTabs(browserTabs, of: 900) }
        model.query = query
        return model
    }
    @MainActor func titles(_ model: SwitcherModel) -> [String] { model.results.map(\.title) }
    @MainActor func selected(_ model: SwitcherModel) -> String { model.results[model.selection].title }
    let notes = window("Plan", pid: 100, app: "Notes"), linear = visited("https://linear.app/", "Linear")

    // What comes first
    var model = opened([window("Team offsite", app: "Calendar")], apps: [app("Calculator")], query: "calc")
    check("an app that has what was typed, before a window found by a typo", titles(model), ["Calculator", "Team offsite", "Search Google for “calc”"])
    check("which is under Other Matches", model.sectionTitles, [0: "Applications", 1: "Other Matches"])
    model.query = "calndar"; check("without one, the typo finds it as before", titles(model).first, "Team offsite")
    // Its letters are in "Calendar Calendar" and "Google Calendar Google Chrome" without a typo.
    check("or by its letters, picked from the title and the app's name", titles(opened([window("Calendar", app: "Calendar")], apps: [app("Calculator")], query: "calc")), ["Calculator", "Calendar", "Search Google for “calc”"])
    check("in a tab too", titles(opened([window("Google Calendar - Week")], tabs([("Google Calendar - Week", "https://calendar.google.com/")]), apps: [app("Calculator")], query: "calc")).first, "Calculator")
    let music = window("Spotify Premium", pid: 100, app: "Spotify"), mpi = visited("https://www.example.org/institutes", "MPI for Physics")
    model = opened([music], pages: [mpi, visited("https://compiler.example.com/", "Explorer")], query: "mpi")
    check("a page that has what was typed comes before letters scattered through a window's title", titles(model), ["MPI for Physics", "Spotify Premium", "Explorer", "Search Google for “mpi”"])
    check("under Web", model.sectionTitles, [0: "Web", 1: "Other Matches"])
    check("without such a page, the window is first as before", titles(opened([music], query: "mpi")), ["Spotify Premium", "Search Google for “mpi”"])
    check("and before one found by a typo", titles(opened([window("Team offsite", app: "Calendar")], pages: [visited("https://www.example.org/c", "Calculator")], query: "calc")), ["Calculator", "Team offsite", "Search Google for “calc”"])
    model = opened([window("Meeting notes for the product launch in April", app: "Notes")], pages: [mpi], query: "mpi")
    check("or letters from words far apart, which aren't initials", titles(model).first, "MPI for Physics")
    model = opened([window("Shrimpie recipe", pid: 101, app: "Notes"), music], pages: [visited("https://mpi-forum.example.org/", "Forum"), mpi, visited("https://compiler.example.com/", "Explorer")], query: "mpi")
    check("below a site and an open window that have it, too", titles(model), ["Forum", "Shrimpie recipe", "MPI for Physics", "Spotify Premium", "Explorer", "Search Google for “mpi”"])
    let explorers = (1...5).map { page(URL(string: "https://compiler.example.com/\($0)")!, "Explorer \($0)", 50) }
    check("and it's listed even if five others that have the letters are visited more", titles(opened([music], pages: explorers + [mpi], query: "mpi")).first, "MPI for Physics")
    check("also if only its address has the word, after its domain has the letters", titles(opened([music], pages: [visited("https://compiler.example.com/docs/mpi", "Docs")], query: "mpi")).first, "Docs")
    for typed in ["com", "mete"] {
        let cooking = tabs([("Cooking", "https://cooking.example.com/acme/team")])
        check("“\(typed)” in a tab's “.com” or across its address isn't what was typed", titles(opened([window("Cooking")], cooking, apps: [app("Compressor"), app("Meter")], query: typed)).first, typed == "com" ? "Compressor" : "Meter")
    }
    check("nor with a site that starts that way", titles(opened([window("Cooking")], tabs([("Cooking", "https://cooking.example.com/")]), pages: [visited("https://comet.dev/", "Comet")], query: "com")).first, "Comet")
    // What's open stays first if it fits well too.
    for (typed, title, name) in [("pr", "Pull requests", "Chrome"), ("vsc", "README.md", "Visual Studio Code"), ("vscode", "README.md", "Visual Studio Code"), ("shop", "webshop", "Cursor"), ("cr", "webshop", "Cursor"), ("gpr", "GitHub Pull Requests", "Arc")] {
        check("“\(typed)” finds the window before a page", titles(opened([window(title, app: name)], pages: [visited("https://www.example.org/a", "\(typed)x tips")], query: typed)).first, title)
    }
    for (typed, title, name, other) in [("pr", "Pull requests", "Chrome", "Preview"), ("shop", "webshop", "Cursor", "Shopify"), ("cr", "webshop", "Cursor", "Creator")] {
        check("“\(typed)” finds the window before \(other)", titles(opened([window(title, app: name)], apps: [app(other)], query: typed)).first, title)
    }
    for title in ["“Linear” plan", "#linear"] {
        check("a word after a quote or “#” is one, before a website", titles(opened([window(title)], pages: [linear], query: "linear")).first, title)
    }
    let pulls = tabs([("Pull requests", "https://github.com/acme/webshop/pulls")])
    for typed in ["github.com/acme/webshop/pulls", "github.com/acme", "https://github.com/acme/webshop/pulls"] {
        check("“\(typed)” goes to the tab that has it open", titles(opened([window("Pull requests")], pulls, query: typed)).first, "Pull requests")
    }
    for (typed, url) in [("https://a.example.com/list?f[]=1", "https://a.example.com/list?f[]=1"), ("a.example.com/list?f[]=1", "https://a.example.com/list?f[]=1"), ("https://github.com", "https://github.com/")] {
        check("so does “\(typed)”", titles(opened([window("Tab")], tabs([("Tab", url)]), query: typed)).first, "Tab")
    }
    check("but not to one that only has a slash more after the “?”", titles(opened([window("Tab")], tabs([("Tab", "https://example.com/?to=https://shop.example.com/")]), query: "https://example.com/?to=https://shop.example.com")).first,
          "Open https://example.com/?to=https://shop.example.com")
    check("a typo comes last, under Other Matches too", titles(opened([window("Mops to buy", pid: 100, app: "Notes")], apps: [app("Email Apps")], pages: [visited("https://maps.example.com/", "Maps")], query: "maps")),
          ["Maps", "Email Apps", "Mops to buy", "Search Google for “maps”"])
    check("a site only visited over http opens that way while it's open too", opened([notes, window("Status")], tabs([("Status", "http://router.example.com/status")]), pages: [visited("http://router.example.com/status", "Status")], query: "router.example.com/login").results[0].id,
          "http://router.example.com/login")
    let heights = tabs([("CSS tips", "https://blog.example.com/line-heights")])
    check("but a word of its path doesn't come before a website", titles(opened([window("CSS tips")], heights, pages: [linear], query: "lin")).first, "Linear")
    for (title, url, page) in [("Plan", "https://docs.example.com/d/1?tab=a#h1", "https://docs.example.com/d/1?tab=a"), ("Inbox (3) - Gmail", "https://mail.google.com/mail/u/0/#inbox/b", "https://mail.google.com/mail/u/0/#inbox")] {
        check("a page that's open at another place in it isn't listed", titles(opened([window(title)], tabs([(title, url)]), pages: [visited(page, title)], query: title)), [title, "Search Google for “\(title)”"])
    }
    model = opened([notes], pages: pages, query: "youtube.com/watch")
    check("pages that differ after the “?” are listed below the address", titles(model), ["Open youtube.com/watch", "lofi beats - YouTube", "jazz - YouTube", "Search Google for “youtube.com/watch”"])
    check("an invisible space that was pasted along changes nothing", titles(opened([notes], query: "\u{200B}plan")).first, "Plan")
    check("VoiceOver tells a page from an app", opened([notes], pages: [linear], query: "linear").results[0].spokenLabel, "Open Linear, linear.app")
    model = opened([window("Tab1e")], tabs((1...200).map { ("Tab\($0)e", "https://example.com/\($0)") }))
    let start = Date(); model.query = String(repeating: "e ", count: 5000)
    check("a term that's pasted 5,000 times is matched once", -start.timeIntervalSinceNow < 0.5, true)

    // Return and ⌘W before everything is there
    var went: [String] = []
    model = SwitcherModel(); model.onConfirm = { went.append($0.title) }; model.onOpen = { went.append($0.name) }; model.onOpenPage = { page, _ in went.append(page.absoluteString) }
    model.prepareForShow(currentApp: nil); _ = model.handle(enter); model.items = [notes]
    model.prepareForShow(currentApp: nil); model.apps = [app("Notion")]; model.query = "not"; _ = model.handle(enter); model.items = [notes]
    check("Return waits for the windows", went, ["Plan", "Plan"])
    model.prepareForShow(currentApp: nil); model.unreadBrowsers = [900]; model.query = "web.dev"; model.items = [notes]; _ = model.handle(enter); model.unreadBrowsers = []
    check("and if nothing's listed, for the tabs", went.last, "https://web.dev")
    model.onSwitchToTab = { tab, _ in went.append(tab.title) }
    for (before, pressesEarly) in [("Delta", true), (nil, true), ("Delta", false)] {
        var chrome = window("Alpha - Google Chrome"), plan = notes
        chrome.isCurrent = true; chrome.visitedTabs = ["Alpha", before].compactMap { $0.map { VisitedTab(title: $0) } }; plan.isPrevious = true
        model.prepareForShow(currentApp: nil); model.unreadBrowsers = [900]
        if pressesEarly { _ = model.handle(enter) }
        model.items = [chrome, plan]
        if !pressesEarly { _ = model.handle(enter) }
        model.setTabs(tabs([("Alpha", "https://a.example.com/"), ("Delta", "https://d.example.com/")]), of: 900); model.unreadBrowsers = []
    }
    check("and for the tab you were on before in this window, but not once there's a row to see", went.suffix(3), ["Delta", "Plan", "Plan"])
    for presses in 1...5 {
        model.prepareForShow(currentApp: nil); for _ in 1...presses { model.move(-1) }
        model.items = [notes, window("Inbox", pid: 101, app: "Mail")]
        check("↑ \(presses)× before two windows are there", model.selection, presses % 2)
    }
    model.prepareForShow(currentApp: nil); model.appPath = { _ in "/Applications/Notes.app" }; model.pins = [Pin(app: "/Applications/Notes.app", appName: "Notes")]
    model.apps = [app("Maps")]; model.items = [notes]; model.windowClosed(notes)
    check("with every window closed, what's pinned stays", titles(model), ["Notes"])
    model.query = "maps"; check("there's still a search", titles(model), ["Maps", "Search Google for “maps”"])
    model.move(1); check("↓ works", model.selection, 1); model.move(-1); _ = model.handle(enter); check("and so does Return", went.last, "Maps")
    var closed: [String] = []
    model = SwitcherModel(); model.onCloseWindow = { closed.append($0.title) }
    model.prepareForShow(currentApp: nil); model.unreadBrowsers = [900]; model.items = [window("Chat - Google Chrome"), notes]
    model.selection = 0; model.closeSelected(); check("⌘W leaves a browser's window alone until its tabs are there", closed, [])
    model.unreadBrowsers = []; model.closeSelected(); check("and closes it if they can't be read", closed, ["Chat - Google Chrome"])
    let old = model.items; model.windowClosed(old[0]); model.items = old
    check("a list from before a window closed doesn't bring it back", titles(model), ["Plan"])
    check("a page that just changed its title is listed once", titles(opened([notes, window("(1) Chat - Google Chrome")], tabs([("Chat", "https://chat.example.com/")]))), ["Plan", "Chat"])
    check("but another window of the browser keeps its row", titles(opened([notes, window("Settings")], tabs([("Chat", "https://chat.example.com/")]))), ["Plan", "Settings", "Chat"])

    for (front, title) in [(0, "Shop"), (1, "New Tab")] { // the second window had the other title when its tabs were read
        let new = window("New Tab - Google Chrome"), other = WindowItem(id: "w2", pid: 900, appName: "Google Chrome", title: "\(title) - Google Chrome", element: element, isMinimized: false, isAppHidden: false, windowID: 2)
        let first = BrowserTab.samples(pid: 900, browserName: "Google Chrome", icon: nil, windowOrder: 1 - front, tabs: [("New Tab", "chrome://newtab/")], active: 1, ids: ["a"])
        let second = BrowserTab.samples(pid: 900, browserName: "Google Chrome", icon: nil, windowOrder: front, tabs: [(title == "Shop" ? "New Tab" : "Shop", "https://shop.example.com/")], active: 1, ids: ["b"])
        model = opened([other, new], first + second)
        check("a tab gets no window that could be another one's", [first, second].filter { model.window(of: $0[0]) == nil }.count, 1)
    }

    // ⌘W several times
    let sites = [(title: "Linear", url: "https://linear.app/"), (title: "Weather Berlin", url: "https://weather.example.com/")]
    model = opened([window("Linear")], tabs(sites), pages: [linear], query: "lin")
    model.tabClosed(tabs(sites)[0], leaving: tabs([sites[1]]), windows: [window("Weather Berlin")])
    check("closing a tab selects the next, not its page, which is listed now", [titles(model).first, selected(model)], ["Linear", "Weather Berlin"])
    for ids in [["1", "2", "3", "4", "5"], []] { // Safari's have none
        let all = ["A", "B", "C", "D", "E"].map { (title: $0, url: "https://example.com/\($0)") }
        func without(_ gone: Set<String>, active: Int = 1) -> [BrowserTab] {
            let left = all.indices.filter { !gone.contains(all[$0].title) }
            return tabs(left.map { all[$0] }, active: active, ids: ids.isEmpty ? [] : left.map { ids[$0] })
        }
        model = opened([window("A")], without([])); model.selection = 3
        model.tabClosed(without([])[1], leaving: without(["B"]), windows: [window("A")])
        model.tabClosed(without([])[2], leaving: without(["B", "C"]), windows: [window("A")])
        check("closing two tabs above leaves the selection", selected(model), "D")
        model = opened([window("A")], without([])); model.selection = 3
        model.tabClosed(without([])[3], leaving: without([], active: 4), windows: [window("D")])
        check("a tab that asks first stays selected", selected(model), "D")
    }
    // Tabs that look alike, without IDs.
    for (pages, place, want) in [(["Mail", "Order", "Docs", "Order"], 1, ["Order", "Docs"]), (["Mail", "New", "New", "New", "Docs"], 1, ["New", "New", "New", "Docs"]), (["Start", "Bank", "Start", "Start", "News"], 2, ["Start", "Start", "News"])] {
        func read() -> [BrowserTab] { tabs(left.map { ($0, "https://example.com/\($0)") }) }
        var left = pages, gone: [String] = [], places: [Int] = []
        model = opened([window(pages[0])], read()); model.selection = place
        model.onCloseTab = { [unowned model] tab in
            gone.append(tab.title); places.append(model.selection); left.remove(at: tab.index - 1); model.tabClosed(tab, leaving: read(), windows: [window(pages[0])])
        }
        for _ in want { model.closeSelected() }
        check("⌘W again and again closes one after the other: \(pages)", gone, want)
        check("with the selection in the same place", Set(places), [place])
    }
    func inTwoWindows(_ other: String) -> [BrowserTab] {
        tabs([("Inbox", "https://mail.example.com/"), ("Bank", "https://bank.example.com/")])
            + BrowserTab.samples(pid: 900, browserName: "Google Chrome", icon: nil, windowOrder: 1, tabs: [(other, "https://mail.example.com/")], active: 1)
    }
    model = opened([window("Inbox")], inTwoWindows("Inbox")); model.selection = 0
    model.tabClosed(inTwoWindows("Inbox")[0], leaving: inTwoWindows("(1) Inbox"), windows: [window("Inbox")])
    check("a tab that asks first stays selected while the same page in another window changes its title", selected(model), "Inbox")
    var chrome = window("Alpha - Google Chrome"), plan = notes
    chrome.isCurrent = true; chrome.visitedTabs = [VisitedTab(title: "Alpha"), VisitedTab(title: "Delta")]; plan.isPrevious = true
    func letters(_ titles: String...) -> [BrowserTab] { tabs(titles.map { ($0, "https://\($0.lowercased()).example.com/") }) }
    model = opened([chrome, plan], letters("Alpha", "Bravo", "Delta"))
    guard case .tab(let delta) = model.results[model.selection].target else { fatalError() }
    model.closeSelected(); model.tabClosed(delta, leaving: letters("Alpha", "Bravo"), windows: [chrome, plan])
    let next = selected(model); model.pages = []
    check("and the selection stays when more arrives", [delta.title, next, selected(model)], ["Delta", "Bravo", "Bravo"])
    model.appQuit(900); model.tabClosed(delta, leaving: letters("Alpha", "Bravo"), windows: [chrome, plan]); model.query = "bravo"
    check("a browser that quit has no tabs, whatever arrives after", titles(model), ["Search Google for “bravo”"])

    // Keyboards
    model = opened([notes, window("Inbox", pid: 101, app: "Mail")]); closed = []; model.onCloseWindow = { closed.append($0.title) }
    let panel = SwitcherPanel(model: model)
    @MainActor func press(_ characters: String, _ plain: String, _ code: UInt16, _ flags: NSEvent.ModifierFlags = []) -> Bool {
        panel.performKeyEquivalent(with: NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: flags.union(.command), timestamp: 0, windowNumber: 0, context: nil,
                                                          characters: characters, charactersIgnoringModifiers: plain, isARepeat: false, keyCode: code)!)
    }
    model.selection = 0
    check("⌘J with Caps Lock on", [press("j", "J", 38, .capsLock), press("J", "J", 38, .capsLock)], [true, true])
    check("⌘W on a Russian keyboard", [press("w", "ц", 13)], [true]); check("closes the selected window", closed, ["Plan"])
    var searched: [String] = []; model.onOpenPage = { page, _ in searched.append(page.absoluteString) }
    model.query = "lofi beats"; for (key, code) in [("g", 5), ("y", 16), ("c", 8)] as [(String, UInt16)] { check("⌘\(key.uppercased()) is taken", press(key, key, code), true) }
    check("⌘G, ⌘Y and ⌘C search for what's typed", searched, ["https://www.google.com/search?q=lofi%20beats", "https://www.youtube.com/results?search_query=lofi%20beats", "https://chatgpt.com/?q=lofi%20beats"])
    searched = []; model.prepareForShow(currentApp: nil); _ = press("y", "y", 16)
    check("with nothing typed ⌘Y is for what's typed next, before the list is there", [searched.count, model.results.count], [0, 0]); check("the field says so", model.prompt, "Search YouTube")
    model.items = [notes, window("Inbox", pid: 101, app: "Mail")]; model.query = "plan"; check("windows aren't listed then", titles(model), [])
    _ = model.handle(#selector(NSResponder.insertNewline(_:))); check("and Return searches there", searched, ["https://www.youtube.com/results?search_query=plan"])
    searched = []; model.query = ""; _ = press("c", "c", 8); model.query = "why"; _ = model.handle(#selector(NSResponder.insertNewline(_:))); check("another key changes where", searched, ["https://chatgpt.com/?q=why"])
    let esc = #selector(NSResponder.cancelOperation(_:)), backspace = #selector(NSResponder.deleteBackward(_:)); var isCancelled = false; model.onCancel = { isCancelled = true }
    _ = model.handle(esc); check("Esc clears", [model.query, model.prompt], ["", "Ask ChatGPT"]); _ = model.handle(esc); check("then goes back to the list", [model.prompt] + titles(model), ["Switch to window", "Plan", "Inbox"])
    check("and then closes", isCancelled, false); _ = model.handle(esc); check("the panel", isCancelled, true)
    _ = press("g", "g", 5); check("so does Backspace", [model.handle(backspace), model.engine == nil, titles(model).count == 2], [true, true, true]); check("which is the field's otherwise", model.handle(backspace), false)
    _ = press("y", "y", 16); model.prepareForShow(currentApp: nil); check("the panel always opens with the list", model.engine == nil, true)

    // Suggestions, which are made up here
    let down = #selector(NSResponder.moveDown(_:))
    var asked: [String] = [], isSlow = false
    let suggested = ["lofi": ["Lofi", "lofi girl", "lofi music", "lofi girl"], "lofi m": ["lofi mix"], "a": (1...10).map { "a\($0)" }]
    model.onSuggest = { engine, text in
        asked.append("\(engine.name) \(text)")
        if isSlow { try? await Task.sleep(for: .milliseconds(500)) }
        return suggested[text] ?? []
    }
    @MainActor func wait(_ seconds: TimeInterval = 0.4) { RunLoop.main.run(until: Date() + seconds) }
    /// The panel searching YouTube for `text`, with its suggestions there.
    @MainActor func youTube(_ text: String, windows: Bool = true) {
        (asked, searched) = ([], []); model.prepareForShow(currentApp: nil); if windows { model.items = [notes] }
        _ = press("y", "y", 16); model.query = text; wait()
    }
    model.items = [notes]; model.query = "lofi"; wait(); model.query = ""; _ = press("c", "c", 8); model.query = "lofi"; wait(); check("nothing's asked for the list or ChatGPT", asked, [])
    youTube("  "); check("or before something's typed", asked, [])
    youTube("lofi"); check("what's typed comes first, and nothing twice", titles(model), ["lofi", "lofi girl", "lofi music"]); check("asked once", asked, ["YouTube lofi"])
    check("VoiceOver doesn't repeat what's typed", model.results.map(\.spokenLabel), ["Search YouTube", "lofi girl", "lofi music"])
    _ = model.handle(enter); check("Return searches for what's typed", searched, ["https://www.youtube.com/results?search_query=lofi"])
    _ = model.handle(down); _ = model.handle(enter); check("or for the one selected", searched.last, "https://www.youtube.com/results?search_query=lofi%20girl")
    _ = press("3", "3", 20); check("⌘3 for the third", searched.last, "https://www.youtube.com/results?search_query=lofi%20music")
    model.items = [notes, window("Inbox", pid: 101, app: "Mail")]; check("windows that arrive leave the selection", [selected(model)] + titles(model), ["lofi music", "lofi", "lofi girl", "lofi music"])
    youTube("lofi"); model.query = "lofi m"; check("they stay until the next ones are there", titles(model), ["lofi m", "Lofi", "lofi girl", "lofi music"]); wait(); check("which take their place", titles(model), ["lofi m", "lofi mix"])
    youTube("lofi"); model.query = "lofi m"; _ = model.handle(down); wait(); check("but not under one that's selected", [selected(model)] + titles(model), ["Lofi", "lofi m", "Lofi", "lofi girl", "lofi music"])
    youTube("lofi"); model.query = "xyz"; wait(); check("without any the list is gone", titles(model), []); _ = model.handle(enter); check("and Return still searches", searched, ["https://www.youtube.com/results?search_query=xyz"])
    asked = []; for text in ["l", "lo", "lof", "lofi"] { model.query = text; wait(0) }; wait(); check("typing quickly asks once", asked, ["YouTube lofi"])
    youTube("lofi", windows: false); _ = model.handle(down); _ = model.handle(enter); check("the arrows work before the windows are there", searched, ["https://www.youtube.com/results?search_query=lofi%20girl"])
    youTube("lofi"); _ = model.handle(#selector(NSResponder.insertTab(_:))); wait(); check("Tab puts one in the field, and the list stays", [model.text, model.query] + asked + titles(model), ["lofi girl", "lofi", "YouTube lofi", "lofi", "lofi girl", "lofi music"]); _ = press("g", "g", 5); check("where ⌘G takes it from", searched, ["https://www.google.com/search?q=lofi%20girl"])
    model.text = "lofi girl 2"; check("it can be edited", selected(model), "lofi girl 2"); wait(); check("which asks again", asked, ["YouTube lofi", "YouTube lofi girl 2"])
    youTube("lofi "); check("a space at the end stays", model.text, "lofi "); _ = model.handle(down); model.text = "lofi "; check("also when it's edited back", [model.text, selected(model)], ["lofi ", "lofi"])
    youTube("a"); check("no more than fit", model.results.count, Layout.maxVisibleRows)
    isSlow = true; youTube(""); model.query = "lofi"; wait(0.3); _ = model.handle(esc); wait(0.6); check("an answer that comes after Esc is dropped", [asked, titles(model)], [["YouTube lofi"], []])
    model.query = "lofi"; wait(0.3); model.prepareForShow(currentApp: nil); model.items = [notes]; wait(0.6); check("or after the panel opens again", titles(model), ["Plan"]); isSlow = false; model.onSuggest = { _, _ in [] }
    for (answer, list) in [(#"["lo",["lofi","東京 & co"],[],{"a":[[512]]}]"#, ["lofi", "東京 & co"]), (#"["2+2",["= 4","2+2=5"]]"#, ["2+2=5"]), (#"["",[]]"#, []), ("[]", []), (#"{"a":1}"#, []), (#"["a",[1,"b"]]"#, []), ("<html>", []), ("", [])] {
        check("the answer \(answer)", Web.Engine.suggestions(in: Data(answer.utf8)), list)
    }
    searched = []; model.query = "lofi"; panel.focusSearchField(); RunLoop.main.run(until: Date() + 0.1); (panel.firstResponder as? NSText)?.selectAll(nil)
    _ = press("c", "c", 8); check("⌘C copies what's selected instead", [(panel.firstResponder as? NSText)?.selectedRange.length ?? 0, searched.count], [4, 0])

    // Going back, and Setup
    for (a, b) in [(VisitedTab(title: "Draft A", url: "https://example.com/new"), VisitedTab(title: "Draft B", url: "https://example.com/new")), (VisitedTab(title: "GitHub"), VisitedTab(title: "GitHub - acme/shop"))] {
        var visits = VisitHistory()
        for tab in [a, b] { visits.record(.init(pid: 900, windowID: 1, element: element, tab: tab)) }
        check("two tabs that look alike are two visits", visits.visits.map(\.tab?.title), [b.title, a.title])
    }
    var visits = VisitHistory()
    visits.record(.init(pid: 900, windowID: 1, element: element, tab: VisitedTab(title: "(3) Inbox", url: "https://example.com/")))
    visits.forget(VisitedTab(title: "(4) Inbox", url: "https://example.com/"), of: 900, in: 1)
    check("a closed tab is forgotten, whatever its title was", visits.visits.count, 0)
    let setup = WelcomeModel(); var opensAtLogin = true; setup.loginItemState = { opensAtLogin }
    setup.refresh(); opensAtLogin = false; setup.refresh()
    check("Launch at Login turned off in the menu while Setup is open", setup.opensAtLogin, false)
}
print(failed == 0 ? "All passed" : "\(failed) failed")
exit(failed == 0 ? 0 : 1)
