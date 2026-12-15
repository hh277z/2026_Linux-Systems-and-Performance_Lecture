# Assignment 14 build
#   bin/emmcsim.so       nbdkit plugin: the eMMC model with your host queue policy src/emmcsim/hostq.c (Level 2)
#   bin/emmcsim_fifo.so  the same model with the FIFO policy src/emmcsim/hostq_fifo.c (baseline)
#   bin/emmcctl          stat, reset, powercut for a running emmcsim
#   bin/hqsim            Level 2: your hostq.c against a simulated device (no emmcsim, no kernel)
#   bin/hqsim_fifo       the same with the FIFO policy
#   bin/uiotest          Level 1: checks src/apps/uio.c against the rules of uio.h
#   bin/uiobench         Level 1: random reads or writes through src/apps/uio.c
#   bin/dlsave           Level 3: the downloader with your src/apps/dlstore.c
#   bin/dlsave_base      the same with src/apps/dlstore_base.c (buffered writes, baseline)
#   bin/appread          Level 3: the app that keeps reading its files
CC     ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=gnu11 -fno-omit-frame-pointer -pthread
EMMC    = src/emmcsim/emmcsim.c src/emmcsim/model.c src/emmcsim/store.c \
          src/emmcsim/ftl.c src/emmcsim/gc.c src/emmcsim/dftl.c
EHDR    = src/emmcsim/emmc.h src/emmcsim/hostq.h
BINS    = bin/emmcsim.so bin/emmcsim_fifo.so bin/emmcctl bin/hqsim bin/hqsim_fifo bin/uiotest bin/uiobench \
          bin/dlsave bin/dlsave_base bin/appread

all: logs $(BINS)

bin/emmcsim.so: $(EMMC) src/emmcsim/hostq.c $(EHDR) | bin
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(EMMC) src/emmcsim/hostq.c

bin/emmcsim_fifo.so: $(EMMC) src/emmcsim/hostq_fifo.c $(EHDR) | bin
	$(CC) $(CFLAGS) -fPIC -shared -o $@ $(EMMC) src/emmcsim/hostq_fifo.c

bin/emmcctl: src/emmcsim/emmcctl.c | bin
	$(CC) $(CFLAGS) -o $@ $<

bin/hqsim: src/apps/hqsim.c src/emmcsim/hostq.c src/emmcsim/hostq.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/hqsim.c src/emmcsim/hostq.c

bin/hqsim_fifo: src/apps/hqsim.c src/emmcsim/hostq_fifo.c src/emmcsim/hostq.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/hqsim.c src/emmcsim/hostq_fifo.c

bin/uiotest: src/apps/uiotest.c src/apps/uio.c src/apps/uio.h src/apps/common.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/uiotest.c src/apps/uio.c -luring

bin/uiobench: src/apps/uiobench.c src/apps/uio.c src/apps/uio.h src/apps/common.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/uiobench.c src/apps/uio.c -luring

bin/dlsave: src/apps/dlsave.c src/apps/dlstore.c src/apps/uio.c src/apps/dlstore.h src/apps/uio.h src/apps/common.h src/common/crc32.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/dlsave.c src/apps/dlstore.c src/apps/uio.c -luring

bin/dlsave_base: src/apps/dlsave.c src/apps/dlstore_base.c src/apps/dlstore.h src/apps/common.h src/common/crc32.h | bin
	$(CC) $(CFLAGS) -o $@ src/apps/dlsave.c src/apps/dlstore_base.c

bin/appread: src/apps/appread.c src/apps/common.h | bin
	$(CC) $(CFLAGS) -o $@ $<

bin logs:
	mkdir -p $@

clean:
	rm -rf bin

.PHONY: all clean
