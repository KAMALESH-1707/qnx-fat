# QNX-FAT build.
#
# Target (QNX SDP 8.0):     source ~/qnx800/qnxsdp-env.sh && make
#   make VARIANT=gcc_ntoaarch64le     # e.g. Raspberry Pi 4 instead of QEMU x86_64
#   make EXTRA=-DFAT_NO_TRACE         # compile out the TraceEvent() markers
#
# Linux emulation harness (NOT QNX; for testing the logic without a target):
#   make sim && make sim-test
VARIANT ?= gcc_ntox86_64
QCC     ?= qcc
CFLAGS  ?= -Wall -O2
EXTRA   ?=
PROGS   := fatio fatctl logicd fatrun loadgen supervisor
HDRS    := src/common/fat_proto.h

all: $(addprefix build/,$(PROGS))

build build-sim:
	mkdir -p $@

build/%: src/%.c $(HDRS) | build
	$(QCC) -V$(VARIANT) $(CFLAGS) $(EXTRA) -Isrc/common -o $@ $<

# ---- Linux emulation harness ------------------------------------------------
SIMCC    ?= gcc
SIMFLAGS := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 -Isim/include -Isrc/common -pthread

build-sim/qnx_sim.o: sim/qnx_sim.c $(wildcard sim/include/*.h sim/include/sys/*.h) | build-sim
	$(SIMCC) $(SIMFLAGS) -c -o $@ $<

build-sim/%: src/%.c $(HDRS) build-sim/qnx_sim.o | build-sim
	$(SIMCC) $(SIMFLAGS) -o $@ $< build-sim/qnx_sim.o

sim: $(addprefix build-sim/,$(PROGS))

sim-test: sim
	sh tests/sim_e2e.sh

clean:
	rm -rf build build-sim

.PHONY: all sim sim-test clean
