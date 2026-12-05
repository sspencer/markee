#!/usr/bin/env bash
set -euo pipefail

# Build a native macOS Markee.app bundle in build/Markee.app
#
# Usage:
#   ./packaging/build-macos-app.sh [--version 1.1.1] [--agent] [--standalone]
#                                  [--universal] [--sign "Developer ID Application: ..."]
#                                  [--notarize <keychain-profile>] [--dmg]
#
# Options:
#   --version <ver>        Bundle version string (default: 1.1.1)
#   --agent                Set LSUIElement=true (hide Dock icon by default)
#   --standalone           Copy libraylib dylib into Contents/Frameworks and rewrite install name
#   --universal            Build arm64 + x86_64 universal binary via lipo
#                          (set RAYLIB_ARM64_PREFIX and RAYLIB_X86_64_PREFIX if not universal)
#   --sign <identity>      Code-sign with hardened runtime (--options runtime --timestamp)
#   --notarize <profile>   Notarize & staple via xcrun notarytool (requires --sign)
#   --dmg                  Package Markee.app + /Applications symlink into build/Markee-<ver>.dmg

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="1.1.1"
LSUI_ELEMENT="false"
STANDALONE="false"
UNIVERSAL="false"
SIGN_ID=""
NOTARIZE_PROFILE=""
MAKE_DMG="false"
OUT_APP="${ROOT_DIR}/build/Markee.app"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --version) VERSION="$2"; shift 2 ;;
    --agent) LSUI_ELEMENT="true"; shift ;;
    --standalone) STANDALONE="true"; shift ;;
    --universal) UNIVERSAL="true"; shift ;;
    --sign) SIGN_ID="$2"; shift 2 ;;
    --notarize) NOTARIZE_PROFILE="$2"; shift 2 ;;
    --dmg) MAKE_DMG="true"; shift ;;
    --out) OUT_APP="$2"; shift 2 ;;
    -h|--help)
      sed -n '3,19p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 1 ;;
  esac
done

if [[ -n "${NOTARIZE_PROFILE}" && -z "${SIGN_ID}" ]]; then
  echo "error: --notarize requires --sign <Developer ID identity>" >&2
  exit 1
fi

if [[ "${UNIVERSAL}" == "true" ]]; then
  UNI_TMP="$(mktemp -d)"
  trap 'rm -rf "${UNI_TMP}"' EXIT
  ARM_PREFIX="${RAYLIB_ARM64_PREFIX:-$(brew --prefix raylib 2>/dev/null || echo /opt/homebrew/opt/raylib)}"
  X86_PREFIX="${RAYLIB_X86_64_PREFIX:-/usr/local/opt/raylib}"
  echo "Building arm64 slice..."
  make -C "${ROOT_DIR}" clean >/dev/null
  make -C "${ROOT_DIR}" release OPT_FLAGS="-O3 -DNDEBUG -arch arm64" \
    RAYLIB_CFLAGS="-I${ARM_PREFIX}/include" \
    RAYLIB_LIBS="-L${ARM_PREFIX}/lib -lraylib -framework OpenGL -framework Cocoa -framework IOKit -framework CoreVideo -framework CoreAudio -framework AudioToolbox"
  cp "${ROOT_DIR}/markee" "${UNI_TMP}/markee-arm64"
  echo "Building x86_64 slice..."
  make -C "${ROOT_DIR}" clean >/dev/null
  make -C "${ROOT_DIR}" release OPT_FLAGS="-O3 -DNDEBUG -arch x86_64" \
    RAYLIB_CFLAGS="-I${X86_PREFIX}/include" \
    RAYLIB_LIBS="-L${X86_PREFIX}/lib -lraylib -framework OpenGL -framework Cocoa -framework IOKit -framework CoreVideo -framework CoreAudio -framework AudioToolbox"
  cp "${ROOT_DIR}/markee" "${UNI_TMP}/markee-x86_64"
  lipo -create -output "${ROOT_DIR}/markee" "${UNI_TMP}/markee-arm64" "${UNI_TMP}/markee-x86_64"
  echo "Created universal binary: $(lipo -info "${ROOT_DIR}/markee")"
elif [[ ! -x "${ROOT_DIR}/markee" ]]; then
  echo "Building markee..."
  make -C "${ROOT_DIR}" release
fi

