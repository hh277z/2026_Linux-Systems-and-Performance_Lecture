# Week 13 lab build
#   bin/emmcsim.so   nbdkit plugin: the eMMC model (same as Week 12)
#   bin/emmcctl      stat, health, reset, powercut for a running emmcsim
#   bin/savetest     exercise 2: save settings.json with one of four patterns, check after a power cut
#   bin/sqread       exercise 3: cold random 4 KiB reads over a mounted image
CC     ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=gnu11 -fno-omit-frame-pointer -pthread
EMMC    = src/emmcsim/emmcsim.c src/emmcsim/model.c src/emmcsim/store.c src/emmcsim/ftl.c src/emmcsim/gc.c src/emmcsim/dftl.c

all: bin/emmcsim.so bin/emmcctl bin/savetest bin/sqread

bin/emmcsim.so: $(EMMC) src/emmcsim/emmc.h | bin
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(EMMC)

bin/emmcctl: src/emmcsim/emmcctl.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin/savetest: src/apps/savetest.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin/sqread: src/apps/sqread.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin:
	mkdir -p bin logs

clean:
	rm -rf bin

.PHONY: all clean
