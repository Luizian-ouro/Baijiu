# Packaging Baijiu

There are two ways to put Baijiu in front of a user, and they answer different
questions.

* A **portable bundle** is one tarball, unpacked under a user's home, with no
  root and no system paths.  It runs programs and opens `.exe` files from the
  file manager, and carries its own Wine.  It cannot install the kernel
  module.
* A **system package** installs `/opt/lsw`, the commands and the module
  through DKMS, so `./program.exe` is executable as a file and the module's
  waits are there.  It needs root and the kernel headers.

The portable bundle is implemented here.  The system packages are built in
two places: `packaging/arch` holds a PKGBUILD that splits `baijiu` and
`baijiu-dkms`, with the module through DKMS, and `debian/` holds the same two
packages for Debian 12 and Ubuntu 24.04.  Both build from one staged install,
which the repository already carries — `scripts/install-user.sh`,
`scripts/install-module.sh`,
`packaging/dkms.conf.in`, `packaging/bju.desktop`,
`packaging/lsw-session@.service` and `packaging/lsw-net-reconcile.service` — and
both take `DESTDIR`, which is how they
build into a package without root and without touching the machine they build
on.

## The portable bundle

Build a tree first (`make`, or `make wine tools module`), then:

```sh
scripts/package-portable.sh                       # make install into a staging dir, then bundle
scripts/package-portable.sh --stage /opt/lsw/current   # from an installed version
```

The output is `build/bundle/baijiu-<version>/` and, unless `--no-tar` is
given, `baijiu-<version>-x86_64.tar.zst` with a `.sha256` next to it.  A
bundle of a full build is about 1.2 GB unpacked and about 380 MB compressed.

The tarball contains:

```
baijiu-<version>/
	bin/            Wine, wineboot, wineserver, bju, bju-session, baijiu (and the lsw links)
	lib/wine/       the builtin DLLs, DXVK/vkd3d-proton if they were built
	share/wine/     fonts, nls, wine.inf, mono and gecko
	share/lsw/      versions.sh, so `bju version` says what it is
	LICENSES/
	install.sh      per-user install and uninstall
	baijiu.desktop.in, lsw-session@.service.in
	README
```

The tree is relocatable: the `bin/baijiu` wrapper derives `LSW_ROOT` from its
own resolved path, and Wine finds its libraries relative to the loader.

### Installing it for a user

```sh
tar --zstd -xf baijiu-<version>-x86_64.tar.zst
cd baijiu-<version>
./install.sh
```

That copies the tree to `~/.local/share/baijiu/<version>`, points
`~/.local/share/baijiu/current` at it, links `~/.local/bin/baijiu` to the
wrapper, installs `baijiu.desktop` with the `.exe` MIME types and makes it the
handler for them, and installs and enables a `systemd --user` unit
`lsw-session@default` that keeps the default prefix up.  The unit has the name
`bju` itself uses, so `baijiu session start` finds it.  Options:
`--prefix DIR`, `--bin DIR`, `--no-desktop`, `--no-session`.

Use it as the command, or from the file manager:

```sh
baijiu program.exe
baijiu wine cmd
baijiu session start
baijiu status
```

Prefixes are the same as a system installation's:
`~/.local/share/lsw/prefixes/<name>`, and `LSW_PREFIX`/`WINEPREFIX` choose one
per program.

### Compatibility

The bundle is relocatable, but it is not distribution-neutral: Wine's Unix
modules link the libraries of the machine that built it (`glibc`, `libxml2`,
`libicuuc`, `libpulsecommon`, and so on).  A bundle built on Arch/CachyOS runs
on systems with those sonames; for a wider audience, build it on the oldest
distribution you support or in a container.  This is why the release is
`x86_64` only and names no distribution.

Direct3D needs the DXVK/vkd3d-proton that the build had; without `make d3d` a
bundle falls back to Wine's OpenGL.  `unix.exe`, for running Linux programs
from a Windows shell, is built by `make test-programs` (`tests/win`), not by
`make`; a bundle without that step leaves it out.

