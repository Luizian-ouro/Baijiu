# Baijiu - Linux Subsystem for Windows, forked

Baijiu runs Windows executables and DLLs on Linux as if they were native programs:

```
$ ./setup.exe
$ ./tool.exe --help | grep output
$ ./library.dll ExportedFunction arguments
```

[![Two minutes of LSW: a race in SuperTuxKart, drawn by Direct3D 9 on Vulkan](docs/demo/poster.jpg)](docs/demo/lsw-demo.mp4)

*[A video of two minutes](docs/demo/lsw-demo.mp4), of LSW, which this is a fork of: the module, programs,
a driver, Direct3D 9, 11 and 12. [How it was recorded](docs/demo/README.md)*

<p align="center">
  <a href="https://github.com/Luizian-ouro/Baijiu/actions/workflows/ci.yml?query=event%3Aschedule">
    <img alt="nightly" src="https://img.shields.io/github/actions/workflow/status/Luizian-ouro/Baijiu/ci.yml?branch=main&event=schedule&label=nightly&style=for-the-badge&logo=linux&logoColor=white">
  </a>
  <a href="https://github.com/Luizian-ouro/Baijiu/actions/workflows/ci.yml?query=event%3Aworkflow_dispatch">
    <img alt="nightly, started by hand" src="https://img.shields.io/github/actions/workflow/status/Luizian-ouro/Baijiu/ci.yml?branch=main&event=workflow_dispatch&label=manual%20nightly&style=for-the-badge">
  </a>
  <a href="https://github.com/Luizian-ouro/Baijiu/actions/workflows/ci.yml">
    <img alt="CI" src="https://img.shields.io/github/actions/workflow/status/Luizian-ouro/Baijiu/ci.yml?branch=main&label=CI&style=for-the-badge">
  </a>
</p>

