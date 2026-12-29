# SPDX-License-Identifier: LGPL-2.1-or-later
CFLAGS ?= -O2 -g
O ?= ../build/tools
LSW_ROOT ?= /opt/lsw
LSW_VERSION ?= $(shell git describe --always --dirty --tags 2>/dev/null || echo unknown)

all: $(O)/lsw $(O)/lsw-net $(O)/lsw-session

$(O)/lsw: lsw.c anticheat.c session.c lsw.h ../include/uapi/lsw.h
	mkdir -p $(O)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $(LDFLAGS) \
		-DLSW_ROOT='"$(LSW_ROOT)"' -DLSW_VERSION='"$(LSW_VERSION)"' -o $@ $(filter %.c,$^)

$(O)/lsw-session: lsw-session.c session.c lsw.h
	mkdir -p $(O)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $(LDFLAGS) \
		-DLSW_ROOT='"$(LSW_ROOT)"' -o $@ $(filter %.c,$^)

$(O)/lsw-net: lsw-net.c capture.c divert.c lsw-net.h capture.h lsw.h
	mkdir -p $(O)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $(LDFLAGS) -o $@ $(filter %.c,$^)

.PHONY: all