rm -rf "${OUT_APP}"
mkdir -p "${OUT_APP}/Contents/MacOS" "${OUT_APP}/Contents/Resources" "${OUT_APP}/Contents/Frameworks"

cp "${ROOT_DIR}/markee" "${OUT_APP}/Contents/MacOS/markee"
chmod 0755 "${OUT_APP}/Contents/MacOS/markee"

ICON_TMP="$(mktemp -d)"
ICONSET="${ICON_TMP}/Markee.iconset"
mkdir -p "${ICONSET}"
if swift "${ROOT_DIR}/packaging/make-icon.swift" "${ICON_TMP}/icon.png"; then
  for s in 16 32 128 256 512; do
    sips -z $s $s "${ICON_TMP}/icon.png" --out "${ICONSET}/icon_${s}x${s}.png" >/dev/null
    sips -z $((s * 2)) $((s * 2)) "${ICON_TMP}/icon.png" --out "${ICONSET}/icon_${s}x${s}@2x.png" >/dev/null
  done
  iconutil -c icns "${ICONSET}" -o "${OUT_APP}/Contents/Resources/Markee.icns"
else
  echo "warning: icon generation failed (needs swift from Xcode CLT); app will use the generic icon" >&2
fi
rm -rf "${ICON_TMP}"

if [[ "${STANDALONE}" == "true" ]]; then
  RAYLIB_DYLIB="$(otool -L "${OUT_APP}/Contents/MacOS/markee" | awk '/libraylib/ {print $1; exit}')"
  if [[ -n "${RAYLIB_DYLIB}" && -f "${RAYLIB_DYLIB}" ]]; then
    DYLIB_BASE="$(basename "${RAYLIB_DYLIB}")"
    cp "${RAYLIB_DYLIB}" "${OUT_APP}/Contents/Frameworks/${DYLIB_BASE}"
    chmod 0644 "${OUT_APP}/Contents/Frameworks/${DYLIB_BASE}"
    install_name_tool -id "@executable_path/../Frameworks/${DYLIB_BASE}" "${OUT_APP}/Contents/Frameworks/${DYLIB_BASE}"
    install_name_tool -change "${RAYLIB_DYLIB}" "@executable_path/../Frameworks/${DYLIB_BASE}" "${OUT_APP}/Contents/MacOS/markee"
    if command -v codesign >/dev/null 2>&1; then
      codesign --force --sign - "${OUT_APP}/Contents/Frameworks/${DYLIB_BASE}"
      codesign --force --sign - "${OUT_APP}/Contents/MacOS/markee"
    fi
    echo "Bundled ${DYLIB_BASE} into ${OUT_APP}/Contents/Frameworks/"
  fi
fi

cat > "${OUT_APP}/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key>
  <string>en</string>
  <key>CFBundleExecutable</key>
  <string>markee</string>
  <key>CFBundleIconFile</key>
  <string>Markee</string>
  <key>CFBundleIdentifier</key>
  <string>com.markee.display</string>
  <key>CFBundleInfoDictionaryVersion</key>
  <string>6.0</string>
  <key>CFBundleName</key>
  <string>Markee</string>
  <key>CFBundleDisplayName</key>
  <string>Markee</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>CFBundleShortVersionString</key>
  <string>${VERSION}</string>
  <key>CFBundleVersion</key>
  <string>${VERSION}</string>
  <key>LSMinimumSystemVersion</key>
  <string>12.0</string>
  <key>NSHighResolutionCapable</key>
  <true/>
  <key>LSUIElement</key>
  <${LSUI_ELEMENT}/>
  <key>CFBundleURLTypes</key>
  <array>
    <dict>
      <key>CFBundleURLName</key>
      <string>com.markee.display.url</string>
      <key>CFBundleURLSchemes</key>
      <array>
        <string>markee</string>
      </array>
    </dict>
  </array>
  <key>CFBundleDocumentTypes</key>
  <array>
    <dict>
      <key>CFBundleTypeName</key>
      <string>GIF Animation</string>
      <key>CFBundleTypeRole</key>
      <string>Viewer</string>
      <key>LSHandlerRank</key>
      <string>Alternate</string>
      <key>LSItemContentTypes</key>
      <array>
        <string>com.compuserve.gif</string>
      </array>
    </dict>
    <dict>
      <key>CFBundleTypeName</key>
      <string>Image</string>
      <key>CFBundleTypeRole</key>
      <string>Viewer</string>
      <key>LSHandlerRank</key>
      <string>Alternate</string>
      <key>LSItemContentTypes</key>
      <array>
        <string>public.png</string>
        <string>public.jpeg</string>
        <string>public.tiff</string>
      </array>
    </dict>
    <dict>
      <key>CFBundleTypeName</key>
      <string>Markee Draw Script</string>
      <key>CFBundleTypeRole</key>
      <string>Viewer</string>
      <key>LSHandlerRank</key>
      <string>Alternate</string>
      <key>LSItemContentTypes</key>
      <array>
        <string>public.json</string>
      </array>
    </dict>
  </array>
  <key>NSLocalNetworkUsageDescription</key>
  <string>Markee uses the local network to advertise and discover LED displays over Bonjour.</string>
  <key>NSBonjourServices</key>
  <array>
    <string>_markee._tcp</string>
  </array>
  <key>NSAppleScriptEnabled</key>
  <true/>
  <key>OSAScriptingDefinition</key>
  <string>Markee.sdef</string>
  <key>NSServices</key>
  <array>
    <dict>
      <key>NSMenuItem</key>
      <dict>
        <key>default</key>
        <string>Send to Markee</string>
      </dict>
      <key>NSMessage</key>
      <string>sendToMarkee</string>
      <key>NSPortName</key>
      <string>Markee</string>
      <key>NSSendTypes</key>
      <array>
        <string>public.utf8-plain-text</string>
        <string>NSStringPboardType</string>
        <string>public.png</string>
        <string>com.compuserve.gif</string>
        <string>public.file-url</string>
      </array>
    </dict>
  </array>