*The nightly runs at 03:00 UTC: the kernel module and its tests, the Windows suite in QEMU, the session
test, `make install`, and the portable bundle. [Start it by hand](https://github.com/Luizian-ouro/Baijiu/actions/workflows/ci.yml)
when a change needs the emulator before the next night.*

Baijiu began as a fork of [LSW](https://github.com/simonsickle/LSW), and the engine is LSW's, with its
names: the module is `lsw.ko`, the `/dev/lsw` device and `LSW_*` variables are the same, and the Wine
patches are the same series. The command is `bju`; `lsw` stays as a link to it, so older scripts and
the module's loader keep working. It goes its
own way from there — it does not follow upstream and nothing here is sent back — and what it adds is the
other half of what WSL is, the part that manages a distribution rather than runs one program: a prefix
that stays up and is looked after, a command line for it, the two directions of interop, and a way to
install, update and roll it back.

Its own additions to the Wine series are patches `1153` to `1161` (with `1158` unused), beginning
with `1153` for `net.allow_l2` and `1154`, which spells out the names of four privileges that
`icacls` looks up instead of the narrow-string macros it used, because the PE build does not define
`UNICODE` and clang refuses what gcc would only warn about. Patches `1162` to `1194` are 33
standalone fixes backported from upstream LSW after the fork point; `1195` to `1201` are the seven
`WinVerifyTrust()` chain, time stamp and installer checks. Upstream's `netmsg.dll` test in the
`netapi32` fix and its `sechost` secret forwarding are left out: this tree has no `netmsg.dll`,
and the forwarding would only reach `advapi32` stubs. The roots that vouch for signed programs come
from the Common CA Database: `scripts/signing-roots.txt` pins each by its SHA-256 digest,
`scripts/fetch-sources.sh` builds `src/dl/signing-roots.sst` from the certificates (even with
`LSW_NO_ADDONS`), replacing it atomically with a stamp of the list and removing an outdated store
when a refresh fails, and `scripts/install-user.sh` installs the store with its licence. Everything under
`docs/` still says LSW where it describes the engine, which is the point: it is the same engine, and
LSW's licence and copyright notices stay as they are.

The engine, LSW, is WSL turned around. A kernel module, `lsw.ko`, gives Windows code
the kernel services it expects, underneath the Windows user space that Valve's Proton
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

### What the fork adds

* **a session per prefix**, `lsw-session`: `wineserver` and `services.exe` stay up without a program,
  and the Task Scheduler is started with them, so services, tray icons, COM servers and scheduled
  tasks outlive the program that started them
* **prefixes like distributions**: `bju list`, `bju create`, `bju default`, `bju export`,
  `bju import`, `bju remove`, and a configuration in INI files, read as CLI > environment >
  the prefix's file > the user's file
* **interop both ways**: `unix.exe` in the prefix runs Linux programs from a Windows command prompt,
  and Windows programs find the directories of Linux on their `PATH` as `Z:`, start in the directory
  of the shell, and see the variables that `LSWENV` names
* **the drives, named from both sides**: `bju mounts` and `bju path --windows|--linux`
* **network guardrails**: `net.allow_l2 = false` keeps a prefix's drivers from the frames of the
  adapters, and `bju net status` says what is there
* **a lifecycle**: `/opt/lsw/<version>` with `current` as a link, `bju update [--check|--version]`,
  tarballs whose SHA-256 is checked before they are unpacked, and `uninstall.sh --force`
* **diagnosis**: `bju doctor`, fourteen checks with `--json` (including a sampled watchdog of the prefix's driver hosts), `bju version` with the pins, `bju trace` for the prefix's processes, driver hosts, sampled CPU/thread state, bounded session-log tail and kernel messages, and a per-prefix session log of what `services.exe`/`winedevice.exe` wrote
* **two things the engine had only on paper**: `max_user_mb` covers reply buffers now and is exact,
  and `bju-net` refuses to put a packet on an interface that LSW did not make
* **signature checks of programs and installers**: the backported `WinVerifyTrust()` checks
  certificates are for signing code, chains are complete and time stamped, installers have their
  digests checked, and trusted roots for signed code are taken from the Common CA Database
  (`scripts/signing-roots.txt`) and not reused for web sites
* **CI**, and [docs/PARITY.md](docs/PARITY.md): every capability of WSL next to what this fork does,
  with the test that pins it and the gap where there is none

**This is new software.** Read [docs/STATUS.md](docs/STATUS.md) for what has been
tested and what has not, before relying on it. It is built on Proton and runs what
Proton runs; not every Windows program is among that.

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) explains how it works,
[docs/BENCHMARKS.md](docs/BENCHMARKS.md) what it gains, and
[docs/PARITY.md](docs/PARITY.md) lines its capabilities up with those of WSL, the
program it mirrors, and says which test pins each of them.  Whole applications
that were run are in [docs/APPLICATIONS.md](docs/APPLICATIONS.md), with the
commands that ran them.

## Requirements

* x86-64, Linux 6.8 or later with `CONFIG_FTRACE` and kernel headers. With Secure
  Boot on, the module has to be signed and its key enrolled; DKMS signs it with a
  key it makes on the machine, and "Secure Boot" below is the step that enrols
  the key through `mokutil`/MokManager. Programs run without the module meanwhile.
  The module also builds on 6.1 and later, Debian 12's kernel among them, but
  below 6.8 our verification is the build only: the packaging workflow compiles
  the module and checks that DKMS installed it, and does not load it or run a
  program with it on those kernels. The NT system calls that programs make
  themselves are hooked only from 6.2, which added the ftrace accessors with
  which the hook reads the call's argument and moves the instruction pointer;
  below that the module reports the feature as missing and Wine uses seccomp.
* a Vulkan 1.3 driver for Direct3D
* fonts for Chinese, Japanese or Korean if programs need them, for example `fonts-noto-cjk`
* to build: gcc, mingw-w64 for both architectures, meson, ninja, glslang, flex,
  bison, autoconf, and the development files Wine needs. On Ubuntu 24.04:

```
sudo apt install build-essential dkms linux-headers-$(uname -r) flex bison autoconf \
  gcc-mingw-w64 g++-mingw-w64 meson ninja-build glslang-tools git curl python3 \
  libx11-dev libxext-dev libxrandr-dev libxi-dev libxcursor-dev libxfixes-dev \
  libxinerama-dev libxcomposite-dev libxdamage-dev libxxf86vm-dev libwayland-dev libxkbcommon-dev \
  libxkbregistry-dev \
  libvulkan-dev libgl-dev libegl-dev libfreetype-dev libfontconfig-dev libpulse-dev \
  libasound2-dev libgnutls28-dev libdbus-1-dev libudev-dev libusb-1.0-0-dev libsdl2-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libcups2-dev libunwind-dev
```

`libxkbregistry-dev` is what lets Wine build its Wayland driver (`winewayland.drv`);
without it the Wayland clipboard test fails.

## Installing

A [release](https://github.com/Luizian-ouro/Baijiu/releases) carries the tree in
five forms: the Debian 12 pair `baijiu` and `baijiu-dkms`, the Ubuntu 24.04 pair
of the same two names, the Arch split package, the portable bundle, and the
source tarball.  A release publishes fifteen assets: those fourteen files — the
four `.deb` packages, the two Arch packages, the source tarball and the portable
bundle, the `.buildinfo` and `.changes` of each Debian build, and the `.sha256`
of each tarball — and a `SHA256SUMS` over them.  The noble `.deb` files carry
`.noble` before their extension in the release (`baijiu_<version>_amd64.noble.deb`
and `baijiu-dkms_<version>_amd64.noble.deb`), because bookworm and noble build
packages of the same name and version; the `.noble.buildinfo` and `.noble.changes`
metadata are rewritten to name the `.noble` files: the `.deb` entries keep their
digests and sizes, while the `.changes` entry for the rewritten `.noble.buildinfo`
gets its new digests and size.  `v0.1.0` was the first release, `v0.1.1` the
second, and `v0.1.4` is the current one; `v0.1.2` and earlier carried only the
bookworm `.deb` pair, while releases from `v0.1.3` carry both Debian pairs.  That
metadata rewrite is in the release workflow from `v0.1.4`; `v0.1.3` predates it.
`v0.1.3` also adds `bju usb export` and `unexport`, and smoke-tests `bju update`
with the previous tree kept on failure; `v0.1.4` adds the `bju doctor`
`watchdog` check, rolls back a failed `wineboot` prefix refresh during
`bju update`, and runs the X11 and Wayland clipboard interchange tests in the
emulator.
[docs/PACKAGING.md](docs/PACKAGING.md) describes the portable bundle and the
Debian packages, what each installs and cannot do, and
[packaging/arch/README.md](packaging/arch/README.md) the Arch package.  The
packages are not signed, and there are no RPM packages.

```sh
# Debian 12, bookworm
sudo apt install ./baijiu_<version>_amd64.deb ./baijiu-dkms_<version>_amd64.deb

# Ubuntu 24.04, noble
sudo apt install ./baijiu_<version>_amd64.noble.deb ./baijiu-dkms_<version>_amd64.noble.deb

# Arch
sudo pacman -U baijiu-<version>-1-x86_64.pkg.tar.zst baijiu-dkms-<version>-1-x86_64.pkg.tar.zst

# one user, with no root
tar --zstd -xf baijiu-<version>-x86_64.tar.zst
cd baijiu-<version> && ./install.sh
```

The Debian packages are built for Debian 12 and Ubuntu 24.04, and the Arch ones
for Arch; the bundle is built on Ubuntu 24.04 and carries that distribution's
libraries.  The release calls the packaging workflow twice, once for each
flavour, and publishes both pairs; the workflow can also be dispatched by hand
with `flavour=bookworm` or `flavour=noble` to build and install-test one pair as
its `baijiu-deb` or `baijiu-deb-noble` artifact (see
[docs/PACKAGING.md](docs/PACKAGING.md)).

To build from a source tree:

```sh
git clone https://github.com/Luizian-ouro/Baijiu.git
cd Baijiu
```

```
make fetch           # Wine, DXVK, vkd3d-proton, dxvk-nvapi and Microsoft's driver framework, at fixed
                     # versions; Wine and the driver framework are unpacked from tarballs whose
                     # SHA-256 is in scripts/versions.sh, the others are clones because they have
                     # submodules
make                 # takes about an hour
sudo make install    # to /opt/lsw/<version>, /usr/bin/bju (and /usr/bin/lsw) and DKMS
bju status
```

Each version has a directory of its own, `/opt/lsw/<version>`, and `/opt/lsw/current` is a link to the
one in use; `/usr/bin/bju` and `/usr/bin/lsw` follow that link. An install that fails leaves the previous version live.
`bju update` builds the pinned version into a staging directory and checks it before moving it into
place: its `bin/wine --version` must exit 0 and print one `wine-...` line within 10 seconds
(`LSW_TOOL_TIMEOUT`), with a scratch `HOME`, `TMPDIR` and `WINEPREFIX` so no prefix is touched. Only
then does it swap the tree in, point `current` at it, run `wineboot -u` in the prefixes that no
session is using (each prefix bounded by `LSW_TOOL_TIMEOUT`), and, once that succeeds, remove the
version that nothing uses any more: no prefix under `${XDG_DATA_HOME:-~/.local/share}/lsw/prefixes`
(or the legacy prefix, or `LSW_PREFIX`/`WINEPREFIX`) links into it through `dosdevices`, and no
other process runs from or names it. If the smoke test, activation or a prefix refresh fails
(`wineboot` exits nonzero, cannot be run, is killed or does not finish within the deadline), the
previous `current` and its version directory stay, a newly installed tree is removed or a replaced
tree of the same version is put back, staging is removed, and the command prints why and exits
nonzero; prefixes refreshed before the failure keep what `wineboot` did, and a `wineboot` warning
that exits 0 is not a failure. A source update needs root because its install scripts write system
paths. Switching between installed versions (`bju update --version <v>`) runs no install scripts,
but it still needs write access to `<prefix>/current` and, for a system install, `/usr/bin`. The
same smoke check guards `bju update --version <v>` before it switches to an installed version, and
a failed prefix refresh switches `current` back. `bju update --check` says whether what is installed
is what the sources pin, and `bju update --version <v>` switches to another version that is
installed. `sudo make uninstall` removes all of them. This covers source updates and switching
installed version trees;
Debian and Arch package upgrades are left to apt and pacman, which have no `bju` smoke test or
automatic rollback, and a portable bundle is replaced by unpacking a newer one.

To install without root, for one user, unpack a release bundle and run its `install.sh`, or build
the tree and run `scripts/package-portable.sh`: it writes a relocatable tarball that is unpacked
under `~/.local/share/baijiu` and needs no system paths.  `docs/PACKAGING.md` describes what it
contains and what it cannot do without the kernel module.  A Debian install is upgraded by apt, an
Arch install by pacman, and only a source install by `bju update`.

### In one command

A release can be installed on the machine it runs on, without building it:

```
bju install --check      # what it found, and what it would run
bju install              # and then does it
```

It reads the distribution from `/etc/os-release` (`ID`, `VERSION_ID`, `VERSION_CODENAME`) and its
package manager, the architecture, whether the headers of the running kernel are there, and
whether Secure Boot is on. On Arch and its derivatives (anything with `pacman`) it installs the
release's `baijiu` and `baijiu-dkms` packages with `pacman -U`. On Debian 12 (`ID=debian`,
`VERSION_ID=12`, with `VERSION_CODENAME` either absent or `bookworm`) it installs the release's
two bookworm `.deb` files with `apt-get install`. On Ubuntu 24.04 (noble: `ID=ubuntu`,
`VERSION_ID=24.04` with `VERSION_CODENAME` either absent or `noble`, or no `VERSION_ID` with
`VERSION_CODENAME=noble`) it installs the release's two `.noble.deb` files with `apt-get install`.
`ID_LIKE` is not enough for either: a conflicting codename, another distribution, or another
release of Debian or Ubuntu names neither, and an empty field counts as absent.

Every other apt-based distribution (Ubuntu 22.04, Debian 11 or 13, a derivative that claims
Debian through `ID_LIKE`, a machine whose fields do not name either distribution or with no
os-release at all, Linux Mint, an unknown `ID`) falls back to the portable bundle, for one user
and without the kernel module, with a message that the release's `.deb` files are built for
Debian 12 and Ubuntu 24.04 only; it takes a matching `.deb` only with `--from FILE`. Anywhere
without `pacman` or `apt-get` (dnf, rpm, no package manager at all) uses the same portable
bundle. A `.deb` given with `--from` is installed as named; when its flavour (bookworm or noble)
differs from the one this machine would choose automatically, or the machine would otherwise
use the portable bundle, `bju install` notes that the automatic choice would not have used that
file. That note is for that run only, and a later plain `bju install` makes its own
distribution's choice again (the release's bookworm or noble `.deb` files, or the portable
bundle). Without the headers of the running
kernel a package install installs the userspace and says which headers package would give it
the module.

The files come from the GitHub release of this command's version, and each is held to its digest
in the release's `SHA256SUMS` before anything runs. `--from FILE` installs a file you have instead:
the `SHA256SUMS` or `.sha256` beside it is checked when there is one (a `.sha256` may name the file
or hold the digest alone), and when there is none it says
`bju: unverified: there is no SHA256SUMS or .sha256 beside <file>; nothing checks it` on standard
error. A command that changes the system is printed in full before `sudo` runs it, and the
package manager asks its own confirmation.

`--check` changes and downloads nothing; with `--from FILE` it holds the file to the sums beside
it, as the real run would. Its exit status says what it found: 0 an install is possible (the
distribution's packages, or the documented portable-bundle fallback on other apt systems), 4
already installed, 5 a newer version is installed, 6 no headers for this kernel, 7 Secure Boot
keeps the module out, 8 the module did not load, 1 a usage error, 2 the file is not there or a
release this machine cannot use, 3 the environment (no `curl` or `wget`, a digest that does not
match, or a package manager that failed), and 126 the command cannot go on (out of memory, or
neither `XDG_CACHE_HOME` nor `HOME` is set).

### Secure Boot

With Secure Boot on, the kernel locks itself down (unless `lockdown=none` is on the
command line), and a locked-down kernel refuses a module whose signature it cannot
verify. The module is optional: without it programs run through Wine's own paths,
but `.exe` files are not executable as files and the Windows drivers get no
`/dev/lsw`.

The packages do not sign anything themselves; `dkms` builds `lsw.ko` and signs it
with a key that it makes on the machine. Which key, and when it signs, differs
between the distributions the packages are built for:

* **Debian 12** (dkms 3.0.10) signs with `/var/lib/dkms/mok.key` and its
  certificate `/var/lib/dkms/mok.pub`, whose signer is `DKMS module signing key`,
  or the pair that `/etc/dkms/framework.conf` names. It always tries to sign,
  even when the kernel configuration has no signing settings (it falls back to
  SHA-512), needs `openssl` to make the key and the `sign-file` that
  `linux-kbuild` brings with the headers (`openssl` is not a dependency of dkms,
  so a minimal system without it gets an unsigned module and a warning that says
  so), and has no check whether it runs in a chroot. A failed `sign-file` is not
  an error to dkms. It enrols nothing.
* **Ubuntu 24.04** (dkms 3.0.11) signs only when the kernel configuration has
  `CONFIG_MODULE_SIG_HASH`, and uses `kmodsign` with
  `/var/lib/shim-signed/mok/MOK.priv` and `/var/lib/shim-signed/mok/MOK.der`,
  whose signer is `<hostname> Secure Boot Module Signature key`. When those
  files are missing it creates them with `update-secureboot-policy --new-key`
  and calls `update-secureboot-policy --enroll-key`, which asks for a password
  for MokManager. If the certificate already exists and is not enrolled, nothing
  enrols it.
* **Arch** (dkms 3.5.2) signs only when the kernel configuration has
  `CONFIG_MODULE_SIG_HASH`, with the same `/var/lib/dkms/mok.key`, `mok.pub` and
  signer as Debian 12, but not inside a chroot (`try_sign_modules=not_in_chroot`
  by default, and `running_in_chroot` compares `/proc/1/mountinfo` with its own),
  which is what `arch-chroot` looks like. Arch's kernel compresses modules with
  zstd, so dkms signs `lsw.ko` first and then installs it as `lsw.ko.zst`; the
  signature is inside the compressed file. It enrols nothing.

The kernel does not trust the key until it is enrolled, so the module is signed
and still refused. Without DKMS, `sudo make install` falls back to the kernel's
`modules_install`, which has no signing key in the headers that distributions ship,
so it too leaves the module unsigned.

To enrol the key of a package installation, once (`mokutil` is not a dependency;
install it if it is missing):

```sh
sudo apt install mokutil              # or: sudo pacman -S mokutil
# Debian 12 and Arch (dkms key):
sudo mokutil --import /var/lib/dkms/mok.pub    # it asks for a password
# Ubuntu 24.04 (shim-signed key):
sudo mokutil --import /var/lib/shim-signed/mok/MOK.der
sudo reboot
```

On Ubuntu, `sudo update-secureboot-policy --enroll-key` imports the same
certificate and asks for the password. At the next boot, before the system
starts, the blue MokManager screen appears: *Enroll MOK*, *Continue*, *Yes*, and
the password. From then on `modprobe lsw` and the module that
`/usr/lib/modules-load.d/lsw.conf` loads at boot are accepted, and `bju doctor`
says so. A `framework.conf` that names another key needs that key's certificate
imported instead. A key that the firmware's own db holds needs no MOK: on Arch,
`sbctl enroll-keys` puts the machine's keys there, and a module signed with one of
them loads without this step.

Without the enrolment, `modprobe lsw` fails with "Operation not permitted", and `dmesg` says
`Lockdown: modprobe: unsigned module loading is restricted; see man kernel_lockdown.7`.
`bju doctor` reports it as `fail signing` or `warn signing`, with what it found: whether
Secure Boot is on, whether `lsw.ko` is there, which key signed it, whether the key
is enrolled, pending, blocked (dbx or MokListX) or in the firmware's db, and what
to do next. Secure Boot off does not make an unsigned module load when
`lockdown=integrity` or `module.sig_enforce=1` enforces signatures, and doctor says
so. If the signer is one of DKMS's keys and `mokutil` is not installed, it names
`mokutil` as what is missing. In a container or mount namespace without
`/sys/firmware/efi`, doctor takes Secure Boot as off; point `LSW_EFI` at the host's
EFI variables to check it.

## Using it

Run programs directly, or with `bju` (`lsw` is a link to it, and works the same):

```
bju program.exe arguments     the same as ./program.exe arguments
bju script.cmd arguments      a script (.bat .cmd .vbs .vbe .js .jse .wsf),
                              an installer (.msi) or a link (.lnk)
bju package.msix              an app package, through its installer
                              (.msix .msixbundle .appx .appxbundle
                              .appinstaller)
bju cmd                       a program that comes with Windows
bju wine winecfg              Wine's own tools: winecfg, regedit, msiexec, wineboot ...
bju service list              the services of the prefix, and their state
bju service start Spooler     also stop NAME, query NAME, config NAME ...
bju status                    what is installed, and whether it is in use
bju kill                      end all Windows programs in the prefix
```

Programs find their `C:` drive in a prefix: `~/.local/share/lsw/prefixes/default` at first, or
`~/.local/share/lsw/prefix` if that is where an older installation left it. There can be more than one,
as there can be more than one distribution in WSL:

```
bju list                                the prefixes, and whether their session runs
bju create work --winver 10             a new one, with Windows 10 in it
bju default work                        the one that "bju program.exe" uses
bju export work work.tar.zst            a copy to another machine
bju import work.tar.zst here            and back again
bju export work - | bju import - here   the same through a pipe, e.g. over ssh
bju remove work                         when it is not needed any more
bju session start                       services and scheduled tasks stay up
bju config list                         get and set: bju config set net.allow_l2 false
                                        session.boot_command runs at session start
bju net status                          interfaces, routes, name servers, helpers
bju mounts                              the drives, from both sides
bju path --linux 'C:\windows'           the same file, named for the other side
bju doctor                              what works and what does not
bju trace                               processes, driver hosts, their log and CPU state
bju trace --sample 500 --json           sample driver hosts for 500 ms, as JSON
bju trace --channels +relay -- app.exe  run a program with those WINEDEBUG channels
bju usb list [HOST]                     devices attached here, or those that HOST exports
bju usb attach HOST BUSID               bring in a device that usbipd exports there
bju usb detach PORT                     detach an attached device
bju usb export BUSID                    bind a local device to usbip-host (root; usbipd)
bju usb unexport BUSID                  unbind a local device from usbip-host (root)
```

`LSW_PREFIX` and `WINEPREFIX` say which prefix a program runs in, whatever the default is.

The session log of a prefix is `$XDG_RUNTIME_DIR/lsw/<prefix>.log` (with
`/tmp/lsw-<uid>/lsw/<prefix>.log` when `XDG_RUNTIME_DIR` is not set). The runtime directory is
created and checked to be a private directory of the user (`0700`, not a symlink); with the /tmp
fallback `/tmp/lsw-<uid>` is checked the same way. The log is a regular file of the user with mode
`0600`, opened without following symlinks. It holds the stdout and stderr of `services.exe`,
`winedevice.exe` and the other helpers that `lsw-session` starts, with timestamped markers for
session start and stop, service start/stop/restart, and driver hosts starting and ending. A
background session forks before it writes the session start marker, so that marker and the pid
file name the daemon; a foreground session names itself. A new session moves the old log to
`.log.1` (replacing an older `.log.1`) and starts a fresh one; a symlink or FIFO at the log path
is removed instead of followed, and an error rotating `.log.1` (for example a non-empty directory
there) fails the session before anything is opened. A per-prefix lock held from before rotation
until exit means a concurrent second start exits with status 2 without touching the log. During a
session, once a log passes 256 KiB (checked in the event loop, while waiting for helpers and
while waiting for a synchronous `EXEC` program) it is rewritten to a marker plus the latest
complete lines that fit in the last 64 KiB; a partial first line is dropped and a partial last
line is kept. If the last 64 KiB has no complete line to start with (no newline, or its first
newline is the window's last byte), the window is kept as a fragment rather than leaving only the
marker. The tail is read before the old file is modified and only if its size is unchanged across
the read; the marker states how many bytes were kept. The rewrite stays on the same inode, so
open descriptors that children inherited keep writing to the same log. The bytes that will be
overwritten are saved first; the new text is written over the start of the file and the file is
truncated only after that write succeeds. If the write or the truncation fails, the saved old
prefix is written back so the log keeps its earlier contents, and a failed rollback is reported.
The rewrite is not atomic to concurrent readers, and a writer that appends between the size check
and the truncation can lose those bytes; the log can grow past 256 KiB again between checks (it
is a soft cap). The current log and its previous rotation stay in the runtime directory for
inspection after the session ends.

`bju trace` prints the path and the last at most 20 lines (from the last 8 KiB, each line capped at
512 bytes) as text or in its `log` JSON object (`path`, `present`, `truncated`, `tail`); a missing
log is `present:false`, and a symlinked, non-regular, foreign-owned or unreadable log is not
followed or read. Text shows the same tail with control characters and malformed UTF-8 replaced by
`?`; JSON escapes quotes, backslashes and control bytes as standard strings. The JSON top-level
fields are `prefix`, `module`, `sample_ms`, `log`, `processes` and `messages`. For live driver hosts
it samples `/proc` for 250 ms by default (`--sample MS` from 0 to 60000; `0` disables the sampling
window and all CPU/state warnings). Per process it reports `pid`, `kind`, `state`, `cpu_ms`,
`cpu_percent`, `busy`, `stuck`, `sampled`, `warning`, `threads` and `command`; per thread `tid`,
`state`, `cpu_ms`, `cpu_percent`, `busy`, `stuck` and `warning`. A process or thread burning at
least 80% CPU is busy with a `burning CPU` warning; `D` is stuck (and warns `stuck (state D)`),
`T` warns `stopped (state T)` but is not `stuck`. A process percentage is the sum over all its
threads, so it can exceed 100% on several cores; thread percentages are per thread. Up to 32
threads per process are listed. Processes and threads are identified by pid/tid and start time:
a process that exits or is reused during the window is reported with state `?`, `sampled:false`,
zero CPU time and no warning; a thread that exits or is reused is reported with state `?`, zero
CPU time and no warning (threads have no `sampled` field). `LSW_PROC_ROOT` points the trace's,
doctor's and session's `/proc` lookups at another tree, which the tests use with fake driver
hosts.

`bju doctor` has a `watchdog` check that uses the same sampling, 80% CPU threshold and `D`/`T`
state meanings over the prefix's driver hosts. With no driver host it returns `ok` at once;
otherwise it samples for 250 ms by default (`LSW_WATCHDOG_SAMPLE_MS` from 0 to 60000; `0` reports
that sampling is disabled) and warns if a host or thread is burning CPU, stuck in `D` or stopped
in `T`. This is a one-shot check, not a persistent watchdog.

The two sides see each other's programs: a Windows command prompt has `unix`, which runs a Linux
program and gives back its exit status (`unix -p` turns `Z:\path` into `/path`), and Windows
programs find the directories of Linux at the end of their `PATH`, as the `Z:` drive, unless
`bju config set interop.append_linux_path false` says otherwise. `LSWENV=name,other/p` passes
variables of Linux on to Windows programs; with `/p` the value becomes a `Z:` path.

The network can be narrowed down: `bju config set net.allow_l2 false` keeps the drivers of the
prefix from seeing the frames of the adapters, which are what protocol drivers, filters and
packet filters work on. Registering one fails with "access denied", and `bju-net` refuses to make
or watch such an interface. Programs of the prefix keep their sockets, which is what Wine uses for
them anyway.

These variables turn things off when looking for the cause of a problem:

| | |
|---|---|
| `LSW_DISABLE=1` | do not use the module |
| `LSW_PIPES=1` | use the module, but not for requests to `wineserver` |
| `LSW_WINED3D=1` | Direct3D on OpenGL (Wine's) instead of Vulkan |
| `LSW_SESSION=0` | do not join the session of the prefix |
| `LSW_NVAPI=0` | hide NVIDIA's interface for DLSS and Reflex; `LSW_NVAPI=1` shows it without such a card, too |
| `LSW_NET_TOOL_TIMEOUT=SECONDS` | the overall deadline (default 30 s) for the resolver helpers (`resolvectl`, `resolvconf`) of one `bju-net dns` change; for tests |
| `LSW_NET_SCAN_ROOT=DIR` | for tests: scan `/run/lsw`, `/run/user` and `/tmp` below `DIR` with the test user as their owner; ignored by a setcap `bju-net` |
| `LSW_TOOL_TIMEOUT=SECONDS` | the deadline (default 10 s) for helpers captured by `bju` (`net status`, `doctor`, package and checksum queries, `trace`, the `bju update` smoke test and each `wineboot -u` prefix refresh); their output is capped at 4 MiB and a helper that runs too long or prints too much is killed; `net status`, the `doctor` checks whose answer depends on a tool and `bju update` report a timeout in their output; for tests |
| `LSW_WATCHDOG_SAMPLE_MS=MS` | the sampling window (default 250 ms, 0 to 60000) for `bju doctor`'s `watchdog` check; `0` reports that sampling is disabled; for tests |
| `LSW_PROC_ROOT=DIR` | where `bju trace`, `bju doctor`'s `watchdog` check and `lsw-session` read `/proc`; for tests with fake driver hosts |
| `LSW_TEST_UNPRIVILEGED_UPDATE=1` | for tests only: let a non-root `bju update` run against a fake source tree whose install scripts do not touch system paths; a real source update still needs root |
| `WINEDEBUG=...`, `DXVK_LOG_LEVEL=...`, `VKD3D_DEBUG=...` | as in Wine, DXVK and vkd3d-proton |
| `LSW_OS_RELEASE=/path/to/os-release` | `bju install` reads this file instead of `/etc/os-release`; for tests that fake a distribution |

`LSW_DEVICE` moves the device node that `bju status`, `bju version` and `bju doctor` open; it is
`/dev/lsw` unless set. The test suites point it at a node that is not there, so their result does
not depend on whether the module is loaded on the machine. `LSW_EFI`, `LSW_MODULES_DIR`,
`LSW_LOCKDOWN`, `LSW_SIG_ENFORCE`, `LSW_MOK_ROOT` and `LSW_MOK_CERT` do the same for what
`bju doctor`'s signing check reads: the EFI variables in `/sys/firmware/efi`, the modules in
`/lib/modules`, the lockdown state in `/sys/kernel/security`, the `module.sig_enforce` parameter in
`/sys/module/module/parameters` (or `/proc/cmdline` when sysfs is not there), and the certificate
that DKMS signs with (`/var/lib/dkms/mok.pub`, or `/var/lib/shim-signed/mok/MOK.der` for Ubuntu's
shim-signed key). `LSW_MOK_ROOT` moves those two default certificate paths under another root,
while `LSW_MOK_CERT` names the certificate outright. When `LSW_OS_RELEASE` is unset, `bju install`
reads `/etc/os-release` and falls back to `/usr/lib/os-release`; with neither file it calls the
system `Linux` and treats the distribution as unknown.

### Parts of Windows that are not included

Windows PowerShell has no free implementation. On its own, `powershell` runs only simple scripts, like those of setup
programs and batch files: files, registry, services, processes, archives, downloads. A script that needs more than that is
ignored as a whole; `WINEDEBUG=fixme+powershell` shows what it needs. PowerShell 7 has the same language and most of the
commands. Once it is installed in the prefix, `powershell` runs it, also for the scripts and setup programs that call it:

```
bju msiexec /i PowerShell-7.4.6-win-x64.msi /qn      # from https://github.com/PowerShell/PowerShell/releases
```

Some programs need libraries that Windows has always had but that only Microsoft may give away: the runtime of Visual
Basic 6 (`msvbvm60.dll`) and the first MFC (`mfc42.dll`), or the fonts of Windows. If you have an installation medium of
Windows 7 or later, or an installed Windows, LSW can take them from there:

```sh
bju windows-setup --dry-run Win10_22H2_x64.iso       # only shows what it would do
bju windows-setup Win10_22H2_x64.iso
bju windows-setup /mnt/windows visualbasic gdiplus   # an installed Windows, and only these groups
```

It reads the `.iso` itself, without mounting it, and also `install.wim`, `install.esd` and `install.swm`. You need a license
of Windows that covers this use; LSW neither downloads anything nor accepts a license for you. Only 64-bit and 32-bit
Windows for x86 processors can be used, not the one for ARM64.

By default it takes the fonts, color profiles, the instruments of DirectMusic, the first MFC, the runtime of Visual Basic 6,
`msxml3` and `msxml6`, `d3dcompiler_47`, `esent`, `uiribbon` and `msdelta`. `bju windows-setup --list` shows what else there
is, and what stays that of LSW and why. A library is only taken if all functions that it needs are there, and only stays if it
can be loaded and registered; you are told what was left out. In the prefix these libraries are then preferred to those of LSW, and,
as on Windows, a program's own copy of such a library is preferred to both.

`bju windows-setup --status` shows what is set up, and `bju windows-setup --remove` puts back what was there before. New
versions of LSW leave these files as they are. Each prefix has its own; for the one of a game of Steam, set `LSW_PREFIX`.

**This has not been tried with files of a real Windows yet**, only with images and libraries made for its tests. So look at what
`--dry-run` says, and remove the files again if a program works worse with them.

Without such a medium, [Winetricks](https://github.com/Winetricks/winetricks) gets some of these libraries from Microsoft, if you
agree to their licences, and it works with LSW:

```sh
bju kill
WINE=/opt/lsw/current/bin/wine WINESERVER=/opt/lsw/current/bin/wineserver WINEPREFIX=~/.local/share/lsw/prefixes/default winetricks vb6run mfc42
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
buses that have devices of their own. `bju pnputil` lists, adds and removes drivers, and
restarts devices. Drivers for versions 1 and 2 of the User-Mode Driver Framework (UMDF) run on the same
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
Windows XP and the current ones for Microsoft's NetAdapterCx, protocols that capture and send
frames, as WinPcap does, and filters between an adapter and everything that uses it. They are installed as on Windows, from `.inf` files,
by setup programs or with `bju netcfg`.

Scripts and setup programs often run the small command line programs of Windows. LSW brings along more of them than
Wine does, such as `robocopy`, `curl`, `icacls`, `certutil`, `wmic`, `schtasks` and `powercfg`; see [docs/STATUS.md](docs/STATUS.md) for what is missing.

Virtual serial ports work too: com0com makes pairs of connected ports for programs that expect a device at `COM5`.

Network adapters that a driver makes, such as the TAP adapter of OpenVPN or those of Wintun, become network
interfaces of Linux with the names `lsw0`, `lsw1` and so on. So a VPN client for Windows works for the whole machine, Linux
programs included, like one for Linux. The administrator has to allow it, for the members of a group:

```sh
sudo groupadd -f lsw-net && sudo usermod -aG lsw-net "$USER"      # and log in again
sudo chown root:lsw-net /opt/lsw/current/bin/bju-net && sudo chmod 750 /opt/lsw/current/bin/bju-net
sudo setcap cap_net_admin,cap_net_raw,cap_bpf+ep /opt/lsw/current/bin/bju-net
```

`sudo make install NET_GROUP=lsw-net` does the last two, and later versions keep it. **Members of the group,
and every Windows program that they run, can then read and change the traffic of this machine and send it where they
want**, as anybody can who installs a VPN client or a packet filter. They can't change the interfaces that Linux has
itself. Name servers that a VPN brings along are applied through systemd-resolved's `resolvectl`, openresolv's
`resolvconf`, or a marked block of `/etc/resolv.conf`; one deadline bounds all the helpers of a change, and
a helper that does not finish is killed. The marked block is removed when the last adapter goes and at boot
by `lsw-net-reconcile.service` (or `bju-net dns --reconcile`) when the volatile records did not survive a
reboot, and leaves files with live records or no block of ours alone. State that is unreadable or malformed is treated as uncertainty, so the block stays; so is a cross-uid scan base that is a symbolic link, cannot be opened or inspected, or has the wrong owner or unsafe permissions, and so is a child directory owned by the uid it should belong to that is a symbolic link, cannot be opened or inspected, or has unsafe permissions. A child directory owned by another uid is skipped as a squatter instead of making the state uncertain. When it goes on to remove a block with no live or uncertain records, a symbolic link holding one of its own blocks or a block without its end is refused with a nonzero status that fails the unit. `bju net status` reads the same state and resolver files without following a symbolic link, blocking on a FIFO or reading an oversized file, and reports unsafe or unreadable ones as untrusted.

WireGuard for Windows and its own driver work, too, with the encryption and the sockets in the driver as on Windows, and so does OpenVPN's
for data channel offload, which is several times as fast as OpenVPN with TAP. (On Linux, the WireGuard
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

It takes effect when you start the machine again; `bju status` shows whether it did.

Another parameter, `max_user_mb=`, limits how much memory of the kernel one user can occupy through
`/dev/lsw`, for example with messages that no program collects, or events that it never closes (1 KB each). The default is an eighth of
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

## Games of Steam

`make install` registers LSW as a compatibility tool of Steam. Restart Steam, then choose
LSW in the properties of a game, under Compatibility. If LSW was installed in another way,
`bju steam install` does this for one user. Lutris and Heroic can run the tool, too: it is
`/usr/share/steam/compatibilitytools.d/lsw/proton` and takes the same arguments and
variables as Proton's (`PROTON_LOG=1`, `PROTON_USE_WINED3D=1`, ...).

Games talk to the Steam client through a library of Proton that LSW cannot contain, as it
is under the license of the Steamworks SDK. So LSW takes it from an installed Proton 10 or
later; install "Proton Experimental" in Steam if there is none. `bju steam` tells which one
it uses, and `LSW_PROTON=<directory>` chooses another. Without one, games run without Steam.

A game's prefix is in Steam's `compatdata`, where Proton has it. To switch between the two,
it is safest to delete that prefix first, after saving games that aren't in the cloud.

The Steam of Flatpak and Snap cannot use LSW, as it does not see `/opt/lsw`.

The Steam client itself and real games have not been tested yet, only the way from a Windows
program through Proton's library to a stand-in for the client.

## Anti-cheat systems

EasyAntiCheat and BattlEye have clients for Linux. Steam distributes them as "Proton
EasyAntiCheat Runtime" and "Proton BattlEye Runtime"; LSW finds them in the libraries of
Steam, Lutris and Heroic, and `bju status` shows whether it did. They work in the games
whose developers have enabled them, and in no others. Most of these games have to be
started by Steam, see above.

Systems that check that they run on a genuine Windows kernel, such as Vanguard or
Ricochet, do not work. LSW does not pretend to be one: that would be circumventing them,
and get players banned. Only their makers can change this.

## Testing

`make check` runs the module's and the Windows tests in a virtual machine, so that a
bug cannot take the host down. `tests/wine/run.sh` runs Wine's conformance tests with
LSW and with the stock ntsync driver and compares the results. The emulator has 4 GiB
unless `QEMU_MEM` says otherwise (`make check QEMU_MEM=8G`); the Wayland clipboard
test's private prefix needs more than 4 GiB next to the main prefix, and CI gives it
8 GiB.

The tests of what the fork adds need neither root nor Wine, except where they say so:

| | |
|---|---|
| `tests/launcher.sh` | what the launcher hands to Wine: the prefix, `PATH`, `LSWENV`, the overrides, and scripts, installers, links and app packages with their arguments, environment, exit status and errors |
| `tests/cli.sh` | every command, the exit codes, the configuration, `doctor` (the signing check with EFI variables, a module tree, lockdown, `sig_enforce` and a `mokutil` of its own; the 14-check list; the `watchdog` check with a fake `/proc` for idle, spinning, stuck, stopped, low-CPU, reused and malformed processes and for bad `LSW_WATCHDOG_SAMPLE_MS` values), the session, `service`, `trace` (log tail bounds, NUL/UTF-8 sanitization and the 8 KiB boundary, sampled CPU/stuck/stopped/reused states from a fake `/proc`), `usb`, `install` (with fake package managers), `update` smoke, refresh and rollback (fake Wine and `wineboot`: success, failure, timeout, kill, bad and extra output, missing `bin/wine`, failed `wineboot` rolling back switches, source builds and replaced same-version trees, warnings kept, the non-root gate, old versions kept when a prefix `dosdevices` link, `WINEPREFIX`, `LSW_PREFIX`, legacy prefix, a process or a mapped file refers to them, including roots with spaces, newlines and argument-list quoting, and removed when the updater itself runs from the old tree) |
| `tests/session.sh` | the session's socket: clients, `EXEC`, `STOP`, the idle end, tasks that keep it up, signals, and the session log (harness output capture, markers, daemon pid in the start marker, rotation, truncation edge cases, bounding during a synchronous `EXEC` wait, failed rewrite/failed truncation rollback with an `LD_PRELOAD` shim when a C compiler is available, unsafe paths including the /tmp fallback, concurrent starts and service restarts) |
| `tests/path.sh` | `bju mounts` and `bju path`, both directions and round trips |
| `tests/signing-roots.sh` | `scripts/signing-roots.py` building stores, malformed lists, missing hashes and the content stamp, atomic replacement, stale-store removal and offline warning of `scripts/fetch-signing-roots.sh`; fetching the roots with `LSW_NO_ADDONS=1` through `scripts/fetch-sources.sh`; the nightly CI drivers suite and default Windows test list including `signing`; `scripts/install-user.sh` removing stale copies and installing the store and licence without the stamp; and the portable bundle's conditional licence |
| `tests/net/guard.sh` | `net.allow_l2`, and `bju net status` |
| `tests/interop.sh` | `WINEPATH`, `LSWENV`, the working directory, `unix.exe` (needs Wine for half) |
| `tests/install.sh` | two versions, `current`, `bju update --check`, broken-copy rollback, fake source-build smoke and rollback, `wineboot` failure rollback and warning, uninstall (in the emulator) |
| `tests/packaging/debian.sh` | the Debian packaging files and the version in them, `debian/control`, `rules` and the maintainer scripts, the packaging workflow's bookworm and noble arms, and the release workflow's calls, assets, guard list, noble metadata rewrite and old-filename guard |
| `tests/packaging/arch.sh` | `packaging/arch/baijiu-dkms.install`, with a stub `dkms`, `modprobe` and a tree of kernels; the PKGBUILD itself is not run |

Whole applications are not in this table: [docs/APPLICATIONS.md](docs/APPLICATIONS.md) has FFmpeg's
FATE suite, cross-compiled for Windows, and HandBrake 1.12, each with the commands that ran it.  They
are periodic and by hand, not part of CI.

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
LGPL-2.1, dxvk-nvapi, Microsoft's driver framework (`kmdf/LICENSE.MIT`) and Microsoft's library SymCrypt in Wine
(`libs/symcrypt`) and the texts of the errors of `esent.dll` under the MIT license, and the fonts, which are the
Liberation fonts under the names that Windows uses, under the SIL Open Font License, and the icons of the
Uno Platform under the Apache License 2.0. The list of games in `tools/steam-games.h` comes from Proton, under a BSD
license. Wine's header `mi.h` is that of mingw-w64, in the public domain. The list of certificate
authorities that vouch for signed programs (`signing-roots.sst`) comes from the
[Common CA Database](https://www.ccadb.org) under the Community Data License Agreement – Permissive –
Version 2.0 (`scripts/CDLA-Permissive-2.0.txt`). The packages install its text as
`/usr/share/licenses/baijiu/LICENSE.signing-roots`; `scripts/install-user.sh` installs it as
`share/wine/LICENSE.signing-roots` together with the store when the store was built, removing earlier
copies on a reinstall when it was not.

Baijiu is a derivative of LSW under the same terms, with LSW's copyright notices kept and the changes
of this fork recorded in its git history, which is what GPL-2.0 and LGPL-2.1 ask for.
