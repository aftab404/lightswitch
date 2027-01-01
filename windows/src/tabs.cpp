// Windows has no Apple Events, so tabs are read the way a screen reader would: through UI Automation, from the browser's own
// tab strip. It gives titles, not addresses.
//
// Two rules keep that quick, both from Chromium's source. Nothing here may look at a web page: asking a page's element for
// as much as its type has Chromium turn on accessibility for every page, which slows it down. And tabs are looked for in the
// raw tree, since the filtered ones leave them out while the window is minimized.
#include "app.h"
#include <algorithm>
#include <map>
#include <mutex>
#include <shlwapi.h>
#include <uiautomation.h>

namespace tabs {
std::function<void(const std::wstring&, std::optional<Tabs>)> onUpdate = [](const std::wstring&, std::optional<Tabs>) {};

/// How long a browser may take to answer, in milliseconds.
static constexpr DWORD timeout = 2000;

using Element = Com<IUIAutomationElement>;

bool isBrowser(const Window& window) {
    // Vivaldi isn't here: its tab strip is a web page itself.
    for (const wchar_t* program : {L"\\chrome.exe", L"\\msedge.exe", L"\\brave.exe", L"\\firefox.exe"}) if (window.program.ends_with(program)) return true;
    return false;
}

// MARK: Reading

struct Client {
    Com<IUIAutomation> automation;
    Com<IUIAutomationCondition> everything, isTab, isButton;
    /// What to have ready of the elements found: only whether they're windows of their own, or enough to know the element.
    Com<IUIAutomationCacheRequest> handles, details;

    Client() {
        if (FAILED(CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation), automation.putVoid()))) return;
        Com<IUIAutomation2> settings;
        if (SUCCEEDED(automation->QueryInterface(__uuidof(IUIAutomation2), settings.putVoid()))) {
            settings->put_ConnectionTimeout(timeout);
            settings->put_TransactionTimeout(timeout);
        }
        automation->CreateTrueCondition(everything.put());
        auto type = [&](long id, Com<IUIAutomationCondition>& condition) {
            VARIANT value;
            value.vt = VT_I4;
            value.lVal = id;
            automation->CreatePropertyCondition(UIA_ControlTypePropertyId, value, condition.put());
        };
        type(UIA_TabItemControlTypeId, isTab);
        type(UIA_ButtonControlTypeId, isButton);
        auto request = [&](Com<IUIAutomationCacheRequest>& request, std::initializer_list<PROPERTYID> properties) {
            if (FAILED(automation->CreateCacheRequest(request.put()))) return;
            request->put_TreeFilter(everything.p);
            for (PROPERTYID property : properties) request->AddProperty(property);
        };
        request(handles, {UIA_NativeWindowHandlePropertyId});
        request(details, {UIA_ClassNamePropertyId, UIA_ControlTypePropertyId, UIA_AutomationIdPropertyId, UIA_NamePropertyId,
                          UIA_RuntimeIdPropertyId, UIA_SelectionItemIsSelectedPropertyId});
    }
    bool isReady() const { return everything && details && handles; }
};

/// Only used on background threads, which all share one COM apartment.
static Client& client() {
    static Client client;
    return client;
}

/// A property as it was when the element was found, out of the ones in `details` or `handles`.
struct Property : VARIANT {
    Property(IUIAutomationElement* element, PROPERTYID id) {
        VariantInit(this);
        element->GetCachedPropertyValueEx(id, TRUE, this);
    }
    Property(const Property&) = delete;
    ~Property() { VariantClear(this); }

    std::wstring text() const { return vt == VT_BSTR && bstrVal ? bstrVal : L""; }
    long number() const { return vt == VT_I4 ? lVal : 0; }
    bool isTrue() const { return vt == VT_BOOL && boolVal; }
};

static std::vector<Element> listed(IUIAutomationElementArray* array) {
    std::vector<Element> elements;
    int count = 0;
    if (array) array->get_Length(&count);
    for (int i = 0; i < count; i++) {
        Element element;
        if (SUCCEEDED(array->GetElement(i, element.put())) && element) elements.push_back(std::move(element));
    }
    return elements;
}

static std::vector<Element> find(IUIAutomationElement* in, TreeScope scope, const Com<IUIAutomationCondition>& condition,
                                 const Com<IUIAutomationCacheRequest>& request) {
    Com<IUIAutomationElementArray> found;
    in->FindAllBuildCache(scope, condition.p, request.p, found.put());
    return listed(found.p);
}

/// Everything of one type in `in`. Windows is asked to pick them out, but Wine can't, so that's checked here too.
static std::vector<Element> findType(IUIAutomationElement* in, CONTROLTYPEID type, const Com<IUIAutomationCondition>& condition) {
    std::vector<Element> found = find(in, TreeScope_Descendants, condition ? condition : client().everything, client().details);
    std::erase_if(found, [&](const Element& element) { return Property(element.p, UIA_ControlTypePropertyId).number() != type; });
    return found;
}

