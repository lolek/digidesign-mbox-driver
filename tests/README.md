# Engine simulation

`drift_sim.c` compiles the real engine (`src/engine/mboxd.c`) together with a
model of the Mbox and of Core Audio, then streams full duplex audio without any
hardware:

- the Mbox crystal runs fast or slow by 0, +-30, +-100, +-500 ppm,
- Core Audio uses IO buffers of 128, 512, 1024 and 2048 frames with +-15 % jitter,
- optionally the USB frame clock differs from the Mac clock (`CAPPM=...`).

It counts re-anchors (dropouts), sample discontinuities on a 997 Hz test tone,
capture underruns and overruns. Every combination must report zero.

```
cd tests && make test && CAPPM=40 make test && CAPPM=-40 make test
```

Single run with audio dumps for spectral analysis (float32 mono raw files):

```
./drift_sim <ppm> <buffer> <seconds> <tone-Hz> out.raw in.raw
```
