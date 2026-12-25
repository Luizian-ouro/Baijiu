# SPDX-License-Identifier: LGPL-2.1-or-later
# The Kernel-Mode Driver Framework, called by scripts/build-kmdf.sh.
#
# O        where everything goes
# SRC      the sources of the framework, after the script has prepared them
# WINE     Wine's build directory
# WINESRC  Wine's sources
O ?= ../build/kmdf
SRC ?= $(O)/src
WINEBUILD = $(WINE)/tools/winebuild/winebuild
F = $(SRC)/framework

SOURCES := $(filter-out %/core/tracing.cpp %/core/tracingifrreplay.cpp %/object/dbgtrace.cpp, \
	$(shell find $(F)/ -name um -prune -o \( -name '*.c' -o -name '*.cpp' \) -print | sort))
HEADERS := $(wildcard compat/* compat/*/*) $(SRC)/prepared Makefile

# The code relies on what the Microsoft compiler does not optimize.
CXXFLAGS = -O2 -std=gnu++17 -fms-extensions -fpermissive -ffreestanding -fno-rtti -fno-exceptions \
	-fno-threadsafe-statics -fno-sized-deallocation -fno-strict-aliasing -fwrapv \
	-fno-delete-null-pointer-checks -fno-lifetime-dse -fno-isolate-erroneous-paths-dereference \
	-Werror=return-type -Wno-attributes -Wno-conversion-null -Wno-endif-labels -Wno-multichar \
	-Wno-invalid-offsetof -Wno-enum-compare -Wno-pointer-arith -Wno-write-strings
CPPFLAGS = -DNT_PROCESSOR_GROUPS -D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A000000 \
	-DFX_CORE_MODE=1 -DFX_CORE_KERNEL_MODE=1 -DFX_CORE_USER_MODE=2 \
	-D__WDF_MAJOR_VERSION=1 -D__WDF_MINOR_VERSION=33 -D__WDF_BUILD_NUMBER=22000 \
	-D__WDF_MAJOR_VERSION_STRING=01 -DWDF_EVERYTHING_ALWAYS_AVAILABLE \
	-include compat/compat.h -Icompat \
	$(addprefix -I$(F)/shared/inc/,primitives/common primitives/km private/common private/km) \
	-I$(F)/kmdf/inc/private \
	$(addprefix -I$(F)/shared/,object support core irphandlers irphandlers/pnp irphandlers/pnp/km \
		targets targets/usb irphandlers/io enhancedverif enhancedverif/km) \
	-I$(SRC)/publicinc/wdf/kmdf/1.33
LDFLAGS = -nostdlib -shared -s -Wl,--subsystem,native -Wl,--image-base,0x10000 \
	-Wl,--file-alignment,4096 -Wl,--section-alignment,4096 -Wl,--exclude-all-symbols \
	-Wl,--disable-auto-import -Wl,--disable-stdcall-fixup

x86_64_TARGET = x86_64-w64-mingw32
x86_64_WINEBUILD = -m64 -b x86_64-w64-mingw32
x86_64_ENTRY = DriverEntry
# Functions without a calling convention are __stdcall in drivers.  The compiler
# does not decorate their names then, so the import libraries have them without
# the size of the arguments.
i386_TARGET = i686-w64-mingw32
i386_WINEBUILD = -m32 -b i686-w64-mingw32
i386_CXXFLAGS = -mrtd
i386_ENTRY = _DriverEntry
i386_NAMES = s/^\( *[A-Za-z_][A-Za-z_0-9]*\)@[0-9]*/\1/

all: $(foreach a,x86_64 i386,$(O)/$(a)/wdf01000.sys)

# There are thousands of warnings about conversions that the Microsoft compiler
# accepts.  They are in the .log files, which are only shown after an error.
define rules
$(1)_OBJS := $$(patsubst $(SRC)/%,$(O)/$(1)/%.o,$$(SOURCES)) $(O)/$(1)/support.o $(O)/$(1)/trace.o
$(1)_LIBS := $(foreach l,wdfldr ntoskrnl hal,$(O)/$(1)/lib$(l).a)
$(1)_CXX = $$($(1)_TARGET)-g++ $$(CXXFLAGS) $$($(1)_CXXFLAGS) $$(CPPFLAGS) -isystem /usr/$$($(1)_TARGET)/include/ddk

$(O)/$(1)/wdf01000.sys: $$($(1)_OBJS) $$($(1)_LIBS)
	@echo "  LINK    $(1)/wdf01000.sys"
	@$$($(1)_TARGET)-g++ $$(LDFLAGS) -Wl,--entry,$$($(1)_ENTRY) -o $$@.tmp $$^ -lgcc
	@$$(WINEBUILD) --builtin $$@.tmp
	@mv $$@.tmp $$@
# the names of the directories contain the version of the sources
$(O)/$(1)/framework/%.o: $(F)/% $$(HEADERS)
	@echo "  CXX     $(1)/$$(*F)"
	@mkdir -p $$(@D)
	@$$($(1)_CXX) -c -o $$@ -xc++ $$< 2> $$@.log || { cat $$@.log; exit 1; }
$(O)/$(1)/%.o: compat/%.cpp $$(HEADERS)
	@echo "  CXX     $(1)/$$(*F).cpp"
	@mkdir -p $$(@D)
	@$$($(1)_CXX) -c -o $$@ $$< 2> $$@.log || { cat $$@.log; exit 1; }

# import libraries of everything that a module exports, also of what its spec
# file marks as private
$(O)/$(1)/libntoskrnl.a: DLL = ntoskrnl.exe
$(O)/$(1)/libhal.a: DLL = hal.dll
$(O)/$(1)/libwdfldr.a: DLL = wdfldr.sys
$(O)/$(1)/libntoskrnl.a: $(WINESRC)/dlls/ntoskrnl.exe/ntoskrnl.exe.spec
$(O)/$(1)/libhal.a: $(WINESRC)/dlls/hal/hal.spec
$(O)/$(1)/libwdfldr.a: $(WINESRC)/dlls/wdfldr.sys/wdfldr.sys.spec
$$($(1)_LIBS): Makefile
	@echo "  LIB     $(1)/$$(@F)"
	@mkdir -p $$(@D)
	@$$(WINEBUILD) $$($(1)_WINEBUILD) --def -E $$(filter %.spec,$$^) -F $$(DLL) -o $$@.def
	@sed -i 's/ PRIVATE$$$$//;s/ PRIVATE / /;$$($(1)_NAMES)' $$@.def
	@$$($(1)_TARGET)-dlltool -k -d $$@.def -l $$@ -D $$(DLL)
endef
$(foreach a,x86_64 i386,$(eval $(call rules,$(a))))

.PHONY: all
