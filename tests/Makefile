# Clock-drift / buffering simulation of the USB engine (runs on macOS and Linux).
#   make test            # all drift x buffer-size combinations, 60 s each
#   CAPPM=40 make test   # also simulate a USB-frame-clock vs Mac-clock offset
CFLAGS ?= -O2 -w
LIBS := $(shell pkg-config --cflags --libs libusb-1.0) -lm
ifeq ($(shell uname),Linux)
LIBS += -lrt
endif

drift_sim: drift_sim.c ../src/engine/mboxd.c ../src/engine/MBAudioRing.h
	$(CC) $(CFLAGS) -o $@ drift_sim.c $(LIBS)

test: drift_sim
	./drift_sim

.PHONY: test