`bju status` exits 1 and `bju doctor` exits 2 when the kernel module is not
loaded, which is normal for a bundle; they are diagnostic, not a failed
install.  `bju session start` needs the prefix to exist: `baijiu create
default` makes it, and the enabled user unit also makes it at login.

### What the bundle does not do

* **The kernel module.**  Without it, programs run through Wine's own paths,
  but `./program.exe` is not executable as a file (the bundle has no binfmt
  handler), and the fast waits and wineserver requests are missing.  Use the
  command or the file-manager association; install the system package for the
  module.
* **Direct3D.**  A bundle built without `make d3d` has no DXVK or vkd3d-proton,
  so Direct3D goes through Wine's OpenGL.
* **`bju update`.**  It builds from a source tree; a bundle is updated by
  unpacking a newer one and running its `install.sh`.

### Uninstalling

```sh
~/.local/share/baijiu/current/install.sh --uninstall
```

This removes that version, the command and the desktop file.  Prefixes and the
programs in them stay.

### Testing

`tests/package.sh` packages an installed tree, installs it under a temporary
home, runs `wine cmd /c exit` through the installed command, and uninstalls.
It needs a built Wine (`LSW_STAGE` selects the tree) and exits 2 without one.
Run it on a machine with disk, not inside the emulator, whose `/tmp` is
memory.

## The Debian package

`debian/` builds the two packages for Debian 12 (bookworm) and Ubuntu 24.04
(noble): `baijiu`, the userspace tree under `/opt/lsw` with the `bju` commands,
the desktop entry, the Steam compatibility tool and the licences, and
`baijiu-dkms`, the module's sources in `/usr/src/lsw-<version>`.  Both come
from one staged install that `debian/rules` splits by hand, from the repository
root:

```sh
dpkg-buildpackage -b -us -uc
```

`.github/workflows/packaging-debian.yml` runs that in a `debian:bookworm`
container (the default flavour) or an `ubuntu:noble` container, on an
`ubuntu-24.04` runner, which is what "for Debian 12" or "for Ubuntu 24.04"
means here: the packages are built *for* the distribution *in* a userland of
that distribution, not on a Debian or Ubuntu machine of the runner and not
against the runner's own libraries.  Its artifact for bookworm is `baijiu-deb`
and for noble `baijiu-deb-noble`, each holding the two `.deb` files, their
`.buildinfo` and `.changes`, and a `SHA256SUMS` of the packages.

### Ubuntu 24.04 (noble)

The same `debian/` builds on Ubuntu 24.04 as well, and its packages have been
built and installed there.
The packaging workflow takes the distribution as an input, bookworm by default.
The release calls it twice: once with no flavour, which builds the bookworm
packages it always has as `baijiu-deb`, and once with `flavour: noble`, which
builds `baijiu-deb-noble`.  `release.yml` downloads both and publishes both
pairs.  It renames the noble files with `.noble` before their extension
(`baijiu_<version>_amd64.noble.deb`, `baijiu-dkms_<version>_amd64.noble.deb`,
and likewise `.noble.buildinfo` and `.noble.changes`) because bookworm and
noble produce packages with the same name and version; when it renames them it
also rewrites the filenames inside the noble `.buildinfo` and `.changes`
(`Checksums-*` and `Files`), so the metadata names the published files.  The
`.deb` entries keep their digests and sizes; the rewritten `.noble.buildinfo`
comes first, then the entries for it in `.noble.changes` get the new file's
digests and size.  This rewrite is in the workflow from the release after
`v0.1.3`, which predates it.  The renamed `.deb` files remain ordinary Debian
archives, and `apt-get install` reads a local `.deb`'s control data rather than
its file name.  It is not an Ubuntu archive
upload: it is this native package built in an `ubuntu:noble` container, with no
Debian revision and no upstream tarball.

Run it by hand:

```sh
gh workflow run packaging-debian.yml --ref main -f flavour=noble
```

