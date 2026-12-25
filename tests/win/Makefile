# SPDX-License-Identifier: LGPL-2.1-or-later
# Windows test programs, cross-compiled for i386 and x86-64.
O ?= ../../build/win
CFLAGS = -O2 -Wall -Wno-format-zero-length -static-libgcc
CONSOLE = console sync iocp syscalls bench args win7 d3d11 d3d12
TARGETS = $(foreach a,32 64,$(CONSOLE:%=$(O)/%$(a).exe) $(O)/testdll$(a).dll)

CC32 = i686-w64-mingw32-gcc
CC64 = x86_64-w64-mingw32-gcc
LIBS = -lole32 -luuid -lshell32 -lws2_32
d3d11_LIBS = -ld3d11 -ldxgi -ld3dcompiler_47
d3d12_LIBS = -ld3d12 -ldxgi -ld3dcompiler_47

all: $(TARGETS)

$(O):
	mkdir -p $@

$(O)/win7%.exe: win7.c wintest.h | $(O)
	$(CC$*) $(CFLAGS) -Wl,--subsystem,console:6.1 -Wl,--major-os-version,6,--minor-os-version,1 -s -o $@ $< $(LIBS)

$(O)/testdll%.dll: testdll.c | $(O)
	$(CC$*) $(CFLAGS) -shared -s -o $@ $< -Wl,--kill-at

define console
$(O)/$(1)$(2).exe: $(1).c wintest.h | $(O)
	$$(CC$(2)) $$(CFLAGS) -s -o $$@ $$< $$($(1)_LIBS) $$(LIBS)
endef
$(foreach p,$(filter-out win7,$(CONSOLE)),$(foreach a,32 64,$(eval $(call console,$(p),$(a)))))

.PHONY: all
