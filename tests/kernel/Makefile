# SPDX-License-Identifier: GPL-2.0-only
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wno-unused-function -pthread
O ?= ../../build/tests

all: $(O)/lsw_test $(O)/lsw_call_test $(O)/ntsync_test $(O)/lsw_bench $(O)/lsw_fuzz $(O)/lsw_hw_test

$(O):
	mkdir -p $@

$(O)/lsw_test: lsw_test.c ../../lib/lsw_client.h ../../lib/lsw_fast.h ../../include/uapi/lsw.h | $(O)
	$(CC) $(CFLAGS) -o $@ $<

$(O)/lsw_call_test: lsw_call_test.c ../../lib/lsw_client.h ../../lib/lsw_fast.h ../../include/uapi/lsw.h | $(O)
	$(CC) $(CFLAGS) -o $@ $<

$(O)/lsw_bench: lsw_bench.c ../../lib/lsw_client.h ../../lib/lsw_fast.h ../../include/uapi/lsw.h | $(O)
	$(CC) $(CFLAGS) -o $@ $<

$(O)/lsw_fuzz: lsw_fuzz.c ../../lib/lsw_client.h ../../lib/lsw_fast.h ../../include/uapi/lsw.h | $(O)
	$(CC) $(CFLAGS) -o $@ $<

$(O)/lsw_hw_test: lsw_hw_test.c ../../include/uapi/lsw_hw.h | $(O)
	$(CC) $(CFLAGS) -o $@ $<

# The unmodified selftest of the mainline ntsync driver.  It has a data race the
# compiler may exploit when optimizing (a plain counter protected only by the
# ioctls under test), so build it the way kselftest does.
$(O)/ntsync_test: upstream/ntsync.c | $(O)
	$(CC) -O0 -g -w -pthread -Iupstream -o $@ $<

.PHONY: all
