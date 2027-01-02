# SPDX-License-Identifier: LGPL-2.1-or-later
# make fetch      check out Wine, DXVK, vkd3d-proton and KMDF into src/ (needs network)
# make            build the module, the launcher and all of the user space
# make install    install everything (as root)
# make check      run the tests in a virtual machine, on the installed kernel $(KVER)
KVER ?= $(shell uname -r)
export KVER
# the Windows suite in QEMU: WIN_TESTS limits the names, WIN_TIMEOUT the window
WIN_TESTS ?=
WIN_TIMEOUT ?= 1800
# emulator RAM; 4 GiB is enough for the kernel tests, while the Windows suite
# makes a private prefix (~1.3 GiB) next to the main one for the Wayland
# clipboard test, so CI raises this with QEMU_MEM=8G
QEMU_MEM ?= 4G

all: module tools wine d3d kmdf

fetch:
	scripts/fetch-sources.sh
module:
	scripts/build-module.sh $(KVER)
tools:
	$(MAKE) -C tools
wine:
	scripts/build-wine.sh
d3d: wine
	scripts/build-d3d.sh
kmdf: wine
	scripts/build-kmdf.sh
install:
	scripts/install-user.sh
	scripts/install-module.sh
uninstall:
	scripts/uninstall.sh

test-programs:
	$(MAKE) -C tests/kernel
	$(MAKE) -C tests/usb
	$(MAKE) -C tests/win
check: module tools test-programs
	tests/launcher.sh
	tests/cli.sh
	tests/session.sh
	tests/usb/spin.sh
	tests/path.sh
	tests/signing-roots.sh
	tests/winimage.sh
	tests/winsetup.sh
	tests/qemu/run.sh -k $(KVER) -m $(QEMU_MEM) -- tests/kernel/run.sh
	QEMU_ARGS="-machine q35 -device intel-iommu" \
		tests/qemu/run.sh -k $(KVER) -m $(QEMU_MEM) -- tests/kernel/run.sh
	tests/qemu/run.sh -k $(KVER) -m $(QEMU_MEM) -t $(WIN_TIMEOUT) -- tests/win/run.sh $(WIN_TESTS)

.PHONY: all fetch module tools wine d3d kmdf install uninstall test-programs check