/// Where a browser's tabs are, by the names of Chrome's, Brave's and Edge's own classes or Firefox's ID.
static bool isStrip(const std::wstring& className, const std::wstring& id) {
    return className.find(L"TabStrip") != std::wstring::npos || className.find(L"VerticalTab") != std::wstring::npos || id == L"tabbrowser-tabs";
}

/// Whether `element` leads to web pages, or to parts of the window that have no tabs.
static bool isOffLimits(const std::wstring& className, CONTROLTYPEID type) {
    if (type == UIA_DocumentControlTypeId || type == UIA_TabItemControlTypeId) return true;
    for (const wchar_t* part : {L"WebView", L"WebContents", L"ContentsView", L"ContentsContainer", L"SidePanel", L"Toolbar", L"Bookmark"})
        if (className.find(part) != std::wstring::npos) return true;
    return false;
}

/// Goes down through the browser's frame, one level at a time, until it comes to the tab strips.
static std::vector<Element> findStrips(HWND hwnd) {
    std::vector<Element> strips, level(1);
    if (FAILED(client().automation->ElementFromHandle(hwnd, level[0].put())) || !level[0]) return strips;
    const ULONGLONG start = GetTickCount64();
    for (int depth = 0; depth < 14 && !level.empty() && strips.empty(); depth++) {
        std::vector<Element> next;
        for (const Element& parent : level) {
            for (const Element& child : find(parent.p, TreeScope_Children, client().everything, client().handles)) {
                if (GetTickCount64() - start > timeout) return strips;
                // A window in the window: the page.
                if (Property(child.p, UIA_NativeWindowHandlePropertyId).number()) continue;
                Element known;
                if (FAILED(child->BuildUpdatedCache(client().details.p, known.put())) || !known) continue;
                const std::wstring className = Property(known.p, UIA_ClassNamePropertyId).text();
                if (isStrip(className, Property(known.p, UIA_AutomationIdPropertyId).text())) strips.push_back(known);
                else if (!isOffLimits(className, CONTROLTYPEID(Property(known.p, UIA_ControlTypePropertyId).number()))) next.push_back(known);
            }
        }
        level = std::move(next);
    }
    return strips;
}

static std::wstring idOf(IUIAutomationElement* element) {
    const Property value(element, UIA_RuntimeIdPropertyId);
    std::wstring id;
    if (value.vt == (VT_I4 | VT_ARRAY)) {
        LONG last = -1;
        SafeArrayGetUBound(value.parray, 1, &last);
        for (LONG i = 0; i <= last; i++) {
            int part = 0;
            SafeArrayGetElement(value.parray, &i, &part);
            id += (i ? L"." : L"") + std::to_wstring(part);
        }
    }
    return id;
}

struct Found {
    TabPtr tab;
    Element element;
};

/// The tabs of one window, or none if they can't be read. The strips are kept, so only the first read has to look for them.
static std::vector<Found> read(const Window& window) {
    static std::mutex lock;
    static std::map<uintptr_t, std::vector<Element>> known;
    const HWND hwnd = HWND(window.hwnd);
    if (!client().isReady()) return {};
    std::vector<Element> strips;
    {
        std::lock_guard guard(lock);
        std::erase_if(known, [](const auto& entry) { return !IsWindow(HWND(entry.first)); });
        if (known.count(window.hwnd)) strips = known[window.hwnd];
    }
    std::vector<Element> elements;
    auto readStrips = [&] {
        for (const Element& strip : strips)
            for (Element& tab : findType(strip.p, UIA_TabItemControlTypeId, client().isTab)) elements.push_back(std::move(tab));
    };
    readStrips();
    if (elements.empty()) {
        strips = findStrips(hwnd);
        readStrips();
        std::lock_guard guard(lock);
        if (elements.empty()) known.erase(window.hwnd);
        else known[window.hwnd] = strips;
    }

    std::vector<std::shared_ptr<Tab>> tabs;
    std::vector<Found> found;
    Tabs selected, all;
    std::set<std::wstring> seen;
    for (Element& element : elements) {
        auto tab = std::make_shared<Tab>();
        tab->id = idOf(element.p);
        if (tab->id.empty() || !seen.insert(tab->id).second) continue; // a strip inside another one
        tab->app = window.app, tab->browserName = window.appName, tab->pid = window.pid, tab->hwnd = window.hwnd;
        tab->index = int(tabs.size());
        tab->title = titleWithoutTabState(Property(element.p, UIA_NamePropertyId).text());
        if (tab->title.empty()) tab->title = L"Untitled";
        if (Property(element.p, UIA_SelectionItemIsSelectedPropertyId).isTrue()) selected.push_back(tab);
        tab->prepare();
        tabs.push_back(tab);
        all.push_back(tab);
        found.push_back({tab, std::move(element)});
    }
    // Several can be selected at once, and the window shows one. Its title says which.
    wchar_t caption[512] = {};
    GetWindowTextW(hwnd, caption, 512);
    TabPtr active = selected.size() == 1 ? selected[0] : VisitedTab{caption, L""}.find(selected.empty() ? all : selected);
    if (!active && !selected.empty()) active = selected[0];
    if (!active) return {}; // these can't be right
    for (const auto& tab : tabs) tab->active = tab == active;
    return found;
}

