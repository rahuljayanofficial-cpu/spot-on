# Spot On: build for QNX 8.0 (x86_64 target, e.g. QEMU) with qcc from QNX SDP 8.0.
# Open the SDP environment first (qnxsdp-env.bat on Windows, source qnxsdp-env.sh on Linux),
# then run: make
CC      = qcc
VARIANT = gcc_ntox86_64
CFLAGS  = -V$(VARIANT) -O2 -Wall -std=gnu11
LDLIBS  = -lm
OUT     = build

PROGS = $(OUT)/spoton-gate $(OUT)/spoton-tracker $(OUT)/spoton-world $(OUT)/spoton-score $(OUT)/spoton-rogue \
        $(OUT)/spoton-super $(OUT)/spoton-view

all: $(PROGS)

$(OUT)/spoton-gate: src/gate.c src/spoton.h
	$(CC) $(CFLAGS) -o $@ src/gate.c $(LDLIBS)

$(OUT)/spoton-tracker: src/tracker.c src/eye.c src/eye.h src/spoton.h
	$(CC) $(CFLAGS) -o $@ src/tracker.c src/eye.c $(LDLIBS)

$(OUT)/spoton-world: src/world.c src/eye.c src/eye.h src/spoton.h
	$(CC) $(CFLAGS) -o $@ src/world.c src/eye.c $(LDLIBS)

$(OUT)/spoton-score: src/score.c src/eye.c src/eye.h src/spoton.h
	$(CC) $(CFLAGS) -o $@ src/score.c src/eye.c $(LDLIBS)

$(OUT)/spoton-rogue: src/rogue.c src/spoton.h
	$(CC) $(CFLAGS) -o $@ src/rogue.c $(LDLIBS)

$(OUT)/spoton-super: src/super.c src/spoton.h
	$(CC) $(CFLAGS) -o $@ src/super.c $(LDLIBS)

$(OUT)/spoton-view: src/view.c src/spoton.h
	$(CC) $(CFLAGS) -o $@ src/view.c $(LDLIBS) -lsocket

clean:
	-rm -f $(PROGS)

.PHONY: all clean
