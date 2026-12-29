# SPDX-License-Identifier: GPL-2.0-only
CFLAGS ?= -O2 -g
CFLAGS += -Wall -Wextra -Wno-missing-field-initializers
O ?= ../../build/tests

all: $(O)/usb_device $(O)/libusb-1.0.so.0

$(O):
	mkdir -p $@

$(O)/usb_device: device.c device.h | $(O)
	$(CC) $(CFLAGS) -o $@ $<

# for machines without vhci-hcd, only when the headers of libusb are there
$(O)/libusb-1.0.so.0: libusb.c | $(O)
	if [ -e /usr/include/libusb-1.0/libusb.h ]; then \
		$(CC) $(CFLAGS) -shared -fPIC -fvisibility=hidden -Wl,-soname,libusb-1.0.so.0 -o $@ $< -ldl -lpthread; fi

.PHONY: all
