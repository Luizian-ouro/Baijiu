# LSW - Linux Subsystem for Windows

Run Windows executables and DLLs on Linux as if they were native programs:

```
$ ./setup.exe
$ ./tool.exe --help | grep output
$ ./library.dll ExportedFunction arguments
```

[![Two minutes of LSW: a race in SuperTuxKart, drawn by Direct3D 9 on Vulkan](docs/demo/poster.jpg)](docs/demo/lsw-demo.mp4)

*[A video of two minutes](docs/demo/lsw-demo.mp4): the module, programs, a driver, Direct3D 9, 11 and 12.
[How it was recorded](docs/demo/README.md)*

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
* what is left to `wineserver`, Wine's server process, is asked in one system call that
  returns with the answer, in place of four and two pipes
* NT system calls that programs make themselves go straight to the implementation,
  without a signal or a seccomp filter
* kernel drivers (`.sys`) that serve programs run in a process of their own, see below
* everything goes on working, as in Proton, on kernels where the module is not loaded

**This is new software.** Read [docs/STATUS.md](docs/STATUS.md) for what has been
tested and what has not, before relying on it. It is built on Proton and runs what
Proton runs; not every Windows program is among that.

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) explains how it works,
[docs/BENCHMARKS.md](docs/BENCHMARKS.md) what it gains, and
[docs/PARITY.md](docs/PARITY.md) lines its capabilities up with those of WSL, the
program it mirrors, and says which test pins each of them.

## Requirements

* x86-64, Linux 6.8 or later with `CONFIG_FTRACE` and kernel headers. Secure Boot
  needs the module to be signed, which DKMS does if it has been set up to.
* a Vulkan 1.3 driver for Direct3D
* fonts for Chinese, Japanese or Korean if programs need them, for example `fonts-noto-cjk`
* to build: gcc, mingw-w64 for both architectures, meson, ninja, glslang, flex,
  bison, autoconf, and the development files Wine needs. On Ubuntu 24.04:

```
sudo apt install build-essential dkms linux-headers-$(uname -r) flex bison autoconf \
  gcc-mingw-w64 g++-mingw-w64 meson ninja-build glslang-tools git curl python3 \
  libx11-dev libxext-dev libxrandr-dev libxi-dev libxcursor-dev libxfixes-dev \
  libxinerama-dev libxcomposite-dev libxdamage-dev libxxf86vm-dev libwayland-dev libxkbcommon-dev \
  libvulkan-dev libgl-dev libegl-dev libfreetype-dev libfontconfig-dev libpulse-dev \
  libasound2-dev libgnutls28-dev libdbus-1-dev libudev-dev libusb-1.0-0-dev libsdl2-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libcups2-dev libunwind-dev
```

## Installing

```
make fetch           # Wine, DXVK, vkd3d-proton and Microsoft's driver framework, at fixed versions,
                     # unpacked from tarballs whose SHA-256 is in scripts/versions.sh
make                 # takes about an hour
sudo make install    # to /opt/lsw/<version>, /usr/bin/lsw and DKMS
lsw status
```

Each version has a directory of its own, `/opt/lsw/<version>`, and `/opt/lsw/current` is a link to the
one in use; `/usr/bin/lsw` follows that link. An install that fails leaves the previous version live.
`lsw update` builds the pinned version into a staging directory, moves it into place, runs `wineboot -u`
in the prefixes that no session is using, and removes the version that nothing uses any more;
`lsw update --check` says whether what is installed is what the sources pin, `lsw update --version <v>`
switches to another version that is installed. `sudo make uninstall` removes all of them.

## Using it

Run programs directly, or with `lsw`:

```
lsw program.exe arguments     the same as ./program.exe arguments
lsw cmd                       a program that comes with Windows
lsw wine winecfg              Wine's own tools: winecfg, regedit, msiexec, wineboot ...
lsw status                    what is installed, and whether it is in use
lsw kill                      end all Windows programs in the prefix
```

Programs find their `C:` drive in a prefix: `~/.local/share/lsw/prefixes/default` at first, or
`~/.local/share/lsw/prefix` if that is where an older installation left it. There can be more than one,
as there can be more than one distribution in WSL:

