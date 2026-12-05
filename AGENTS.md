# Agent guide

## Project

This is a read-only CardputerZero song-sheet viewer built with C++17 and LVGL 9.5. Keep the 320 × 170 device viewport, keyboard-first navigation, and Markdown song format intact.

## Source layout and local workflows

- `src/app/` owns the viewer, song parsing, and app-level key routing.
- `src/model/`, `src/viewmodel/`, `src/view/`, and `src/reactive/` hold the template architecture. Keep durable state out of LVGL callbacks when it belongs in the model or view-model.
- `src/platform/` contains device input and platform integration.
- `assets/songs/` contains the bundled demo; runtime songs come from `$HOME/chordlist` or `CHORDLIST_DIR`, including one artist-folder level.
- `assets/images/chordlist-viewer.png` is the APPLaunch icon.

Before UI, input, or package changes, read the matching instructions under `.agents/skills/`. In particular, use `cardputerzero-ui-feature` for screen and key behavior, `cardputerzero-template-customization` for app identity, and `cardputerzero-package-release` for Debian packaging.

## Build and run

Desktop simulator on Apple Silicon:

```sh
cmake --preset darwin-arm64
cmake --build --preset darwin-arm64-rel
CHORDLIST_DIR="$HOME/path/to/Artists" ./build/darwin-arm64/Release/chordlist_viewer
```

The simulator uses source-tree shell assets and config paths embedded at configure time. After moving the checkout, reconfigure and rebuild from the new path before launching.

For repeatable Unicode UI checks, run `scripts/run-unicode-fixture.sh`. While it is open, `scripts/send-simulator-key.sh <key>` sends an input such as `down`, `tab`, `enter`, or a printable key; use `capture` to refresh the screenshot. The launcher writes the 320 × 170 LVGL display to `$TMPDIR/chordlist-viewer-simulator.png` and removes the fixture when closed. Use `$TMPDIR/chordlist-viewer-simulator-path` to locate the active control fixture.

CardputerZero ARM64 package:

```sh
cmake --preset cp0-cross -DAPP_DISPLAY_NAME=chordlist -DAPP_DEBIAN_REVISION=revN
cmake --workflow --preset cp0-cross-package
```

The package is written to `dist/`. Keep `app-builder.json`, package metadata, and the launcher name in sync when changing app identity. Do not deploy or publish unless the user asks.

## Interaction invariants

- Root list: 4/5 move up, 6 moves down, 7 opens, 8 shuffles. Tab cycles artist order, title order, and search; Enter submits search or opens the focused song.
- Arrow keys and F/Z/X/C navigate. Keep selection focus visible in every list mode.
- Song view: 4 and Backspace return to the list; 5/6 scroll; 7 opens the previous song; 8 skips to a random song.
- Space toggles auto-scroll. The default interval is 2200 ms per line; R/− slows it and T/+ speeds it up.
- Preserve UTF-8 titles and artist names. When metadata has no artist, use the immediate artist-folder name.
- On CardputerZero, keep the 320 × 170 internal controls UI and mirror the active song into the HDMI presenter, detecting hotplug while the app is running. On desktop, simulate the HDMI presentation in a second SDL window by default and keep it synchronized with the active song and scrolling state.

## Repository hygiene

- Inspect `git status` before editing and preserve existing user changes.
- Do not commit generated files under `build/`, `.cache/`, or `dist/`; `.gitignore` excludes them.
- Do not add private song libraries, credentials, or device-specific secrets. Keep only the bundled demo song in the repository.
- Do not claim device behavior is verified from a desktop build.
