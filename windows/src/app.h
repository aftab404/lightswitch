// What the Windows parts of Lightswitch share.
#pragma once
#include "model.h"
#include <windows.h>
#include <functional>

#define LIGHTSWITCH_VERSION_W L"" LIGHTSWITCH_VERSION // from build.sh, which takes it from the VERSION file

constexpr int appIconID = 1;
extern HINSTANCE instance;

/// Runs `work` on the main thread soon. Everything but the reading in the background happens there.
void onMain(std::function<void()> work);
/// Runs `work` on a thread of its own, in a COM apartment of its own if it needs the shell.
void inBackground(std::function<void()> work, bool usesShell = false);

template <typename T> struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com& other) : p(other.p) { if (p) p->AddRef(); }
    Com(Com&& other) noexcept : p(other.p) { other.p = nullptr; }
    ~Com() { if (p) p->Release(); }
    Com& operator=(Com other) noexcept { std::swap(p, other.p); return *this; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p; }
    T** put() { if (p) p->Release(); p = nullptr; return &p; }
    void** putVoid() { return reinterpret_cast<void**>(put()); }
};

struct Shortcut {
    UINT key = VK_SPACE, modifiers = MOD_ALT;
    bool operator==(const Shortcut&) const = default;
    /// Like "Alt+Space".
    std::wstring name() const;
    /// The modifiers held right now, as RegisterHotKey has them.
    static UINT heldModifiers();
    static std::wstring modifierNames(UINT modifiers);
};

/// Kept in HKEY_CURRENT_USER\Software\Lightswitch, which the uninstaller removes.
namespace settings {
Shortcut shortcut();
void setShortcut(const Shortcut& shortcut);
bool isWelcomed();
void setWelcomed();
std::vector<Pin> pins();
void setPins(const std::vector<Pin>& pins);
/// When pages were taken out of the suggestions, by their address's fingerprint.
std::map<std::wstring, double> removedPages();
void addRemovedPage(const std::wstring& fingerprint, double time);

/// Whether this copy was put here by the installer. Others don't start with Windows: they may be about to go.
bool isInstalled();
bool startsWithWindows();
void setStartsWithWindows(bool on);
/// It starts with Windows unless that's been turned off.
void syncStartup();
}

namespace apps {
/// Rereads the Start menu's list of apps in the background if it's a minute old, then calls `onUpdate`.
void refreshIfStale();
extern std::function<void()> onUpdate;
/// The apps that have no window listed already.
std::vector<AppPtr> launchable(const std::vector<Window>& windows);
/// The key of the app that has `id`, the ID a window gives itself, in the Start menu's list, or nothing. This is what tells
/// apart apps that share a program, like the ones a browser makes from web pages.
std::wstring keyOf(const std::wstring& id, const std::wstring& program);
/// The Start menu's name for an app, or else the one its program file gives.
std::wstring name(const std::wstring& key, const std::wstring& path);
void open(const App& app);

struct Icon {
    UINT32 width = 0, height = 0;
    std::vector<UINT32> pixels; // premultiplied BGRA
};
/// The app's icon at `size` pixels if it's been read. If not, it's read in the background, then `onIcon` is called.
const Icon* icon(const std::wstring& key, int size);
extern std::function<void()> onIcon;
}

namespace windows {
/// Follows which window you're in, and in a browser which tab.
void startTracking();
/// Every window Alt+Tab would show, on every desktop, the ones you were in last first.
std::vector<Window> list();
/// Whether `hwnd` is still there, for a window that was listed.
bool isListed(HWND hwnd);
void focus(HWND hwnd);
/// Both say whether the window was told to. They leave it to the window what comes of it.
bool close(HWND hwnd);
bool minimize(HWND hwnd);
/// Lightswitch switched to `tab`, or read that it's the one you're on, or closed it.
void visited(const Tab& tab);
void closed(const Tab& tab);
}

