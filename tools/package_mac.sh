#!/bin/bash
# Build dist/60FPS-<version>-mac-<arch>.dmg from a built 60FPS.app.
#
#   tools/package_mac.sh                      # ad-hoc signed (unsigned for Gatekeeper)
#   SIGN_ID="Developer ID Application: …" tools/package_mac.sh   # real signature (notarize separately)
#
# QT_DIR: the Qt the app was built against. Defaults to third_party/qt5-mac (universal, macOS 10.15+, made by
# tools/build_qt_mac.sh) when present, otherwise Homebrew's qt@5 (this Mac's arch and macOS only).
# APP: the bundle to package; defaults to build-universal/60FPS.app with the universal Qt, else build/60FPS.app.
set -euo pipefail
cd "$(dirname "$0")/.."

if [ -z "${QT_DIR:-}" ]; then
    if [ -x third_party/qt5-mac/bin/macdeployqt ]; then QT_DIR=third_party/qt5-mac; else QT_DIR=/opt/homebrew/opt/qt@5; fi
fi
if [ -z "${APP:-}" ]; then
    if [ "$QT_DIR" = third_party/qt5-mac ]; then APP=build-universal/60FPS.app; else APP=build/60FPS.app; fi
fi
SIGN_ID="${SIGN_ID:--}"
APP_SRC="$APP"
[ -d "$APP_SRC" ] || { echo "Build first: $APP_SRC not found" >&2; exit 1; }
echo "Packaging $APP_SRC with Qt from $QT_DIR"
VERSION=$(/usr/libexec/PlistBuddy -c "Print CFBundleShortVersionString" "$APP_SRC/Contents/Info.plist")
ARCHS=$(lipo -archs "$APP_SRC/Contents/MacOS/60FPS")
case "$ARCHS" in *x86_64*arm64*|*arm64*x86_64*) ARCHS=universal ;; esac

STAGE=build/dmg-stage
rm -rf "$STAGE" && mkdir -p "$STAGE"
ditto "$APP_SRC" "$STAGE/60FPS.app"

# Copy Qt frameworks + the cocoa platform plugin into the bundle and rewrite load paths.
"$QT_DIR/bin/macdeployqt" "$STAGE/60FPS.app" -always-overwrite

# macdeployqt doesn't follow @rpath references inside Homebrew dylibs (e.g. freetype -> brotlidec ->
# @rpath/libbrotlicommon). Copy any such library into Frameworks and point the reference at it.
FW="$STAGE/60FPS.app/Contents/Frameworks"
changed=1
while [ $changed = 1 ]; do
    changed=0
    while IFS= read -r f; do
        for dep in $(otool -L "$f" | tail -n +2 | awk '{print $1}' | grep '^@rpath/' | grep -v '\.framework/'); do
            name=${dep#@rpath/}
            if [ ! -f "$FW/$name" ]; then
                src=$(find -L /opt/homebrew/lib /usr/local/lib -maxdepth 1 -name "$name" 2>/dev/null | head -1)
                [ -n "$src" ] || { echo "error: can't find $name (needed by $f)" >&2; exit 1; }
                cp -L "$src" "$FW/$name" && chmod u+w "$FW/$name"
                install_name_tool -id "@executable_path/../Frameworks/$name" "$FW/$name" 2>/dev/null
                echo "bundled $name"
                changed=1
            fi
            install_name_tool -change "$dep" "@executable_path/../Frameworks/$name" "$f" 2>/dev/null
        done
    done < <(find "$STAGE/60FPS.app/Contents" -type f \( -name '*.dylib' -o -perm +111 \))
done
# Qt's virtual-keyboard input plugins are unused here (and only add size).
rm -rf "$STAGE/60FPS.app/Contents/PlugIns/virtualkeyboard" "$STAGE/60FPS.app/Contents/PlugIns/platforminputcontexts"

# Anything still pointing outside the bundle would fail on another Mac.
if otool -L "$STAGE/60FPS.app/Contents/MacOS/60FPS" "$STAGE"/60FPS.app/Contents/Frameworks/*.framework/Versions/5/Qt* \
    | grep -E '^\s+/(opt|usr/local)/'; then
    echo "error: external library references remain" >&2; exit 1
fi

# Sign everything inside-out (--deep is fine for ad-hoc; for Developer ID also add --options runtime --timestamp).
EXTRA=()
[ "$SIGN_ID" != "-" ] && EXTRA=(--options runtime --timestamp)
codesign --force --deep --sign "$SIGN_ID" ${EXTRA[@]+"${EXTRA[@]}"} "$STAGE/60FPS.app"
if [ "$SIGN_ID" = "-" ]; then
    # An ad-hoc signature's default identity is the code hash, so every build looks like a new app
    # and macOS asks for Screen Recording again (System Settings may still show the old switch as
    # on). Give the app a stable designated requirement: its bundle identifier. Developer ID builds
    # get a certificate-based requirement automatically.
    codesign --force --sign - -r='designated => identifier "app.sixtyfps.SixtyFPS"' "$STAGE/60FPS.app"
fi
codesign --verify -R='identifier "app.sixtyfps.SixtyFPS"' "$STAGE/60FPS.app"
codesign --verify --deep --strict "$STAGE/60FPS.app"

# Smoke test: the platform plugin must load from the bundle alone (Homebrew paths hidden via an empty QT_PLUGIN_PATH).
SMOKE_LOG=build/dmg-smoke.log
QT_PLUGIN_PATH= QT_DEBUG_PLUGINS=1 "$STAGE/60FPS.app/Contents/MacOS/60FPS" >"$SMOKE_LOG" 2>&1 &
SMOKE=$!; sleep 4; kill $SMOKE 2>/dev/null || true; wait $SMOKE 2>/dev/null || true
if grep -q "Cannot load library\|could not be initialized" "$SMOKE_LOG"; then
    grep "Cannot load library" "$SMOKE_LOG" >&2
    echo "error: Qt plugins fail to load from the bundle (see $SMOKE_LOG)" >&2; exit 1
fi

ln -s /Applications "$STAGE/Applications"
mkdir -p dist
DMG="dist/60FPS-$VERSION-mac-$ARCHS.dmg"
rm -f "$DMG"
hdiutil create -volname "60FPS" -srcfolder "$STAGE" -fs HFS+ -format UDZO -ov "$DMG" >/dev/null
[ "$SIGN_ID" != "-" ] && codesign --sign "$SIGN_ID" --timestamp "$DMG"
echo "$DMG ($(du -h "$DMG" | cut -f1))"