with `main` replaced by whichever branch is carrying the workflow.  Or from
the Actions tab, *Packaging (Debian)* → *Run workflow* → `flavour:
noble`.  The job is "the .deb files, in noble", and it runs the same steps as
the bookworm job: `tests/packaging/debian.sh`, `make fetch`,
`dpkg-buildpackage -b -us -uc`, the same checks of what is in the two packages,
and the same `wine --version` smoke test.  Both images are pinned by dated tag
and multi-arch manifest digest in the workflow.

`bju install` on Ubuntu 24.04 selects the release's noble `.deb` files.  It
reads `/etc/os-release` (or `LSW_OS_RELEASE` when that names another file), sees
`ID=ubuntu` with `VERSION_ID=24.04` and a `VERSION_CODENAME` that is absent or
`noble` (or no `VERSION_ID` and `VERSION_CODENAME=noble`), downloads
`baijiu_<version>_amd64.noble.deb` and `baijiu-dkms_<version>_amd64.noble.deb`
from the release, checks both against `SHA256SUMS`, and installs both with
`apt-get install`.  An empty field counts as absent, and a conflicting codename
or another Ubuntu release is not noble.  Other apt-based distributions,
whichever Debian or Ubuntu release they claim to be, get the portable-bundle
fallback and a message rather than either distribution's packages; only
`ID=debian` with `VERSION_ID=12` and a `VERSION_CODENAME` that is absent or
`bookworm` selects the release's bookworm `.deb` files automatically, and
`ID=ubuntu` with the noble fields above selects the noble ones.  A `.deb` given
explicitly with `bju install --from FILE` is checked against the `SHA256SUMS` or
`.sha256` beside it when there is one and installed as named; when its flavour
is not the one the machine would choose automatically (including a machine that
would fall back to the portable bundle), `bju install` notes that the automatic
choice would not have used that file, for that run only.

What differs is the distribution, not this packaging:

* **mingw-w64.**  Noble has mingw-w64 11.0.1 and GCC 13.2.0 where bookworm has
  mingw-w64 10.0.0 and GCC 12.2.0, but the package names and the `-posix`
  flavours that `debian/control` and `scripts/build-d3d.sh` ask for are the
  same.  `pathcch.h` is byte-identical in the two versions and neither defines
  `PATHCCH_NONE`, so `scripts/build-d3d.sh` adds the same `-DPATHCCH_NONE=0`
  on both.
* **Build flags.**  `dh` exports `dpkg-buildflags` into `debian/rules`'s
  environment.  Ubuntu enables link-time optimisation by default for amd64
  (`-flto=auto -ffat-lto-objects`), sets `_FORTIFY_SOURCE=3` and adds
  `-fno-omit-frame-pointer -mno-omit-leaf-frame-pointer`; Debian 12 does none
  of those.  Wine cannot be built with LTO: `loader/preloader.c` defines
  `_start` in top-level asm, and the optimiser internalises the two C symbols
  that asm refers to, so the preloader link fails on `thread_data` and
  `wld_start`.  `debian/rules` sets `DEB_BUILD_MAINT_OPTIONS = optimize=-lto`,
  as Debian's own Wine package does, which leaves Ubuntu's other hardening
  flags in place and changes nothing on bookworm, where the feature is off by
  default.  `scripts/build-wine.sh` uses those `CFLAGS` for Wine's Unix side;
  `scripts/build-d3d.sh`'s cross file keeps them off the mingw/PE link, as it
  already does for `LDFLAGS`.
* **debhelper.**  Noble has 13.14.1 where bookworm has 13.11.4.  Both understand
  `debhelper-compat (= 13)`, and `dh_strip --no-automatic-dbgsym` is still a
  documented option there, so `debian/rules` does not change.
