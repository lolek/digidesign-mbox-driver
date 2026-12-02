# Third-party notices

## Eleven Rack Driver (MIT)

The Core Audio plug-in (`src/plugin/MboxAudioPlugin.cpp`) and the shared-memory
ring (`src/engine/MBAudioRing.h`) are adapted from the
[Eleven Rack Driver](https://github.com/Matt-Housley/eleven-rack-driver) by
Matt Housley, used under the MIT License. Full text: `licenses/ElevenRackDriver-MIT.txt`.

## libusb (LGPL-2.1-or-later)

The USB engine (`mboxd`) and the test tool (`mboxctl`) are statically linked
with [libusb](https://libusb.info) 1.0.30, which is licensed under the GNU Lesser
General Public License, version 2.1 or later. Full text: `licenses/libusb-LGPL-2.1.txt`.

- libusb source code: <https://github.com/libusb/libusb/releases/tag/v1.0.30>
  (built unmodified by `scripts/build-libusb.sh`).
- The complete source code of `mboxd` and `mboxctl` is in this repository, so
  you can relink them against a modified libusb: build libusb, then run
  `LIBUSB_PREFIX=/path/to/your/libusb bash packaging/build_pkg.sh`.

## Linux kernel (reference only)

The Mbox USB protocol (endpoints, sample format, clock and input-source
requests) was documented by the Linux `snd-usb-audio` driver - work by Clemens
Ladisch and Damien Zammit. No Linux code is included in this project; it was
used only as a technical reference, and the behaviour was verified on real
hardware.

## Trademarks

Digidesign, Mbox, Pro Tools and Avid are trademarks of Avid Technology, Inc.
This project is independent and is not affiliated with, sponsored or endorsed
by Avid. The product photos were taken by the author of this project.
