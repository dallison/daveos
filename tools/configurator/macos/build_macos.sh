#!/bin/sh
# Build the native macOS DaveOS Build Configurator app bundle.
set -eu
DIR=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
APP="$DIR/DaveOSConfigurator.app"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
swiftc -O \
  -framework SwiftUI -framework AppKit \
  "$DIR/DaveOSConfigurator.swift" \
  -o "$APP/Contents/MacOS/DaveOSConfigurator"
cat > "$APP/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>DaveOS Configurator</string>
  <key>CFBundleIdentifier</key><string>org.daveos.configurator</string>
  <key>CFBundleVersion</key><string>1.0</string>
  <key>CFBundleExecutable</key><string>DaveOSConfigurator</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
EOF
echo "Built $APP"
