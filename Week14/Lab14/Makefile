# Week 14 lab build
#   bin/emmcsim.so   nbdkit plugin: the eMMC model (same as Weeks 12 and 13)
#   bin/emmcctl      stat, reset, health for a running emmcsim
#   bin/ioprobe      exercise 3: the foreground app, one random 4 KiB read every 10 ms
#   bin/otad         exercise 3: the background OTA writer
#   bin/applaunch    exercise 4: an app start in three phases (load, init, log)
#   bin/frontui      exercise 5: the foreground UI, one frame every 16.7 ms
#   bin/svc          exercise 5: the background service
CC     ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=gnu11 -fno-omit-frame-pointer -pthread
EMMC    = src/emmcsim/emmcsim.c src/emmcsim/model.c src/emmcsim/store.c \
          src/emmcsim/ftl.c src/emmcsim/gc.c src/emmcsim/dftl.c
APPS    = bin/ioprobe bin/otad bin/applaunch bin/frontui bin/svc

all: logs bin/emmcsim.so bin/emmcctl $(APPS)

bin/emmcsim.so: $(EMMC) src/emmcsim/emmc.h | bin
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(EMMC)

bin/emmcctl: src/emmcsim/emmcctl.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin/%: src/apps/%.c src/apps/common.h | bin
	$(CC) $(CFLAGS) -o $@ $<

bin logs:
	mkdir -p $@

clean:
	rm -rf bin

.PHONY: all clean
