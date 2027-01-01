# SPDX-License-Identifier: LGPL-2.1-or-later
# bju is the command; lsw is kept as a link to it for the module's loader and
# for scripts that still say lsw.
CFLAGS ?= -O2 -g
O ?= ../build/tools
LSW_ROOT ?= /opt/lsw/current
LSW_VERSION ?= $(shell git describe --always --dirty --tags 2>/dev/null || echo unknown)

all: $(O)/bju $(O)/bju-net $(O)/bju-session $(O)/lsw $(O)/lsw-net $(O)/lsw-session

$(O)/bju: lsw.c anticheat.c nvidia.c steam.c winsetup.c winsource.c winpe.c winregistry.c winimage.c iso.c wim.c decompress.c \
		session.c lsw.h lsw-net-dns.h steam-games.h winfiles.h winsetup.h winimage.h ../include/uapi/lsw.h
	mkdir -p $(O)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $(LDFLAGS) \
		-DLSW_ROOT='"$(LSW_ROOT)"' -DLSW_VERSION='"$(LSW_VERSION)"' -o $@ $(filter %.c,$^)

$(O)/bju-session: lsw-session.c session.c lsw.h
	mkdir -p $(O)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $(LDFLAGS) \
		-DLSW_ROOT='"$(LSW_ROOT)"' -o $@ $(filter %.c,$^)

$(O)/bju-net: lsw-net.c capture.c divert.c lsw-net.h lsw-net-dns.h capture.h lsw.h
	mkdir -p $(O)
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra $(LDFLAGS) -o $@ $(filter %.c,$^)

$(O)/lsw: $(O)/bju
	ln -sfn bju $@

$(O)/lsw-session: $(O)/bju-session
	ln -sfn bju-session $@

$(O)/lsw-net: $(O)/bju-net
	ln -sfn bju-net $@

.PHONY: all