</dict>
</plist>
EOF

cp "${ROOT_DIR}/packaging/com.markee.display.plist" "${OUT_APP}/Contents/Resources/"
cp "${ROOT_DIR}/packaging/Markee.sdef" "${OUT_APP}/Contents/Resources/"

if [[ -n "${SIGN_ID}" ]]; then
  echo "Signing ${OUT_APP} with hardened runtime (${SIGN_ID})..."
  for fw in "${OUT_APP}/Contents/Frameworks/"*.dylib; do
    [[ -e "$fw" ]] || continue
    codesign --force --options runtime --timestamp --sign "${SIGN_ID}" "$fw"
  done
  codesign --force --options runtime --timestamp --sign "${SIGN_ID}" "${OUT_APP}/Contents/MacOS/markee"
  codesign --force --options runtime --timestamp --sign "${SIGN_ID}" "${OUT_APP}"
  codesign --verify --deep --strict --verbose=2 "${OUT_APP}"
fi

if [[ -n "${NOTARIZE_PROFILE}" ]]; then
  NOTARY_ZIP="$(mktemp -d)/Markee-${VERSION}.zip"
  echo "Submitting ${OUT_APP} for notarization (profile: ${NOTARIZE_PROFILE})..."
  ditto -c -k --keepParent "${OUT_APP}" "${NOTARY_ZIP}"
  xcrun notarytool submit "${NOTARY_ZIP}" --keychain-profile "${NOTARIZE_PROFILE}" --wait
  rm -rf "$(dirname "${NOTARY_ZIP}")"
  xcrun stapler staple "${OUT_APP}"
fi

echo "Built ${OUT_APP} (version ${VERSION}, LSUIElement=${LSUI_ELEMENT})"

if [[ "${MAKE_DMG}" == "true" ]]; then
  DMG_PATH="${ROOT_DIR}/build/Markee-${VERSION}.dmg"
  DMG_STAGE="$(mktemp -d)"
  cp -R "${OUT_APP}" "${DMG_STAGE}/Markee.app"
  ln -s /Applications "${DMG_STAGE}/Applications"
  rm -f "${DMG_PATH}"
  hdiutil create -volname "Markee ${VERSION}" -srcfolder "${DMG_STAGE}" \
    -ov -format UDZO "${DMG_PATH}" >/dev/null
  rm -rf "${DMG_STAGE}"
  if [[ -n "${SIGN_ID}" ]]; then
    codesign --force --timestamp --sign "${SIGN_ID}" "${DMG_PATH}"
  fi
  if [[ -n "${NOTARIZE_PROFILE}" ]]; then
    xcrun notarytool submit "${DMG_PATH}" --keychain-profile "${NOTARIZE_PROFILE}" --wait
    xcrun stapler staple "${DMG_PATH}"
  fi
  echo "Built ${DMG_PATH}"
fi
