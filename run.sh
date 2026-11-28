#!/bin/zsh
# Developer launch: build, package as a Vectis Studio.app (so macOS can grant camera/mic/network access to it), and open it.
cd "$(dirname "$0")" || exit 1
pkill -f "Vectis Studio.app/Contents/MacOS/vectis_studio" 2>/dev/null; pkill -x vectis_studio 2>/dev/null
cmake -S . -B build -DCMAKE_PREFIX_PATH=/opt/homebrew >/dev/null && cmake --build build 2>&1 | grep -E "error|FAILED" && exit 1
APP="build/Vectis Studio.app"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp build/vectis_studio "$APP/Contents/MacOS/vectis_studio"
cp engine/Info.plist "$APP/Contents/Info.plist"
python3 engine/make_icon.py build/AppIcon.icns >/dev/null 2>&1 && cp build/AppIcon.icns build/StatusIcon.png "build/StatusIcon@2x.png" "$APP/Contents/Resources/"
/usr/libexec/PlistBuddy -c "Add :CFBundleIconFile string AppIcon" "$APP/Contents/Info.plist" 2>/dev/null
codesign --force --sign - "$APP" 2>&1 | grep -v "replacing existing signature"
sleep 1
open -n "$APP" --stdout /tmp/vectis.log --stderr /tmp/vectis.log --args --web "$PWD/web"
echo "Vectis Studio started → http://localhost:8420   (log: ~/Library/Logs/Vectis Studio.log)"
