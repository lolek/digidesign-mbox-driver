#!/bin/bash
# Build a static, universal (arm64 + x86_64) libusb for linking into mboxd.
# Each architecture is built separately and merged with lipo (autoconf does not
# cope well with several -arch flags at once).
# libusb is LGPL-2.1-or-later; see THIRD_PARTY_NOTICES.md.
set -euo pipefail

PREFIX="${1:?usage: build-libusb.sh <install-prefix>}"
VERSION="1.0.30"
SHA256="fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf"
URL="https://github.com/libusb/libusb/releases/download/v$VERSION/libusb-$VERSION.tar.bz2"
ARCH_LIST="${LIBUSB_ARCHS:-arm64 x86_64}"

WORK="$(mktemp -d /tmp/libusb-build.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"
echo "    downloading libusb $VERSION"
curl -fsSL -o libusb.tar.bz2 "$URL"
echo "$SHA256  libusb.tar.bz2" | shasum -a 256 -c -

LIBS=()
for arch in $ARCH_LIST; do
    echo "    building libusb for $arch"
    rm -rf "src-$arch"; mkdir "src-$arch"
    tar xjf libusb.tar.bz2 -C "src-$arch" --strip-components 1
    host="aarch64-apple-darwin"; [ "$arch" = "x86_64" ] && host="x86_64-apple-darwin"
    ( cd "src-$arch" &&
      CC="clang -arch $arch" CFLAGS="-O2 -mmacosx-version-min=12.0" \
        ./configure --host="$host" --prefix="$WORK/inst-$arch" \
                    --enable-static --disable-shared --disable-dependency-tracking >/dev/null &&
      make -j"$(sysctl -n hw.ncpu)" >/dev/null &&
      make install >/dev/null )
    LIBS+=("$WORK/inst-$arch/lib/libusb-1.0.a")
done

FIRST="$(echo $ARCH_LIST | awk '{print $1}')"
rm -rf "$PREFIX"; mkdir -p "$PREFIX/lib"
cp -R "$WORK/inst-$FIRST/include" "$PREFIX/"
cp -R "$WORK/inst-$FIRST/lib/pkgconfig" "$PREFIX/lib/"
lipo -create "${LIBS[@]}" -output "$PREFIX/lib/libusb-1.0.a"
lipo -info "$PREFIX/lib/libusb-1.0.a"
