# Lightswitch for Windows

The Mac app's switcher as a small native Windows program: C++20 with plain Win32, Direct2D and UI Automation, in one .exe with
nothing to install beside it. It needs Windows 10 (version 1607) or later on x64; it also runs on Windows 11 on Arm.

## Building

```bash
./build.sh
```

This checks the search and the list's logic, then builds `../build/LightswitchSetup.exe` with the version from the Mac app's
`Info.plist`. It needs Docker, and no Windows: the compiler (mingw-w64) and the installer's (NSIS) are Debian packages in a
container that sees only this folder, `icon/` and `build/`.

`./build.sh demo` builds `../build/windows/LightswitchDemo.exe` instead. Started with `--show`, its panel lists made-up windows,
tabs and apps, and it saves what it draws as `%TEMP%\LightswitchDemo.bmp`.

## Where things are

| | |
|---|---|
| `src/fuzzy.*`, `src/model.*` | The search, the list, pins and where you were before. Ported from `Sources/`, without Windows headers |
| `check.cpp` | Checks those with made-up titles |
| `src/panel.cpp` | Draws the panel and handles its keys |
| `src/windows.cpp`, `src/tabs.cpp`, `src/apps.cpp` | Windows, browser tabs and the Start menu's apps |
| `src/setup.cpp`, `src/about.cpp`, `src/settings.cpp` | The welcome window, updates and problem reports, and what's saved |
| `installer.nsi` | The installer: for the current user, without administrator rights |

A change to the search or the ranking belongs in both apps.

## What's different from the Mac

- The shortcut is Alt+Space, and Ctrl does what ⌘ does in the panel. The numbers work with Alt too: hold Alt and press Space, then 2.
- Tabs are listed for Chrome, Edge, Brave and Firefox, by title only: Windows doesn't let other programs read their addresses.
  Vivaldi's windows are listed without their tabs, which are part of a web page there.
  A pinned tab is found again by its title after the browser restarts.
- Ctrl+H minimizes all of an app's windows, since Windows can't hide an app, and Ctrl+Q closes them all.
- Apps come from the Start menu. One that runs without a window, such as in the taskbar's corner, is listed under Applications.
- The panel's background is a solid colour rather than glass.
- Settings and pins are in the registry, under `HKEY_CURRENT_USER\Software\Lightswitch`. Uninstalling removes them.

## Releasing

Both apps and the site use GitHub's *latest* release. So put `LightswitchSetup.exe` into the same release as `Lightswitch.dmg`; a
release of its own marked latest would break the Mac app's update check and the site's download link. Check for Updates on Windows
only offers a release that has a `LightswitchSetup.exe`.