* **DKMS.**  Noble has 3.0.11 where bookworm has 3.0.10.  `baijiu-dkms.postinst`
  uses only `dkms add`, `dkms install -k` and `dkms remove --all`, which both
  have; it does not call the version-specific `dkms autoinstall`.  At 3.0.10
  the module is signed with `/var/lib/dkms/mok.key` and nothing is enrolled; at
  3.0.11 (Ubuntu) dkms uses `/var/lib/shim-signed/mok/MOK.priv` and `MOK.der`,
  creating them with `update-secureboot-policy` and asking to enrol a newly
  made key when they are missing; see "Secure Boot and the signature of the
  module".
* **Kernel headers.**  Debian calls the metapackage `linux-headers-amd64`,
  Ubuntu `linux-headers-generic`.  `baijiu-dkms` recommends the Debian name;
  the workflow installs the `.deb` files with `--no-install-recommends`, so the
  package installs without headers and its `postinst` reports that no kernel
  has headers, as in a bookworm container, and the next step installs
  `linux-headers-generic` on purpose.  Changing the recommendation would change
  the bookworm package's metadata, which this packaging does not do.
* **Libraries and architecture.**  `dpkg --print-architecture` is amd64 in both
  images, and neither package declares `Multi-Arch`, so the 32-bit modules stay
  Wine's PE files and `dh_shlibdeps`'s `-Xlib/wine/i386-unix` exclusion still
  applies.  `${shlibs:Depends}` is computed inside each image, so the noble
  package names noble's runtime libraries (for example `libldap2` rather than
  `libldap-2.5-0`).

The noble job has run: run 53210257182, a manual `flavour=noble` dispatch on
commit 33f21cb, succeeded.  In the pinned `ubuntu:noble-20261214` image it ran
`tests/packaging/debian.sh`, `make fetch` and `dpkg-buildpackage -b -us -uc`,
and built the two 0.1.0 packages with Wine's LTO off (no `-flto` in the build,
while `_FORTIFY_SOURCE=3` and frame pointers remained).  It checked what the
packages contain, installed both `.deb` files with `--no-install-recommends`
and no headers -- the `postinst` said so, `bju version` printed `bju 0.1.0`
and `/opt/lsw/current/bin/wine --version` printed `wine-11.0` -- and then
installed `linux-headers-generic`, which brought 6.8.0-163-generic.  DKMS
built and installed `lsw/0.1.0` for that kernel, and `modinfo` and
`modules.dep` found it in
`/lib/modules/6.8.0-163-generic/updates/dkms/lsw.ko`.  It uploaded the five
files of the `baijiu-deb-noble` artifact: the two `.deb` files, `.buildinfo`,
`.changes` and `SHA256SUMS`.  Every step succeeded except the failure-only
one that prints `make.log`, which was skipped.

That verifies the build and the install on noble's 6.8 GA kernel, not loading
the module or running a program with it, which is the same limit as bookworm.
The bookworm build is unchanged: its release call passes no flavour, so it gets
the default image and the `baijiu-deb` artifact.  The release's noble call
passes `flavour: noble` and gets `baijiu-deb-noble`.

The version is one fact in three files — `VERSION`, the first line of
`debian/changelog`, and `pkgver` in `packaging/arch/PKGBUILD` — and a release
stops before it builds anything if they disagree.  `debian/rules` refuses a
`VERSION` that is not the changelog's, `tests/packaging/debian.sh` checks the
packaging files without building anything (the nightly runs it too), and the
release's guard checks all three.

The kernel module is not built by the package build: `make install` stops
after the staging install when `DESTDIR` is set.  `baijiu-dkms` installs the
sources and its `postinst` registers them with DKMS, which builds `lsw.ko` for
every installed kernel whose headers are there, and for a kernel installed
later once its headers are.  The module is optional — a kernel without headers
gets none, and without DKMS the package still installs and programs still run,
through Wine's own paths.

### Secure Boot and the signature of the module

Neither package signs anything itself, and neither enrols a key.  DKMS signs
`lsw.ko` while it builds it, with a key it makes on the machine.  Which key,
and whether the kernel configuration is consulted first, depends on dkms:

