# Packaging & Native Bundles

`markee` includes ready-to-use packaging for macOS, Homebrew, Arch Linux, Debian/Ubuntu, and portable release tarballs.

## macOS `.app` Bundle & Login Item

Build `build/Markee.app`, a self-contained double-clickable app with its own icon (zero third-party dependencies — links only Apple system frameworks; the icon is drawn by `packaging/make-icon.swift`, so it needs `swift` from the Xcode Command Line Tools):

```bash
make app
# App bundle + drag-to-Applications .dmg:
./packaging/build-macos-app.sh --dmg --version 1.1.1
# Signed, notarized universal (arm64 + x86_64) release .dmg:
./packaging/build-macos-app.sh --universal --dmg \
  --sign "Developer ID Application: Your Name (TEAMID)" \
  --notarize "markee-notary" --version 1.1.1
```

Install into `/Applications`:

```bash
cp -R build/Markee.app /Applications/
```

Inside `Markee.app`, open **Markee > Settings… > Startup** (`⌘,`) to toggle **Open Markee at login** (managed via `SMAppService` in System Settings > General > Login Items) and switch between Dock and menu-bar-only modes at runtime. On macOS 12 or headless setups you can still use the included LaunchAgent plist:

```bash
cp packaging/com.markee.display.plist ~/Library/LaunchAgents/
launchctl load -w ~/Library/LaunchAgents/com.markee.display.plist
```

Customize window defaults (zoom, case theme, corner, idle dimming, auth token) in `~/.config/markee/config.ini`.

## Homebrew Formula & Cask

[`packaging/markee.rb`](markee.rb) is a Homebrew formula with a built-in `brew services` definition, and [`packaging/markee-cask.rb`](markee-cask.rb) installs `Markee.app` plus the `markee` CLI binary from a release `.dmg`:

```bash
brew install --HEAD ./packaging/markee.rb
brew services start markee

# Or install the native macOS app bundle via Cask:
brew install --cask ./packaging/markee-cask.rb
```

For tagged releases, update `url`, `version`, and `sha256` in `packaging/markee.rb` and `packaging/markee-cask.rb`.

## Arch Linux

[`packaging/arch/PKGBUILD`](arch/PKGBUILD) builds a tagged release and [`packaging/arch/markee-git/PKGBUILD`](arch/markee-git/PKGBUILD) builds the latest `master`. Both run the C test suite in `check()` and install everything `make install` does (binary, man page, completions, desktop entry, icons, systemd user units), plus the license and examples:

```bash
cd packaging/arch/markee-git && makepkg -si     # latest master
cd packaging/arch && makepkg -si                # tagged release (bump pkgver, then updpkgsums)
```

They link against the system `raylib` package.

## Debian / Ubuntu `.deb`

On Debian or Ubuntu (with `dpkg-deb` and `libraylib-dev` installed):

```bash
./packaging/build-deb.sh --version 1.0.0 --maintainer "Your Name <you@example.com>"
sudo apt install ./build/markee_1.0.0_*.deb
systemctl --user enable --now markee
```

The maintainer can also come from `MARKEE_DEB_MAINTAINER`. `Depends` is worked out from the binary: a release build links raylib statically and needs only libc, libX11 and OpenGL, while a dynamically linked build also depends on the raylib package.

## systemd User Units (Linux)

`make install`, the `.deb` and the Arch packages install two systemd user units:

- **`markee.service`** runs the display for the graphical session. It starts `markee` with no flags, so window placement and looks come from `~/.config/markee/config.ini`, for example `[window] borderless = true`, `always_on_top = true`, `position = ne`, `save_position = true`. To pass flags instead, run `systemctl --user edit markee`.
- **`markee.socket`** starts the display on first use. systemd listens on the [local control socket](../docs/API.md#local-control-socket) (`$XDG_RUNTIME_DIR/markee-7433.sock`), and the first `markee say …`, `xdg-open markee://…` or `curl --unix-socket` request launches `markee.service` and is then served. If you change markee's port, edit the socket path in the unit to match (`systemctl --user edit markee.socket`).

```bash
systemctl --user enable --now markee           # start at login
systemctl --user enable --now markee.socket    # or: start on first use
```

Both units are bound to `graphical-session.target`, so they need a session manager that starts it (GNOME, KDE, or uwsm on Hyprland). With socket activation enabled, quitting the window (`Q`) leaves the socket listening, so the next client request starts markee again. Run `systemctl --user stop markee.socket` to stop that.

## Linux Desktop Integration

`make install` (and the `.deb`) installs `markee.desktop` and the app icon (`packaging/linux/markee.svg`, plus 48/128/256 px PNGs) into the freedesktop locations, so Markee shows up in app launchers (GNOME, KDE, walker, rofi, …) with its own icon. The desktop entry is generated from `packaging/linux/markee.desktop.in` with the install's `BINDIR`. The Linux release tarball carries the same files under `share/`; copy that directory into `~/.local/share` (or `/usr/local/share`) to install them.

To start Markee at login on a desktop without systemd user services, copy the desktop entry into `~/.config/autostart/`.

The PNGs are rendered from the SVG; after editing it, regenerate them with:

```bash
for s in 48 128 256; do rsvg-convert -w $s -h $s packaging/linux/markee.svg -o packaging/linux/markee-$s.png; done
```

## Release Tarball

Build a portable `build/markee-<version>-<os>-<arch>.tar.gz`:

```bash
make tarball
```

Pushing a `v*` tag runs `.github/workflows/release.yml`, which builds tarballs for macOS arm64 (native AppKit + Metal, linking only Apple system frameworks) and Linux x86_64 / aarch64 (raylib linked statically, so the Linux binaries need only libc, libX11, and an OpenGL driver). The workflow attaches the tarballs and `SHA256SUMS` to a GitHub Release.