/// The browsers Lightswitch can be attached to, by an ID of its own like "chrome".
namespace browsers {
enum Feature : DWORD { tabs = 1, history = 2 };
struct Browser {
    std::wstring id, name, program;
    /// What it has: its open tabs, the pages in its history, or both.
    DWORD features;
};
/// The ones on this PC, the default one first. `running` can have others that aren't registered.
std::vector<Browser> installed(const std::vector<Window>& running = {});
/// The ID of the one that `program` is, a path in lower case, or nothing.
std::wstring idOf(const std::wstring& program);
/// For `apps::icon`, as `findIcons` last found it. Without an ID, the default browser's.
std::wstring iconKey(const std::wstring& id);
/// Looks up where the browsers and so their icons are, in the background: it's asked for every row that's drawn.
void findIcons();

bool isAttached(const std::wstring& id);
bool isOn(Feature feature, const std::wstring& id);
/// Turns on everything it has.
void attach(const Browser& browser);
void detach(const std::wstring& id);
void turn(Feature feature, bool on, const std::wstring& id);
/// Until 1.3 there was one switch for every browser's tabs, on from the start. Keeps that for people who had it. Once.
void carryOver(bool hasRunBefore);

/// Opens a page in a browser, or without an ID in the default one. Says whether it could.
bool open(const std::wstring& url, const std::wstring& id);
/// Where a browser keeps its profiles, if its history can be read.
std::wstring dataFolder(const std::wstring& id);
}

namespace history {
/// Every attached browser's pages, the likeliest first.
const Pages& pages();
/// Reads the histories that changed since the last time, in the background, and lets go of the ones that were turned off. Calls
/// `onUpdate` after each.
void refresh();
extern std::function<void()> onUpdate;
/// Doesn't suggest the page any more, until it's visited again. The browser's own history stays as it is.
void remove(const std::wstring& url);
std::wstring fingerprint(const std::wstring& url);
}

namespace tabs {
/// Whether the window's browser is attached, with its tabs.
bool isRead(const Window& window);
/// Starts reading the tabs of those browsers among `windows`, unless a read of one is still going. Returns the ones being
/// read, each of which will call `onUpdate`, with nothing if its tabs couldn't be read.
std::set<std::wstring> refresh(const std::vector<Window>& windows);
extern std::function<void(const std::wstring& app, std::optional<Tabs> tabs)> onUpdate;
/// Makes `tab` the one its window shows. Calls back with whether it did.
void select(const Tab& tab, std::function<void(bool)> done);
/// Calls back with whether the tab is gone and the browser's tabs afterwards, if they could be read. `windows` are the
/// browser's.
void close(const Tab& tab, const std::vector<Window>& windows, std::function<void(bool, std::optional<Tabs>)> done);
}

/// The switcher itself: a window without a frame whose every pixel Lightswitch draws, so nothing can add a border or show
/// it half drawn.
namespace panel {
void create(Model& model);
bool isVisible();
void show();
/// With `returnsFocus`, to the window you were in.
void hide(bool returnsFocus);
/// Makes it invisible while it stays the active window, which is what may start apps in front.
void fadeOut();
/// Draws it again soon.
void invalidate();
extern std::function<void()> onHide;
}

namespace setup {
/// The welcome window, which is also Setup.
void show();
bool isVisible();
void switcherDidOpen();
/// Rereads the shortcut, after it was changed or freed.
void refresh();
void recordShortcut();
bool isRecording();
/// The shortcut was pressed while recording, so it's kept.
void keepShortcut();
}

namespace about {
void show();
void checkForUpdates();
void reportProblem();
/// A message with a heading and buttons. Returns the index of the one that was pressed, or -1.
int ask(const std::wstring& heading, const std::wstring& text, const std::vector<std::wstring>& buttons);
void openLink(const std::wstring& address);
}

/// The parts of main.cpp the other windows need.
namespace lightswitch {
Shortcut shortcut();
bool hasShortcut();
/// Tries a shortcut. Returns why it can't be used, or nothing once it's in use.
std::wstring useShortcut(const Shortcut& shortcut);
}
