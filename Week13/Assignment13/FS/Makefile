# Assignment 13 build
#   bin/emmcsim.so   nbdkit plugin: the eMMC model (same as the Week 13 lab)
#   bin/emmcctl      stat, reset, powercut for a running emmcsim
#   bin/jtest        Level 1: commits transactions with your src/apps/jlog.c, checks after a power cut
#   bin/savebench    Level 2: settings saves and a log with your src/apps/savelib.c, checks after a power cut
#   bin/replay       Level 3: replays a launch trace over the mounted images, cold cache
CC     ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=gnu11 -fno-omit-frame-pointer -pthread
EMMC    = src/emmcsim/emmcsim.c src/emmcsim/model.c src/emmcsim/store.c src/emmcsim/ftl.c src/emmcsim/gc.c src/emmcsim/dftl.c
BINS    = bin/emmcsim.so bin/emmcctl bin/jtest bin/savebench bin/replay

all: $(BINS)

bin/emmcsim.so: $(EMMC) src/emmcsim/emmc.h | bin
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(EMMC)

bin/emmcctl: src/emmcsim/emmcctl.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin/jtest: src/apps/jtest.c src/apps/jlog.c src/apps/jlog.h src/common/crc32.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/jtest.c src/apps/jlog.c

bin/savebench: src/apps/savebench.c src/apps/savelib.c src/apps/savelib.h src/common/crc32.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/savebench.c src/apps/savelib.c

bin/replay: src/apps/replay.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin:
	mkdir -p bin logs

clean:
	rm -rf bin

.PHONY: all clean
