#!/bin/bash
# uninstall.sh - remove the Mbox driver. Run as root (the "Uninstall Mbox Driver"
# app does this after asking for your password).
set -u
LABEL="cz.lolek.mboxd"

for uid in $(/bin/ps -axo uid= -o comm= | /usr/bin/awk '$2 ~ /mboxd$/ {print $1}' | /usr/bin/sort -u); do
    /bin/launchctl bootout "gui/$uid/$LABEL" 2>/dev/null || true
done
consoleUser="$(/usr/bin/stat -f%Su /dev/console 2>/dev/null || true)"
if [ -n "$consoleUser" ] && [ "$consoleUser" != "root" ]; then
    uid="$(/usr/bin/id -u "$consoleUser" 2>/dev/null || true)"
    [ -n "$uid" ] && /bin/launchctl bootout "gui/$uid/$LABEL" 2>/dev/null || true
fi
/usr/bin/pkill -x mboxd 2>/dev/null || true

/bin/rm -f "/Library/LaunchAgents/$LABEL.plist"
/bin/rm -rf "/Library/Audio/Plug-Ins/HAL/Mbox.driver"
/bin/rm -rf "/Applications/Utilities/Uninstall Mbox Driver.app"
/usr/sbin/pkgutil --forget cz.lolek.mboxdriver.pkg >/dev/null 2>&1 || true
/usr/bin/killall coreaudiod 2>/dev/null || true
# Remove our own folder last (this script lives in it).
/bin/rm -rf "/Library/Application Support/MboxDriver"
echo "Mbox driver removed."
exit 0