static std::optional<Tabs> readAll(const std::vector<Window>& windows) {
    Tabs tabs;
    for (const Window& window : windows) for (const Found& found : read(window)) tabs.push_back(found.tab);
    return tabs.empty() ? std::nullopt : std::optional(tabs);
}

std::set<std::wstring> refresh(const std::vector<Window>& windows) {
    static std::set<std::wstring> reading;
    if (!settings::searchesTabs()) return {};
    std::map<std::wstring, std::vector<Window>> browsers;
    for (const Window& window : windows) if (isBrowser(window)) browsers[window.app].push_back(window);
    for (const auto& [app, its] : browsers) {
        if (!reading.insert(app).second) continue;
        inBackground([app, its] {
            auto tabs = std::make_shared<std::optional<Tabs>>(readAll(its));
            onMain([app, tabs] {
                reading.erase(app);
                onUpdate(app, std::move(*tabs));
            });
        });
    }
    return reading;
}

// MARK: Switching and closing

static Window windowOf(const Tab& tab) {
    Window window;
    window.hwnd = tab.hwnd, window.pid = tab.pid, window.app = tab.app, window.appName = tab.browserName;
    return window;
}

static Element elementOf(const Tab& tab, const std::vector<Found>& tabs) {
    for (const Found& found : tabs) if (found.tab->id == tab.id) return found.element;
    return {};
}

template <typename Pattern> static Com<Pattern> pattern(const Element& element, PATTERNID id) {
    Com<Pattern> pattern;
    if (element) element->GetCurrentPatternAs(id, __uuidof(Pattern), pattern.putVoid());
    return pattern;
}

static bool select(const Element& tab) {
    if (auto item = pattern<IUIAutomationSelectionItemPattern>(tab, UIA_SelectionItemPatternId)) return SUCCEEDED(item->Select());
    // Older Firefox versions.
    auto button = pattern<IUIAutomationInvokePattern>(tab, UIA_InvokePatternId);
    return button && SUCCEEDED(button->Invoke());
}

void select(const Tab& tab, std::function<void(bool)> done) {
    inBackground([tab, done = std::move(done)] {
        const bool selected = select(elementOf(tab, read(windowOf(tab))));
        onMain([done, selected] { done(selected); });
    });
}

/// Presses the tab's close button if it shows one. Narrow tabs don't unless they're the current one, and pinned ones never do.
static bool pressClose(const Element& tab) {
    if (!tab) return false;
    for (const Element& button : findType(tab.p, UIA_ButtonControlTypeId, client().isButton)) {
        // Not the mute button of a tab that plays sound, which comes first. Names are translated, classes aren't: TabCloseButton
        // in Chromium, tab-close-button in Firefox.
        if (!StrStrIW(Property(button.p, UIA_ClassNamePropertyId).text().c_str(), L"close")) continue;
        // Hidden buttons are still in the raw tree, and pressing one says it worked.
        BOOL isOffscreen = TRUE;
        RECT frame = {};
        if (FAILED(button->get_CurrentIsOffscreen(&isOffscreen)) || isOffscreen) continue;
        if (FAILED(button->get_CurrentBoundingRectangle(&frame)) || IsRectEmpty(&frame)) continue;
        auto press = pattern<IUIAutomationInvokePattern>(button, UIA_InvokePatternId);
        if (press && SUCCEEDED(press->Invoke())) return true;
    }
    return false;
}

void close(const Tab& tab, const std::vector<Window>& windows, std::function<void(bool, std::optional<Tabs>)> done) {
    static std::mutex closing; // one at a time
    inBackground([tab, windows, done = std::move(done)] {
        std::lock_guard guard(closing);
        const Window window = windowOf(tab);
        std::vector<Found> found = read(window);
        const Element element = elementOf(tab, found);
        bool isPressed = pressClose(element);
        if (!isPressed && element) {
            Element before;
            for (const Found& other : found) if (other.tab->active && other.tab->id != tab.id) before = other.element;
            if (before && select(element)) {
                Sleep(100); // the button takes a moment to come up
                isPressed = pressClose(elementOf(tab, read(window)));
                select(before);
            }
        }
        // The page can ask first, and then the tab stays.
        bool isClosed = false;
        for (int i = 0; isPressed && !isClosed && i < 10; i++) {
            Sleep(50);
            found = read(window);
            isClosed = !elementOf(tab, found) && (!found.empty() || !IsWindow(HWND(tab.hwnd)));
        }
        auto left = std::make_shared<std::optional<Tabs>>(readAll(windows));
        onMain([done, isClosed, left] { done(isClosed, std::move(*left)); });
    });
}
}
