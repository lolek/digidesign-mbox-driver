# Digidesign Mbox driver for modern macOS

**Bring the original Digidesign Mbox (2002) back to life on Apple Silicon and current macOS.**
Free, open source, no kernel extensions, no security changes - just a double-click installer.

<p align="center">
  <img src="docs/images/mbox-front-back.jpg" width="640" alt="Digidesign Mbox, front and back">
</p>

**Website:** [help.lolek.cz](https://help.lolek.cz) · [Česky ↓](README.cs.md)

---

Digidesign's first USB interface was the gateway to Pro Tools LE for a whole generation of
home studios. Official support ended in the Mac OS X 10.4/10.5 era, and on every Mac since
the hardware has been a paperweight. This project gives it a new driver: the Mbox shows up in
**System Settings › Sound**, **Audio MIDI Setup** and any audio app - Logic Pro, Ableton Live,
Audacity, Adobe Audition, GarageBand, Reaper, your browser, Music.

| | |
|---|---|
| **Supported device** | Digidesign **Mbox, 1st generation** (silver/grey, USB 1.1, USB ID `0dba:1000`) |
| **Not supported** | Mbox 2, Mbox 2 Pro/Mini/Micro, Mbox 3rd gen (different hardware) |
| **Channels** | 2 inputs, 2 outputs |
| **Format** | 24-bit, **48 kHz** (the only rate this hardware supports) |
| **macOS** | 12 Monterey or later - Apple Silicon and Intel (universal build) |
| **Tested on** | Mac mini M2 Pro, macOS 27.2.1 |

## Install (no Terminal needed)

1. Download **`MboxDriver-x.y.z.pkg`** from the [latest release](../../releases/latest).
2. Double-click it. Because the installer is not signed with a paid Apple Developer
   certificate, macOS stops it the first time:
   - open **System Settings › Privacy & Security**, scroll down and click **Open Anyway**
     next to the message about `MboxDriver…pkg`, then confirm.
3. Follow the installer. It asks for your administrator password once and restarts the
   macOS audio service (sound stops for a second).
4. Plug in the Mbox - the **USB** light comes on.
5. Pick **Mbox** in System Settings › Sound or in your app, and set the app to **48 kHz**.

The driver starts automatically at every login and copes with the Mbox being unplugged and
plugged back in at any time.

## Using the Mbox

Everything on the front panel is analog and works as it always did:

- **Microphone:** use an **XLR** cable and set *Source* to **mic**. A ¼" jack plugged into the
  same combo socket goes to the *line/inst* stage instead - with a jack cable a dynamic mic
  is almost silent in *mic* mode and only shows up in *inst*.
- **48V** phantom power is for condenser mics only; leave it off for dynamic mics.
- **Guitar / bass:** ¼" jack, *Source* **inst**. Keyboards, mixers: *Source* **line**.
- **Mix** knob: blends what you hear between *input* (zero-latency direct monitoring, no
  computer involved) and *playback* (audio from the Mac). Use it instead of software
  monitoring while recording.
- **Volume:** the volume slider in Control Center and System Settings › Sound, the keyboard
  volume keys and mute all work with the Mbox (since 1.1.0). The level is applied in software
  and remembered across restarts; at 100 % the signal is untouched. The front-panel knobs
  still set the analog levels as before.
- **Inserts** must be left empty unless you use a TRS insert cable - anything plugged in
  breaks the signal path.

## Uninstall

Open **Applications › Utilities › Uninstall Mbox Driver** and confirm. Done.

## How it works

```
 Your app ─► Core Audio (coreaudiod) ─► Mbox.driver ──┐   shared memory
                                     (AudioServerPlugIn)   ring buffers
                                                       └─► mboxd ─► libusb ─► USB ─► Mbox
                                                      (user-space engine, starts at login)
```

- **`Mbox.driver`** - a Core Audio *AudioServerPlugIn* that publishes the Mbox as a normal
  2-in/2-out device. It contains no USB code; it exchanges audio with the engine through
  lock-free ring buffers in shared memory.
- **`mboxd`** - a small background engine that owns the USB device: it streams isochronous
  audio (24-bit big-endian, 1 ms packets) in both directions, runs its threads with
  real-time priority, waits for the Mbox to appear and recovers when it is unplugged.
- **No kernel extension, no DriverKit, no SIP or "Reduced Security" change.** Everything runs
  in user space.

### Glitch-free clock handling

The Mbox runs on its own crystal and the Mac on another. Left alone, the tiny difference
(typically tens of ppm) slowly drains or overfills the buffers until the driver has to skip -
a click every few minutes. `mboxd` avoids that completely:

1. It measures the Mbox's real sample rate exactly, by counting the frames the device delivers
   per 1 ms USB frame (no timing jitter involved).
2. It resamples both directions by that tiny ratio with a 64-tap Kaiser-windowed sinc
   interpolator (flat within ±0.003 dB to 21 kHz at every phase).
3. A slow, dead-banded controller keeps the buffers centred, changing the ratio only in smooth
   ramps - never wobbling.

The engine ships with a simulation (`tests/`) that runs the real engine code against a model of
the Mbox and Core Audio. Over every combination of Mbox clock error (0 to ±500 ppm),
USB-vs-Mac clock offset (up to ±100 ppm) and IO buffer size (128-2048 frames) it reports **no
dropouts, no discontinuities, no under- or overruns**, also in one-hour runs, with
**SINAD of 86-120 dB** on test tones up to 18 kHz.

## Troubleshooting

**The Mbox does not appear in my app.** Quit and reopen the app (apps only look for new devices
at launch). Make sure the Mbox's USB light is on. Check the engine log:
`~/Library/Logs/mboxd.log` (Finder › Go › Go to Folder… › `~/Library/Logs`). It should say
`Mbox connected, streaming 2 in / 2 out @ 48 kHz`.

**My app says the sample rate is unsupported.** Set the project/app to 48 kHz.

**Silence when recording a microphone.** See *Using the Mbox* above - XLR cable and *Source:
mic*, and turn up *Gain*.

**I hear clicks.** Please open an issue and attach `~/Library/Logs/mboxd.log`; the engine logs
every stall or re-sync with its cause.

**Diagnostics.** The installer also contains `mboxctl`, a command-line test tool (device info,
test tone, record/play WAV, loopback). Stop the engine first:

```bash
launchctl bootout gui/$(id -u)/cz.lolek.mboxd
"/Library/Application Support/MboxDriver/mboxctl" info
launchctl bootstrap gui/$(id -u) /Library/LaunchAgents/cz.lolek.mboxd.plist   # start it again
```

## Building from source

Requires the Xcode Command Line Tools (`xcode-select --install`).

```bash
bash packaging/build_pkg.sh      # downloads & builds libusb, builds everything, writes dist/*.pkg
./install-from-source.sh         # same, then installs the package
cd tests && make test            # engine simulation (also runs on Linux)
```

Every push is built by GitHub Actions; pushing a `v*` tag publishes a release with the `.pkg`.

## Credits

- USB protocol knowledge from the Linux `snd-usb-audio` driver (Clemens Ladisch, Damien Zammit).
- Core Audio plug-in and ring buffer adapted from the
  [Eleven Rack Driver](https://github.com/Matt-Housley/eleven-rack-driver) by Matt Housley (MIT).
- USB access via [libusb](https://libusb.info) (LGPL-2.1).

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for details.

## License

[MIT](LICENSE). Digidesign, Mbox, Pro Tools and Avid are trademarks of Avid Technology, Inc.
This is an independent project, not affiliated with or endorsed by Avid. Use at your own risk.
