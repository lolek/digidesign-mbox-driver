#!/bin/bash
# Build the installer from source and install it (for developers).
# Regular users: download the .pkg from the Releases page instead.
set -euo pipefail
cd "$(dirname "$0")"
bash packaging/build_pkg.sh
PKG="$(ls -t dist/MboxDriver-*.pkg | head -1)"
echo "==> Installing $PKG (administrator password required)"
sudo installer -pkg "$PKG" -target /
