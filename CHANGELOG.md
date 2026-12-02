## Mbox Driver 1.0.0

First release: the original Digidesign Mbox (1st generation) as a Core Audio device on
macOS 12+ (Apple Silicon and Intel).

- 2 inputs / 2 outputs, 24-bit, 48 kHz, in every app.
- Double-click installer; starts at login; survives unplug/replug.
- Glitch-free clock-drift compensation (exact device-rate measurement + 64-tap sinc resampling).
- Real-time engine threads; per-event diagnostics in `~/Library/Logs/mboxd.log`.
- "Uninstall Mbox Driver" app in Applications › Utilities.
- `mboxctl` diagnostic tool included.

**First launch:** the installer is not signed with a paid Apple certificate - approve it once in
System Settings › Privacy & Security › *Open Anyway*.
