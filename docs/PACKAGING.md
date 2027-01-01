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

The first is implemented here.  The second is in `packaging/arch`: a PKGBUILD
for Arch that splits `baijiu` and `baijiu-dkms`, with the module through DKMS;
the Debian package reuses the same staged install, which the repository
already carries: `scripts/install-user.sh`, `scripts/install-module.sh`,
`packaging/dkms.conf.in`, `packaging/bju.desktop` and
`packaging/lsw-session@.service`.  Both take `DESTDIR`, which is how they
build into a package without root and without touching the machine they run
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
tar --zstd -xf baijiu-0.1.0-x86_64.tar.zst
cd baijiu-0.1.0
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

## Releases

A release is a tag: `v` followed by the version in `VERSION`, so `v0.1.0` for
this tree.  Pushing it builds every artifact and publishes them as a GitHub
release; `.github/workflows/release.yml` is what runs, and nothing is published
by hand.

| file in the release | what it is | built by |
| --- | --- | --- |
| `baijiu-0.1.0-x86_64.tar.zst` and its `.sha256` | the portable bundle | the `portable` job of `release.yml` |
| `baijiu-0.1.0.tar.gz` and its `.sha256` | the source of that tag | the `source` job, from `scripts/source-tarball.sh` |
| `baijiu-0.1.0-1-x86_64.pkg.tar.zst`, `baijiu-dkms-0.1.0-1-x86_64.pkg.tar.zst` | the Arch packages | `packaging-arch.yml`, called as a reusable workflow |
| `baijiu_0.1.0_amd64.deb`, `baijiu-dkms_0.1.0_amd64.deb`, and the `.buildinfo` and `.changes` of the build | the Debian packages, built on Debian 12 | `packaging-debian.yml`, called as a reusable workflow |
| `SHA256SUMS` | the digest of every other file above | the `release` job |

The release job gathers all of them and goes no further unless each is there
once: a `.deb` of each name, an Arch package of each name, one source tarball,
one portable bundle, and the two `.sha256` the tarballs carry.  A missing kind
fails the run with the name of the file it wanted, and so does a file that no
artifact should carry.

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
`-posix` flavours of mingw, so this is the Wine the `.deb` carries too.

Then it makes the tarball with

```sh
scripts/package-portable.sh --stage <staging>/opt/lsw/current --out dist
```

and tests the artifact itself rather than the tree it came from: unpack
`baijiu-0.1.0-x86_64.tar.zst`, install it for a user under a temporary home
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

`workflow_dispatch` builds all four artifacts, writes `SHA256SUMS` and keeps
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
scripts/source-tarball.sh --out build/dist         # the tag v0.1.0, else HEAD
scripts/source-tarball.sh --out build/dist v0.1.0  # a named revision
```

## Licences

A bundle carries `LICENSES/`: Baijiu's GPL-2.0 and LGPL-2.1, Wine's
LGPL-2.1-or-later, DXVK's zlib, vkd3d-proton, dxvk-nvapi, Microsoft's driver
framework, and the font licences.  Microsoft's own DLLs are not included; they
are taken from a user's Windows medium with `bju windows-setup`.