* Debian 12, dkms 3.0.10: `sign_file` comes from `linux-kbuild-6.1`, which
  `linux-headers-*` depends on, at `/usr/lib/linux-kbuild-6.1/scripts/sign-file`.
  The key is `/var/lib/dkms/mok.key` and its certificate `mok.pub`, made with
  `openssl` the first time (dkms does not depend on openssl; a system without it
  gets "Key file ... can't be generated, modules won't be signed" and an
  unsigned module).  A failed `sign-file` is not an error to dkms, so the
  install goes on either way.  It always tries to sign, taking SHA-512 when the
  kernel configuration has no `CONFIG_MODULE_SIG_HASH`, and has no check whether
  it runs in a chroot.  The signer is `DKMS module signing key`.
* Ubuntu 24.04, dkms 3.0.11: it signs only when the kernel configuration has
  `CONFIG_MODULE_SIG_HASH`, uses `kmodsign`, and takes the key from
  `/var/lib/shim-signed/mok/MOK.priv` and its certificate `MOK.der`, made by
  `update-secureboot-policy` with the signer
  `<hostname> Secure Boot Module Signature key`.  When those files are missing
  dkms runs `update-secureboot-policy --new-key` and then
  `update-secureboot-policy --enroll-key`, which prompts for a password for
  MokManager; when the certificate already exists and is not enrolled, nothing
  enrols it and the certificate still has to be imported.  There is no chroot
  check.
* Arch, dkms 3.5.2: signs only when the kernel configuration has
  `CONFIG_MODULE_SIG_HASH`, with the same default `/var/lib/dkms/mok.key` and
  `mok.pub` and signer `DKMS module signing key` as Debian 12, but nothing is
  signed when dkms thinks it is in a chroot (`try_sign_modules=not_in_chroot`
  by default, and `running_in_chroot` compares `/proc/1/mountinfo` with its
  own), which is what `arch-chroot` looks like.  Modules of this kernel are
  `CONFIG_MODULE_COMPRESS_ZSTD`, so dkms signs `lsw.ko` first and then installs
  it as `lsw.ko.zst`; the signature is inside the compressed file.

The kernel trusts the signature only through a key it already has: the
firmware's db, shim's MOK list, or the kernel's own keyring.  The packages enrol
nothing, so on a machine with Secure Boot on (or with `lockdown=integrity` or
`module.sig_enforce=1` enforcing signatures) the module stays unloadable until
the certificate is imported: on Debian 12 and Arch
`mokutil --import /var/lib/dkms/mok.pub`, on Ubuntu 24.04
`mokutil --import /var/lib/shim-signed/mok/MOK.der` (or
`update-secureboot-policy --enroll-key`), a password is chosen, and the
enrolment is confirmed in MokManager at the next boot.  `mokutil` is not a
dependency; `bju doctor` names it when the signer is one of DKMS's keys and it
is missing.  `bju doctor` reports all of this — Secure Boot from the EFI
variables, the module for the running kernel, its signature and signer through
`modinfo`, and whether the certificate is enrolled, pending, blocked in dbx or
MokListX, or in the firmware's db through `mokutil --test-key` (and `--mokx`)
— and prints the import command, quoting a path that needs it.  Without it the
module does not load, and programs run through Wine's own paths without
`/dev/lsw`.  If `/sys/firmware/efi` is missing (a non-EFI boot, or a container
or mount namespace that hides it), doctor takes Secure Boot as off; `LSW_EFI`,
`LSW_LOCKDOWN`, `LSW_SIG_ENFORCE`, `LSW_MOK_ROOT` and `LSW_MOK_CERT` point its reads
elsewhere (`LSW_MOK_ROOT` below the default certificate paths, `LSW_MOK_CERT` at a
named certificate).

The key is made on the machine and cannot be in the package.  A build container
is not affected, because the packages build nothing on install and the
`postinst` runs on the target.

