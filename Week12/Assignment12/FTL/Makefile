# Assignment 12 build
#   bin/emmcsim.so        nbdkit plugin: the eMMC model, with your src/emmcsim/gc.c (Level 1)
#   bin/emmcctl           stat, health, blocks, timing, reset for a running emmcsim
#   bin/ftlcheck          Level 1: writes, trims and reads back, checks every 4 KB
#   bin/cachebench        Level 2: the cache workload on your src/apps/cachestore.c
#   bin/cachebench_inplace  Level 2: the same workload on the in-place baseline
#   bin/tvmaintd          Level 3: the maintenance service with your src/apps/maintpolicy.c
#   bin/uiburst, bin/epgwriter, bin/otawriter   Level 3: what the TV does during the day
CC     ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=gnu11 -fno-omit-frame-pointer -pthread
EMMC    = src/emmcsim/emmcsim.c src/emmcsim/model.c src/emmcsim/store.c src/emmcsim/ftl.c src/emmcsim/gc.c src/emmcsim/dftl.c
BINS    = bin/emmcsim.so bin/emmcctl bin/ftlcheck bin/cachebench bin/cachebench_inplace bin/tvmaintd \
          bin/uiburst bin/epgwriter bin/otawriter

all: $(BINS)

bin/emmcsim.so: $(EMMC) src/emmcsim/emmc.h | bin
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(EMMC)

bin/emmcctl: src/emmcsim/emmcctl.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin/ftlcheck: src/apps/ftlcheck.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin/cachebench: src/apps/cachebench.c src/apps/cachestore.c src/apps/cachestore.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/cachebench.c src/apps/cachestore.c

bin/cachebench_inplace: src/apps/cachebench.c src/apps/cachestore_inplace.c src/apps/cachestore.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/cachebench.c src/apps/cachestore_inplace.c

bin/tvmaintd: src/apps/tvmaintd.c src/apps/maintpolicy.c src/apps/maintpolicy.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/tvmaintd.c src/apps/maintpolicy.c

bin/%: src/apps/%.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin:
	mkdir -p bin logs

clean:
	rm -rf bin

.PHONY: all clean
