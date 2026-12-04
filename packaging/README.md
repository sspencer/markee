# Packaging & Native Bundles

`markee` includes ready-to-use packaging scripts for macOS, Homebrew, Debian/Ubuntu, and portable release tarballs.

## macOS `.app` Bundle & Login Item

Build `build/Markee.app`, a double-clickable app with its own icon (requires `raylib`; the icon is drawn by `packaging/make-icon.swift`, so it needs `swift` from the Xcode Command Line Tools):

```bash
make app
# Or with Dock icon hidden (LSUIElement) and bundled libraylib:
./packaging/build-macos-app.sh --agent --standalone --version 1.0.0
```

Install into `/Applications` and optionally launch automatically at login:

```bash
cp -R build/Markee.app /Applications/
cp packaging/com.markee.display.plist ~/Library/LaunchAgents/
launchctl load -w ~/Library/LaunchAgents/com.markee.display.plist
```

Customize window defaults (zoom, case theme, corner, idle dimming, auth token) in `~/.config/markee/config.ini`.

## Homebrew Formula

[`packaging/markee.rb`](markee.rb) is a Homebrew formula with a built-in `brew services` definition:

```bash
brew install --HEAD ./packaging/markee.rb
brew services start markee
```

For tagged releases, update `url` and `sha256` in `packaging/markee.rb`.

## Debian / Ubuntu `.deb`

On Debian or Ubuntu (with `dpkg-deb` and `libraylib-dev` installed):

```bash
./packaging/build-deb.sh --version 1.0.0
sudo apt install ./build/markee_1.0.0_*.deb
systemctl --user enable --now markee
```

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

Pushing a `v*` tag runs `.github/workflows/release.yml`, which builds tarballs for macOS arm64, Linux x86_64, and Linux aarch64. raylib is linked statically, so the Linux binaries need only libc, libX11, and an OpenGL driver. The workflow attaches the tarballs and `SHA256SUMS` to a GitHub Release.