Stock Debian 12 is kernel 6.1, and the module builds there: `vm_flags_mod()`
and `vm_flags_clear()` have fallbacks below 6.3 and `receive_fd()` below 6.8,
and the system call hook needs the ftrace accessors that 6.2 added, so it is
compiled in only from 6.2.  Only the build is verified on such a kernel — the
packaging workflow compiles the module against bookworm's headers and checks
that DKMS installed it; it does not load it or run a program with it.  One
feature is missing there: the hook for the NT system calls that programs make
themselves needs 6.2 or later, which added `ftrace_regs_get_argument()` and
`ftrace_regs_set_instruction_pointer()`, so below it the module reports the
feature as missing and Wine uses seccomp for
those calls, as it does without the module.  The 6.8 of the README's
requirements is the kernel this is built and tested with.

`lsw-net` gets no capabilities from the package, as on Arch: a package cannot
know which group should have them, and members of that group, and every
Windows program they run, can then read and change the traffic of the machine.
The administrator sets them once:

```sh
sudo groupadd -f lsw-net && sudo usermod -aG lsw-net "$USER"   # and log in again
sudo chown root:lsw-net /opt/lsw/current/bin/bju-net && sudo chmod 750 /opt/lsw/current/bin/bju-net
sudo setcap cap_net_admin,cap_net_raw,cap_bpf+ep /opt/lsw/current/bin/bju-net
```

An upgrade puts a new binary there without the capabilities, so the last two
commands are run again; for a source install, `sudo make install
NET_GROUP=lsw-net` does them.  The command is also in `README.md`, with what
it allows.

The source format is `3.0 (native)`, so the package version is `VERSION` and
carries no Debian revision.  A revision for a distribution — `0.1.3-1`, or an
Ubuntu package from the same tree — needs a non-native format such as
`3.0 (quilt)`, with an upstream tarball beside it, because a native package
cannot express one.

`debian/README.source` has the detail: what each package holds, why the build
fetches the pinned sources instead of shipping them, and what a package cannot
do.

## Releases

A release is a tag: `v` followed by the version in `VERSION`, so `v<version>`
for this tree.  Pushing it builds every artifact and publishes them as a GitHub
release; `.github/workflows/release.yml` is what runs, and nothing is published
by hand.  Releases from `v0.1.3` carry both Debian pairs; `v0.1.0`, `v0.1.1`
and `v0.1.2` predate the noble packages and carried only the bookworm `.deb`
files.  A release from `v0.1.3` on therefore publishes fifteen assets: the
fourteen payload files below and `SHA256SUMS`.

| file in the release | what it is | built by |
| --- | --- | --- |
| `baijiu-<version>-x86_64.tar.zst` and its `.sha256` | the portable bundle | the `portable` job of `release.yml` |
| `baijiu-<version>.tar.gz` and its `.sha256` | the source of that tag | the `source` job, from `scripts/source-tarball.sh` |
| `baijiu-<version>-<pkgrel>-x86_64.pkg.tar.zst`, `baijiu-dkms-<version>-<pkgrel>-x86_64.pkg.tar.zst` | the Arch packages | `packaging-arch.yml`, called as a reusable workflow |
| `baijiu_<version>_amd64.deb`, `baijiu-dkms_<version>_amd64.deb`, and the `.buildinfo` and `.changes` of the build | the Debian 12 packages, built in a bookworm container | `packaging-debian.yml`, called as a reusable workflow with the default flavour |
| `baijiu_<version>_amd64.noble.deb`, `baijiu-dkms_<version>_amd64.noble.deb`, and the `.noble.buildinfo` and `.noble.changes` of the build | the Ubuntu 24.04 packages, built in a noble container | `packaging-debian.yml`, called as a reusable workflow with `flavour: noble` |
| `SHA256SUMS` | the digest of every other file above | the `release` job |

