## Mbox Driver 1.2.0

- **Sleep and wake.** Before the Mac goes to sleep the driver stops streaming and releases the
  Mbox cleanly; after wake it reconnects on its own. The driver never prevents sleep.
- **Fix:** while nothing was playing, the playback buffer regulator slowly drifted to its
  limit (visible as "centering out -300 ppm" in the log). It now rests at zero while idle, so
  playback always restarts from a clean state.
- The 10-minute status line in `~/Library/Logs/mboxd.log` says when nothing is playing.

## Mbox Driver 1.1.0

- **macOS volume control works.** The Mbox now has an output volume and mute, so the volume
  slider in Control Center, System Settings › Sound, the keyboard volume keys and Audio MIDI
  Setup all drive it. The level is applied in software (−64 dB…0 dB, 0 % = silence), ramped
  per buffer so moving the slider never clicks, and remembered across restarts.
- At 100 % volume the signal passes through bit-for-bit unchanged.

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
