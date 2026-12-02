#!/bin/bash
# build_pkg.sh - build the Mbox driver and produce a double-clickable installer:
#   dist/MboxDriver-<version>.pkg
#
# Developer / CI step. End users never run this: they download the .pkg from the
# GitHub Releases page and double-click it.
#
# Requires: Xcode Command Line Tools (clang, pkgbuild, productbuild, osacompile)
# and a static libusb built by scripts/build-libusb.sh (done automatically).
#
# Signing: ad-hoc ("-") by default. Set SIGN_ID / PKG_SIGN_ID to Developer ID
# identities to produce a notarizable, warning-free installer.

set -euo pipefail

VERSION="${MBOX_VERSION:-1.0.0}"
SIGN_ID="${SIGN_ID:--}"
PKG_SIGN_ID="${PKG_SIGN_ID:-}"
IDENTIFIER="cz.lolek.mboxdriver.pkg"
ARCHS="${ARCHS:--arch arm64 -arch x86_64}"     # universal: Apple Silicon + Intel
MINOS="-mmacosx-version-min=12.0"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PKG_DIR="$ROOT/packaging"
BUILD="${MBOX_BUILD_DIR:-/private/tmp/MboxDriver-build}"
STAGE="$BUILD/root"
DIST="$ROOT/dist"
COMPONENT="$BUILD/MboxDriverComponent.pkg"
PRODUCT="$DIST/MboxDriver-$VERSION.pkg"

DRIVER="$STAGE/Library/Audio/Plug-Ins/HAL/Mbox.driver"
SUPPORT="$STAGE/Library/Application Support/MboxDriver"
AGENTS="$STAGE/Library/LaunchAgents"
UTILS="$STAGE/Applications/Utilities"

LIBUSB_PREFIX="${LIBUSB_PREFIX:-$ROOT/build/libusb}"
if [ ! -f "$LIBUSB_PREFIX/lib/libusb-1.0.a" ]; then
    echo "==> Building static libusb"
    bash "$ROOT/scripts/build-libusb.sh" "$LIBUSB_PREFIX"
fi

echo "==> Cleaning $BUILD"
rm -rf "$BUILD"
mkdir -p "$DRIVER/Contents/MacOS" "$SUPPORT" "$AGENTS" "$UTILS" "$DIST"
touch "$BUILD/.metadata_never_index"

# ---- 1. Core Audio plug-in (AudioServerPlugIn) ------------------------------
echo "==> Building Core Audio plug-in"
install -m 644 "$ROOT/src/plugin/Info.plist" "$DRIVER/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $VERSION" "$DRIVER/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $VERSION" "$DRIVER/Contents/Info.plist"
clang++ -std=c++17 -O2 $ARCHS $MINOS -bundle "$ROOT/src/plugin/MboxAudioPlugin.cpp" \
    -o "$DRIVER/Contents/MacOS/MboxAudioPlugin" \
    -framework CoreAudio -framework CoreFoundation -framework AudioToolbox \
    -Wno-deprecated-declarations
codesign --force --sign "$SIGN_ID" "$DRIVER"

# ---- 2. USB engine (mboxd) + test tool (mboxctl) ----------------------------
echo "==> Building USB engine"
# Arrays keep paths with spaces (e.g. iCloud Drive's "Mobile Documents") intact.
LIBUSB_CFLAGS=(-I"$LIBUSB_PREFIX/include/libusb-1.0")
# libusb's macOS backend needs IOKit, CoreFoundation, Security and the ObjC runtime.
LIBUSB_LIBS=("$LIBUSB_PREFIX/lib/libusb-1.0.a" -lobjc -framework IOKit -framework CoreFoundation -framework Security)
clang -O2 -Wall $ARCHS $MINOS -DMBOXD_VERSION="\"$VERSION\"" "${LIBUSB_CFLAGS[@]}" \
    -o "$SUPPORT/mboxd" "$ROOT/src/engine/mboxd.c" "${LIBUSB_LIBS[@]}" -lm
clang -O2 -Wall $ARCHS $MINOS "${LIBUSB_CFLAGS[@]}" \
    -o "$SUPPORT/mboxctl" "$ROOT/src/tools/mboxctl.c" "${LIBUSB_LIBS[@]}" -lm
codesign --force --sign "$SIGN_ID" "$SUPPORT/mboxd" "$SUPPORT/mboxctl"
install -m 755 "$PKG_DIR/uninstall.sh" "$SUPPORT/uninstall.sh"
install -m 644 "$ROOT/LICENSE" "$ROOT/THIRD_PARTY_NOTICES.md" "$SUPPORT/"

# ---- 3. LaunchAgent (starts mboxd at login for every user) -----------------
install -m 644 "$PKG_DIR/cz.lolek.mboxd.plist" "$AGENTS/cz.lolek.mboxd.plist"

# ---- 4. "Uninstall Mbox Driver" app (no Terminal needed) --------------------
echo "==> Building uninstaller app"
osacompile -o "$UTILS/Uninstall Mbox Driver.app" "$PKG_DIR/uninstaller/Uninstall.applescript"
codesign --force --deep --sign "$SIGN_ID" "$UTILS/Uninstall Mbox Driver.app"

# ---- 5. Permissions: coreaudiod must be able to read the plug-in -----------
find "$STAGE" -exec xattr -c {} + 2>/dev/null || true
chmod -R u=rwX,go=rX "$STAGE"
chmod 755 "$SUPPORT/mboxd" "$SUPPORT/mboxctl" "$SUPPORT/uninstall.sh"
chmod +x "$PKG_DIR/scripts/preinstall" "$PKG_DIR/scripts/postinstall"
codesign --verify --verbose "$DRIVER"

# ---- 6. Component + product package ----------------------------------------
echo "==> pkgbuild"
COMPONENT_PLIST="$BUILD/component.plist"
pkgbuild --analyze --root "$STAGE" "$COMPONENT_PLIST"
python3 - "$COMPONENT_PLIST" <<'PY'
import plistlib, sys
with open(sys.argv[1], "rb") as f: items = plistlib.load(f)
for it in items:
    if isinstance(it, dict): it["BundleIsRelocatable"] = False
with open(sys.argv[1], "wb") as f: plistlib.dump(items, f)
PY
pkgbuild --root "$STAGE" --identifier "$IDENTIFIER" --version "$VERSION" \
    --scripts "$PKG_DIR/scripts" --component-plist "$COMPONENT_PLIST" \
    --ownership recommended --install-location / "$COMPONENT"

echo "==> productbuild"
DIST_XML="$BUILD/distribution.xml"
sed "s/__VERSION__/$VERSION/g" "$PKG_DIR/distribution.xml" > "$DIST_XML"
RES="$BUILD/resources"; cp -R "$PKG_DIR/resources" "$RES"; cp "$ROOT/LICENSE" "$RES/LICENSE.txt"
productbuild --distribution "$DIST_XML" --resources "$RES" --package-path "$BUILD" "$PRODUCT"

if [ -n "$PKG_SIGN_ID" ]; then
    productsign --sign "$PKG_SIGN_ID" "$PRODUCT" "$PRODUCT.signed" && mv "$PRODUCT.signed" "$PRODUCT"
fi

echo
echo "Built: $PRODUCT"