The release job gathers all of them and goes no further unless each is there
once: a bookworm and a noble `.deb` of each package name, the `.buildinfo` and
`.changes` of each Debian build, an Arch package of each name, one source
tarball, one portable bundle, and the two `.sha256` the tarballs carry —
fourteen files.  A missing one fails the run with the name of the file it
wanted, and a file that is none of the fourteen fails it too, so an artifact
that grew one, or an asset left behind by an earlier run, cannot ride along.
The `SHA256SUMS` the Debian workflow writes of its own packages is not
published: the release has one of its own, of every file.  `bju install` on
Ubuntu 24.04 uses the release's noble `.deb` files; other apt distributions
that are neither Debian 12 nor Ubuntu 24.04 fall back to the portable bundle,
and a `.deb` can be installed explicitly with `--from FILE`.

The first job is a guard, and it stops the run before anything is built when
the facts disagree:

* the tag must be `v$(cat VERSION)`;
* `pkgver` in `packaging/arch/PKGBUILD`, and the version on the first line of
  `debian/changelog`, must be that same version;
* the tag's commit must be in `main`: a release is cut from what has passed
  every check, not from a branch that was tagged.

### The bundle a release carries

The `portable` job builds it from the pinned sources (`make fetch`, then
`make tools wine d3d kmdf`), so the bundle has DXVK, vkd3d-proton, dxvk-nvapi
and the driver framework, and the two `unix*.exe` that `make` does not build.
It installs that build with `make install DESTDIR=<staging>` — the same staged
install the Arch and Debian packages use, so no root and no module: a runner
has no kernel headers for the kernel it runs, and a bundle cannot load a
module anyway.  Its build dependencies are the Debian package's, down to the
`-posix` flavours of mingw, so both build the same sources with the same
tools; the bundle links the runner's libraries and the `.deb` bookworm's, so
they are not the same binaries.

Then it makes the tarball with

```sh
scripts/package-portable.sh --stage <staging>/opt/lsw/current --out dist
```

and tests the artifact itself rather than the tree it came from: unpack
`baijiu-<version>-x86_64.tar.zst`, install it for a user under a temporary home
with its own `install.sh`, run `wine cmd /c exit` through the command it
installed, uninstall it, and check that the version and the command are gone.
A release whose bundle does not run is not a release.

What it is built on decides what it runs on: the job is `ubuntu-24.04`, so the
bundle carries that distribution's sonames; see Compatibility above.

The source tarball is a `git archive` of the tag with a fixed top-level
directory, the commit's own timestamps and `gzip -n`, so the same commit gives
the same bytes.  The run builds it twice and compares the two, and records the
git and gzip it used in the run's summary: another git or gzip could order or
compress differently, and then those versions are what say so.

### Rehearsing one

`workflow_dispatch` builds all the artifacts, writes `SHA256SUMS` and keeps
them as the run's `baijiu-release` artifact, and publishes nothing: the
`dry_run` input is true by default.  A manual run on a tag with `dry_run` set
to false publishes, the same as pushing the tag.  On a branch, the source
tarball is of that commit and not of whatever tag `VERSION` happens to name.

Re-running a tag that has a release replaces its assets with the run's, and
deletes any asset the run did not build, instead of failing: a run that went
wrong after the release had been made can be repeated.

### By hand

The two artifacts that need no package manager come from scripts:

```sh
scripts/package-portable.sh --stage /opt/lsw/current --out build/dist
scripts/source-tarball.sh --out build/dist         # the tag of VERSION, else HEAD
scripts/source-tarball.sh --out build/dist v0.1.1  # a named revision
```

## Licences

A bundle carries `LICENSES/`: Baijiu's GPL-2.0 and LGPL-2.1, Wine's
LGPL-2.1-or-later, DXVK's zlib, vkd3d-proton, dxvk-nvapi, Microsoft's driver
framework, the font licences, and — when the bundle includes the signing-roots
store — `LICENSE.signing-roots` (CDLA-Permissive-2.0).  Microsoft's own DLLs
are not included; they are taken from a user's Windows medium with
`bju windows-setup`.  The system packages install the same licence text as
`/usr/share/licenses/baijiu/LICENSE.signing-roots`.
