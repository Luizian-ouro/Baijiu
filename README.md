# LSW - Linux Subsystem for Windows

Run Windows executables and DLLs on Linux as if they were native programs:

```
$ ./setup.exe
$ ./tool.exe --help | grep output
$ ./library.dll ExportedFunction arguments
```

LSW is WSL turned around. A kernel module, `lsw.ko`, gives Windows code the kernel
services it expects, underneath the Windows user space that Valve's Proton
provides. Direct3D 8 to 12 are translated to Vulkan.

* i386 and x86-64 programs, reporting to be the Windows version you choose, from
  Windows 7 to 11
* `.exe` files are executable files: from a shell, from scripts, from other
  programs, by double click
* events, mutexes, semaphores, waits and I/O completion ports are in the kernel,
  and mostly not even there: when nobody has to wait, they are one atomic
  instruction in shared memory
* NT system calls that programs make themselves go straight to the implementation,
  without a signal or a seccomp filter
* everything goes on working, as in Proton, on kernels where the module is not loaded

**This is new software.** Read [docs/STATUS.md](docs/STATUS.md) for what has been
tested and what has not, before relying on it. It runs what Proton runs; it does not
make programs work that Proton cannot run, such as kernel drivers and the anti-cheat
systems that need them.

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) explains how it works,
[docs/BENCHMARKS.md](docs/BENCHMARKS.md) what it gains.

## Requirements

* x86-64, Linux 6.8 or later with `CONFIG_FTRACE` and kernel headers. Secure Boot
  needs the module to be signed, which DKMS does if it has been set up to.
* a Vulkan 1.3 driver for Direct3D
* to build: gcc, mingw-w64 for both architectures, meson, ninja, glslang, flex,
  bison, autoconf, and the development files Wine needs. On Ubuntu 24.04:

```
sudo apt install build-essential dkms linux-headers-$(uname -r) flex bison autoconf \
  gcc-mingw-w64 g++-mingw-w64 meson ninja-build glslang-tools git curl \
  libx11-dev libxext-dev libxrandr-dev libxi-dev libxcursor-dev libxfixes-dev \
  libxinerama-dev libxcomposite-dev libxxf86vm-dev libwayland-dev libxkbcommon-dev \
  libvulkan-dev libgl-dev libegl-dev libfreetype-dev libfontconfig-dev libpulse-dev \
  libasound2-dev libgnutls28-dev libdbus-1-dev libudev-dev libusb-1.0-0-dev libsdl2-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libcups2-dev libunwind-dev
```

## Installing

```
make fetch           # Wine, DXVK and vkd3d-proton, at fixed versions
make                 # takes about an hour
sudo make install    # to /opt/lsw, /usr/bin/lsw and DKMS
lsw status
```

`sudo make uninstall` removes it.

## Using it

Run programs directly, or with `lsw`:

```
lsw program.exe arguments     the same as ./program.exe arguments
lsw wine winecfg              Wine's own tools: winecfg, regedit, msiexec, wineboot ...
lsw status                    what is installed, and whether it is in use
lsw kill                      end all Windows programs in the prefix
```

Programs find their `C:` drive in `~/.local/share/lsw/prefix`, or where `LSW_PREFIX`
says. These variables turn things off when looking for the cause of a problem:

| | |
|---|---|
| `LSW_DISABLE=1` | do not use the module |
| `LSW_WINED3D=1` | Direct3D on OpenGL (Wine's) instead of Vulkan |
| `WINEDEBUG=...`, `DXVK_LOG_LEVEL=...`, `VKD3D_DEBUG=...` | as in Wine, DXVK and vkd3d-proton |

## Testing

`make check` runs the module's and the Windows tests in a virtual machine, so that a
bug cannot take the host down. `tests/wine/run.sh` runs Wine's conformance tests with
LSW and with the stock ntsync driver and compares the results.

## Security

`/dev/lsw` is, like `/dev/ntsync`, open to all users. Windows programs are not
sandboxed: they run with the rights of the user who starts them, and `Z:` is the whole
file system. With the module loaded, *executing* an untrusted `.exe` is as easy, and as
dangerous, as executing an untrusted ELF file.

## License

The kernel module is GPL-2.0. The launcher, scripts, tests and Wine patches are
LGPL-2.1-or-later, like Wine. DXVK is under the zlib license, vkd3d-proton under
LGPL-2.1.
