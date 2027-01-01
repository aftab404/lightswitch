# Lightswitch for Windows

The Mac app's switcher as a small native Windows program: C++20 with plain Win32, Direct2D and UI Automation, in one .exe with
nothing to install beside it. It needs Windows 10 (version 1607) or later on x64; it also runs on Windows 11 on Arm.

## Building

```bash
./build.sh
```

This checks the search and the list's logic, then builds `../build/LightswitchSetup.exe` with the version in `VERSION`, which is
Windows' own: the Mac app has another one. It needs Docker, and no Windows: the compiler (mingw-w64) and the installer's (NSIS) are Debian packages in a
container that sees only this folder, `icon/` and `build/`.

`./build.sh demo` builds `../build/windows/LightswitchDemo.exe` instead. Started with `--show`, its panel lists made-up windows,
tabs and apps, and it saves what it draws as `%TEMP%\LightswitchDemo.bmp`.

## Where things are

| | |
|---|---|
| `src/fuzzy.*`, `src/model.*`, `src/web.*` | The search, the list, pins, websites and where you were before. Ported from `Sources/`, without Windows headers |
| `check.cpp` | Checks those with made-up titles |
| `src/panel.cpp` | Draws the panel and handles its keys |
| `src/windows.cpp`, `src/tabs.cpp`, `src/apps.cpp` | Windows, browser tabs and the Start menu's apps |
| `src/browsers.cpp` | Which browsers are attached, and their histories, read with the SQLite that's part of Windows |
| `src/setup.cpp`, `src/about.cpp`, `src/settings.cpp` | The welcome window, updates and problem reports, and what's saved |
| `installer.nsi` | The installer: for the current user, without administrator rights |

A change to the search or the ranking belongs in both apps.

## What's different from the Mac

- The shortcut is Alt+Space, and in the panel both Alt and Ctrl do what ⌘ does: hold Alt and press Space, then J to move down or 2 to
  go to the second row. Tab moves too, but not with Alt, since Windows has Alt+Tab.
- Attached in Setup, Chrome, Edge, Brave and Chromium have their tabs and history listed, Firefox only its tabs and Vivaldi only its
  history: its tabs are part of a web page.
- Tabs are found by title only: Windows doesn't let other programs read their addresses. So a website that's open already isn't listed
  again if its title is the tab's, an address that's pasted opens anew, and a pinned tab is found by its title after the browser
  restarts.
- Ctrl+H minimizes all of an app's windows, since Windows can't hide an app, and Ctrl+Q closes them all.
- Apps come from the Start menu. One that runs without a window, such as in the taskbar's corner, is listed under Applications.
- The panel's background is a solid colour rather than glass.
- Settings and pins are in the registry, under `HKEY_CURRENT_USER\Software\Lightswitch`. Uninstalling removes them.

## Releasing

Windows and the Mac have their own releases, so a change to one doesn't offer the other an update. The first two parts of the
version are the same on both and say which features it has; the last part is each system's own:

- **A change to one system only** raises its last number: Windows goes from 1.3.1 to 1.3.2 and the Mac stays where it is.
- **A new feature for both** raises the first or second number on both, and the last one starts over: both become 1.4.

1. Raise the number in `VERSION`, commit, run `./build.sh` and try the installer.
2. Publish a release tagged `windows-v` and the number, such as `windows-v1.4`, with `LightswitchSetup.exe` in it, and **not as the
   latest one**. The Mac app's update check and the site's download link use GitHub's latest release, so it has to stay a Mac one:

   ```bash
   gh release create windows-v1.4 ../build/LightswitchSetup.exe --latest=false --title "Lightswitch 1.4 for Windows"
   ```

3. The download links on the site and in the main README have the number in them. Point them at the new release, from the folder above
   this one, and push that to `main`:

   ```bash
   sed -i '' "s#windows-v[0-9.]*/LightswitchSetup.exe#windows-v$(cat windows/VERSION)/LightswitchSetup.exe#" index.html README.md
   ```

Check for Updates on Windows offers the newest release with such a tag. It skips betas (`--prerelease`).
