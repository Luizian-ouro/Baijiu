# SPDX-License-Identifier: GPL-2.0-only
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-missing-field-initializers
O ?= ../../build/tests

all: $(O)/usb_device

$(O):
	mkdir -p $@

$(O)/usb_device: device.c device.h | $(O)
	$(CC) $(CFLAGS) -o $@ $<
.PHONY: all
