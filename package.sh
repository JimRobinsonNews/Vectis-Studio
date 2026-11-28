#!/bin/zsh
# Builds dist/Vectis Studio.app (self-contained) and dist/Vectis Studio.dmg (drag-to-Applications installer).
set -e
cd "$(dirname "$0")"
VER="0.2.0"; NAME="Vectis Studio"; EXE="vectis_studio"
echo "• building"
cmake -S . -B build -DCMAKE_PREFIX_PATH=/opt/homebrew -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build build 2>&1 | grep -E "error|FAILED" && { echo "build failed"; exit 1; } || true

APP="dist/$NAME.app"
rm -rf dist && mkdir -p "$APP/Contents"/{MacOS,Frameworks,Resources}
cp build/$EXE "$APP/Contents/MacOS/$EXE"
cp -R web "$APP/Contents/Resources/web"
cp engine/THIRD-PARTY-NOTICES.txt "$APP/Contents/Resources/"
cp EULA.md "$APP/Contents/Resources/EULA.txt"; cp LICENSE "$APP/Contents/Resources/LICENSE.txt"
cp vendor/ndi-sdk/lib/macOS/libndi_licenses.txt "$APP/Contents/Resources/" 2>/dev/null || true

echo "• icon"
python3 engine/make_icon.py build/AppIcon.icns
cp build/AppIcon.icns build/StatusIcon.png "build/StatusIcon@2x.png" "$APP/Contents/Resources/"

echo "• Info.plist"
P="$APP/Contents/Info.plist"
cp engine/Info.plist "$P"
/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $VER" "$P"
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $VER" "$P"
/usr/libexec/PlistBuddy -c "Add :CFBundleIconFile string AppIcon" "$P" 2>/dev/null || /usr/libexec/PlistBuddy -c "Set :CFBundleIconFile AppIcon" "$P"
/usr/libexec/PlistBuddy -c "Add :NSHighResolutionCapable bool true" "$P" 2>/dev/null || true
/usr/libexec/PlistBuddy -c "Add :LSApplicationCategoryType string public.app-category.video" "$P" 2>/dev/null || true
/usr/libexec/PlistBuddy -c "Add :LSMinimumSystemVersion string 13.0" "$P" 2>/dev/null || true

echo "• bundling libraries"
python3 engine/bundle_libs.py "$APP/Contents/MacOS/$EXE" "$APP/Contents/Frameworks" "$PWD/vendor/ndi-sdk/lib/macOS/libndi.dylib"

# Signing: set SIGN_ID="Developer ID Application: Your Name (TEAMID)" for a build other Macs will trust.
SIGN_ID=${SIGN_ID:--}
if [ "$SIGN_ID" = "-" ]; then
  echo "• signing (ad-hoc — this Mac only)"; OPTS=(); ENT=()
else
  echo "• signing with: $SIGN_ID (hardened runtime)"; OPTS=(--options runtime --timestamp); ENT=(--entitlements engine/Vectis-Studio.entitlements)
fi
for f in "$APP"/Contents/Frameworks/*.dylib; do codesign --force --sign "$SIGN_ID" "${OPTS[@]}" "$f" 2>&1 | grep -v "replacing existing signature" || true; done
codesign --force --sign "$SIGN_ID" "${OPTS[@]}" "${ENT[@]}" "$APP" 2>&1 | grep -v "replacing existing signature" || true
codesign --verify --deep --strict "$APP" && echo "  signature OK"

echo "• checking the app is self-contained"
BAD=$(otool -L "$APP/Contents/MacOS/$EXE" "$APP"/Contents/Frameworks/*.dylib | grep -E "/opt/homebrew|/Users/|/usr/local" || true)
[ -n "$BAD" ] && { echo "still references outside the bundle:"; echo "$BAD"; exit 1; } || echo "  no external references"

echo "• disk image"
rm -rf build/dmg && mkdir -p build/dmg && cp -R "$APP" build/dmg/ && ln -s /Applications build/dmg/Applications
cp engine/THIRD-PARTY-NOTICES.txt build/dmg/
cp EULA.md "build/dmg/License Agreement (EULA).txt"
DMG="dist/$NAME.dmg"
hdiutil create -quiet -volname "$NAME" -srcfolder build/dmg -ov -format UDZO "$DMG"
if [ "$SIGN_ID" != "-" ]; then
  codesign --force --sign "$SIGN_ID" --timestamp "$DMG"
  if [ -n "$NOTARY_PROFILE" ]; then
    echo "• notarizing (this takes a few minutes)"
    xcrun notarytool submit "$DMG" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$DMG"
    echo "• Gatekeeper check"
    spctl -a -vv -t open --context context:primary-signature "$DMG" || true
    spctl -a -vv "$APP" || true
  else
    echo "  (set NOTARY_PROFILE=<keychain profile> to notarize; see SHARING.md)"
  fi
fi
du -sh "$APP" "$DMG"
echo "done → $DMG"