```
lsw list                                the prefixes, and whether their session runs
lsw create work --winver 10             a new one, with Windows 10 in it
lsw default work                        the one that "lsw program.exe" uses
lsw export work work.tar.zst            a copy to another machine
lsw import work.tar.zst here            and back again
lsw remove work                         when it is not needed any more
lsw session start                       services and scheduled tasks stay up
lsw config list                         get and set: lsw config set net.allow_l2 false
lsw net status                          interfaces, routes, name servers, helpers
lsw mounts                              the drives, from both sides
lsw path --linux 'C:\windows'           the same file, named for the other side
lsw doctor                              what works and what does not
```

`LSW_PREFIX` and `WINEPREFIX` say which prefix a program runs in, whatever the default is.

The two sides see each other's programs: a Windows command prompt has `unix`, which runs a Linux
program and gives back its exit status (`unix -p` turns `Z:\path` into `/path`), and Windows
programs find the directories of Linux at the end of their `PATH`, as the `Z:` drive, unless
`lsw config set interop.append_linux_path false` says otherwise. `LSWENV=name,other/p` passes
variables of Linux on to Windows programs; with `/p` the value becomes a `Z:` path.

The network can be narrowed down: `lsw config set net.allow_l2 false` keeps the drivers of the
prefix from seeing the frames of the adapters, which are what protocol drivers, filters and
packet filters work on. Registering one fails with "access denied", and `lsw-net` refuses to make
or watch such an interface. Programs of the prefix keep their sockets, which is what Wine uses for
them anyway.

These variables turn things off when looking for the cause of a problem:

| | |
|---|---|
| `LSW_DISABLE=1` | do not use the module |
| `LSW_PIPES=1` | use the module, but not for requests to `wineserver` |
| `LSW_WINED3D=1` | Direct3D on OpenGL (Wine's) instead of Vulkan |
| `LSW_SESSION=0` | do not join the session of the prefix |
| `WINEDEBUG=...`, `DXVK_LOG_LEVEL=...`, `VKD3D_DEBUG=...` | as in Wine, DXVK and vkd3d-proton |

### Parts of Windows that are not included

Windows PowerShell has no free implementation. On its own, `powershell` runs only simple scripts, like those of setup
programs and batch files: files, registry, services, processes, archives, downloads. A script that needs more than that is
ignored as a whole; `WINEDEBUG=fixme+powershell` shows what it needs. PowerShell 7 has the same language and most of the
commands. Once it is installed in the prefix, `powershell` runs it, also for the scripts and setup programs that call it:

```
lsw msiexec /i PowerShell-7.4.6-win-x64.msi /qn      # from https://github.com/PowerShell/PowerShell/releases
```

Some programs need libraries that Windows has always had but that only Microsoft may give away: the runtime of Visual
Basic 6 (`msvbvm60.dll`) and the first MFC (`mfc42.dll`). [Winetricks](https://github.com/Winetricks/winetricks) gets them from
Microsoft, if you agree to their licences, and it works with LSW:

```sh
lsw kill
WINE=/opt/lsw/bin/wine WINESERVER=/opt/lsw/bin/wineserver WINEPREFIX=~/.local/share/lsw/prefixes/default winetricks vb6run mfc42
```

## Kernel drivers

Programs can install and start drivers for Windows, 32-bit and 64-bit. Each runs in a
process of its own, with the rights of the user, and never in the Linux kernel: a bug in
it, or a program that abuses it, cannot take the machine down or take it over. Only the
drivers of devices share a process, because several of them work on one device. Inside
that process a driver finds the kernel functions that it expects, can use the memory of the
programs that call it, and is told about new processes, threads, images and handles.

Drivers that are written for Microsoft's Kernel-Mode Driver Framework (KMDF), as most newer
ones are, run on that framework itself: Microsoft has published its source, and LSW builds
it. Drivers for plug and play devices work too, with `.inf` files, the driver store, and
buses that have devices of their own. `lsw pnputil` lists, adds and removes drivers, and
restarts devices. Drivers for version 2 of the User-Mode Driver Framework (UMDF) run on the same
framework. Setup programs for drivers have to be 64-bit, as on 64-bit Windows. Virtual game controllers of ViGEmBus, for example, show up in games, and
HidHide can hide controllers from them. PawnIO, which programs for monitoring hardware use today, installs
and runs its signed modules; see below for the access to the hardware.

File system filters (minifilters), which security software, encryption and monitoring programs
install, are asked about what Windows programs do with files, and can refuse, change or redirect
it. They don't see what Linux programs do, and don't protect files from them. `fltmc` loads,
lists and unloads them, as on Windows. In the same way, drivers can watch and control what
programs do with the registry. Process Monitor, for example, uses both to show what a program does.

Drivers can also bring file systems of their own. WinFsp and Dokan, on which SSHFS-Win, rclone and many
others are built, install with their own setup programs, and their drives, folders and network shares
work in all Windows programs, `net use` included. Linux programs don't see them.

Network drivers work without a network card of their own: virtual adapters of VPN clients, also of those from the time of
Windows XP, protocols that capture and send
frames, as WinPcap does, and filters between an adapter and everything that uses it. They are installed as on Windows, from `.inf` files,
by setup programs or with `lsw netcfg`.

Scripts and setup programs often run the small command line programs of Windows. LSW brings along more of them than
Wine does, such as `robocopy`, `curl`, `icacls`, `certutil`, `wmic`, `schtasks` and `powercfg`; see [docs/STATUS.md](docs/STATUS.md) for what is missing.

Virtual serial ports work too: com0com makes pairs of connected ports for programs that expect a device at `COM5`.

Network adapters that a driver makes, such as the TAP adapter of OpenVPN or those of Wintun, become network
interfaces of Linux with the names `lsw0`, `lsw1` and so on. So a VPN client for Windows works for the whole machine, Linux
programs included, like one for Linux. The administrator has to allow it, for the members of a group:

```sh
sudo groupadd -f lsw-net && sudo usermod -aG lsw-net "$USER"      # and log in again
sudo chown root:lsw-net /opt/lsw/bin/lsw-net && sudo chmod 750 /opt/lsw/bin/lsw-net
sudo setcap cap_net_admin,cap_net_raw,cap_bpf+ep /opt/lsw/bin/lsw-net
```

`sudo make install NET_GROUP=lsw-net` does the last two, and later versions keep it. **Members of the group,
and every Windows program that they run, can then read and change the traffic of this machine and send it where they
want**, as anybody can who installs a VPN client or a packet filter. They can't change the interfaces that Linux has
itself. Name servers that a VPN brings along are used where systemd-resolved is in charge of them.

WireGuard's own driver works, too, with its encryption and its sockets in the driver as on Windows. (On Linux, the WireGuard
that Linux has is faster; this is for programs that bring theirs along.)

The same right lets drivers look at packets: WinDivert, and programs that are built on it such as GoodbyeDPI, can read, block,
change and make up the IP packets of the machine, those of Linux programs included. Each packet then takes a detour through
the driver and often through the program too, which costs a lot of speed while such a program runs. Its rules go away with it,
also when it crashes. Filter drivers for network adapters work in the same way with Ethernet frames (this needs Linux 6.6).

Programs that capture traffic can do that with the driver of WinPcap or Win10Pcap, on the Ethernet interfaces of Linux. The
driver gets the frames of an interface as they are, and can send some. This, too, is for the members of the group above.

Virtual sound cards work as well, for example Scream, which sends the sound over the network. Programs of the same
prefix can choose them next to the devices of Linux. Linux programs can't use them.

Drivers can also decide about the connections of the prefix's Windows programs, as application firewalls and the split tunnelling
of VPN clients do: allow or block them, or lead them elsewhere. They can read and change the data of new TCP connections, too, as
the web protection of antivirus software does. No access rights are needed for that.

Rules of the Windows Firewall that block something, and filters that programs add to the Windows Filtering Platform, such
as the "kill switch" of a VPN client, apply to the Windows programs of the same prefix. **They don't apply to Linux programs,
and they are no protection against a program that means harm**, because it can go around them. Name lookups are not covered
either, which Linux does for the Windows programs, nor what drivers send themselves. Unlike on Windows, connections from outside are allowed unless something
blocks them. To protect the machine, use the firewall of Linux.

Programs that talk to USB devices themselves, such as tools that flash, configure or debug a
device with WinUSB or libusb, need access to it. Linux gives it only to root, unless a rule says
otherwise. For a device with the ID 1234:5678, which `lsusb` shows:

```sh
echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="1234", ATTR{idProduct}=="5678", TAG+="uaccess"' |
	sudo tee /etc/udev/rules.d/70-my-device.rules
sudo udevadm control --reload && sudo udevadm trigger
```

By default drivers do not reach any hardware except USB and HID devices. Tools for monitoring,
tuning and flashing need more than that, and the administrator can let them have it with a
parameter of the module:

| `hw=` | Drivers can |
|-------|-------------|
| `off` | do nothing; this is the default |
| `sensors` | read the processor's clock and temperature registers and identify PCI devices |
| `full` | use I/O ports, processor registers, PCI configuration space and device memory |

These are mostly permissions to read: writing the configuration space of a PCI device other than the
host bridge, or a port or memory that a device which may write to RAM owns, is refused with "operation
not permitted" (`kernel/lsw_hw.c:194-199`).

```sh
echo 'options lsw hw=sensors' | sudo tee /etc/modprobe.d/lsw.conf
# only root can open the device, unless you say otherwise; this is for a group "lsw-hw"
sudo groupadd -f lsw-hw && sudo usermod -aG lsw-hw "$USER"
echo 'KERNEL=="lsw-hw", GROUP="lsw-hw", MODE="0660"' | sudo tee /etc/udev/rules.d/70-lsw.rules
```

It takes effect when you start the machine again; `lsw status` shows whether it did.

Another parameter, `max_user_mb=`, limits how much memory of the kernel one user can occupy through
`/dev/lsw`, for example with messages that no program collects. The default is an eighth of
the RAM. Programs get the error "not enough memory" then. The limit covers the pages of the shared
areas, the ports, the channels and the buffers of requests and replies. It does not count objects, wait
packets, timers, servers, or the one instance that each open of the device has. A buffer of a request or
a reply is freed as soon as the call that needed it returns, so what counts is what a user holds at one
time: many calls at once reach the limit, a hundred one after the other do not.

**Treat `full` like root access.** Whoever may open `/dev/lsw-hw` then, and any Windows
program they run, can break the machine for good, for example by overwriting its firmware,
and could take it over. The module refuses access to RAM, to registers that the kernel
depends on, and to devices that write to RAM on their own, but that does not make it safe.
If the kernel is locked down, as it is with Secure Boot on many distributions, only reading
processor registers and PCI configuration space remains.

What does not work: drivers that need interrupts or DMA, which most drivers for PCI cards
do, and drivers that look into undocumented structures of the Windows kernel, or patch it. Drivers
that sit between a network adapter and Windows and change its traffic, and file systems for disks that bring their
own metadata cache, need parts of the Windows kernel that LSW does not have yet.

## Anti-cheat systems

EasyAntiCheat and BattlEye have clients for Linux. Steam distributes them as "Proton
EasyAntiCheat Runtime" and "Proton BattlEye Runtime"; LSW finds them in the libraries of
Steam, Lutris and Heroic, and `lsw status` shows whether it did. They work in the games
whose developers have enabled them, and in no others.

Systems that check that they run on a genuine Windows kernel, such as Vanguard or
Ricochet, do not work. LSW does not pretend to be one: that would be circumventing them,
and get players banned. Only their makers can change this.

## Testing

`make check` runs the module's and the Windows tests in a virtual machine, so that a
bug cannot take the host down. `tests/wine/run.sh` runs Wine's conformance tests with
LSW and with the stock ntsync driver and compares the results.

## Security

`/dev/lsw` is, like `/dev/ntsync`, open to all users. Windows programs are not
sandboxed: they run with the rights of the user who starts them, and `Z:` is the whole
file system. With the module loaded, *executing* an untrusted `.exe` is as easy, and as
dangerous, as executing an untrusted ELF file.

Unless the administrator has allowed them to access hardware, see above, drivers have no
more rights than the programs of the same user. So a driver that refuses
access to a process protects it from other Windows programs only, not from Linux ones.

## License

The kernel module is GPL-2.0. The launcher, scripts, tests and Wine patches are
LGPL-2.1-or-later, like Wine. DXVK is under the zlib license, vkd3d-proton under
LGPL-2.1, Microsoft's driver framework under the MIT license (`kmdf/LICENSE.MIT`), and the fonts, which are the
Liberation fonts under the names that Windows uses, under the SIL Open Font License, and the icons of the
Uno Platform under the Apache License 2.0.
