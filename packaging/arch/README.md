# The Arch package

Two packages from one build:

```sh
makepkg -si
```

`baijiu` installs `/opt/lsw/<version>` and `current`, `/usr/bin/bju` and
`bju-session` (with `lsw` and `lsw-session` as links to them), the desktop file,
the `lsw-net-reconcile.service` system unit that clears a stale marked
resolver block at boot, and the Steam compatibility tool, with Wine,
DXVK/vkd3d-proton/dxvk-nvapi, KMDF, mono/gecko and the fonts.  It runs
programs without the module, through ntsync or wineserver.

`baijiu-dkms` installs `/usr/src/lsw-<version>` and `dkms.conf`, registers the
module with DKMS, builds it for every installed kernel whose headers are there,
and loads it at boot through `/usr/lib/modules-load.d/lsw.conf`.  With it,
`.exe` files are executable as files and the kernel paths are used.

## Before building

- The package builds the `v<pkgver>` tag of this repository, which is what a
  release publishes, so a source tree without that tag cannot build it as is.
  To build another revision, set `BJU_PKG_REF` to a source fragment:
  `BJU_PKG_REF=commit=$(git rev-parse HEAD) makepkg -si`.  CI does this, so a
  branch builds before its tag exists.
- Kernel headers for DKMS: `linux-headers`, `linux-lts-headers`,
  `linux-zen-headers`, ... whichever kernels are used.  CachyOS kernels need
  their own headers package.
- About an hour and several GB: Wine, DXVK, vkd3d-proton and the driver
  framework are built from the pins in `scripts/versions.sh`.
- `prepare()` fetches DXVK, vkd3d-proton, dxvk-nvapi and their submodules from
  the network.  The archives are declared in `source=()` and verified against
  `versions.sh`; a fully offline build would declare the submodule pins too.
- Secure Boot: when the kernel configuration has `CONFIG_MODULE_SIG_HASH`, `dkms`
  signs the module with the key it makes on the machine
  (`/var/lib/dkms/mok.key`, certificate `mok.pub`), and enrols nothing.  Import
  the certificate once with `sudo mokutil --import /var/lib/dkms/mok.pub`,
  choose a password, and confirm the enrolment in MokManager at the next boot;
  a pair that `/etc/dkms/framework.conf` names is imported instead.  `dkms` does
  not sign inside a chroot (`try_sign_modules=not_in_chroot` is its default), so
  an install into an image with `arch-chroot` leaves the module unsigned until
  it is built again on the machine.  Without the enrolment the module does not
  load, and programs still run without it; `bju doctor` says which is the case.

## Notes

- `bju update` and `scripts/uninstall.sh` are for source installations; with
  these packages, use `pacman`.
- `lsw-net` gets no capabilities from the package.  The administrator can add
  them (`cap_net_admin,cap_net_raw,cap_bpf`) for a group, as the README says.
- The user unit's `--idle-timeout 600` ends a prefix after ten idle minutes;
  a scheduled task later than that has no session.  Use a drop-in
  (`systemctl --user edit lsw-session@...`) rather than editing the package's
  unit.
- `.github/workflows/packaging-arch.yml` builds both packages in a dated
  `archlinux:base-devel` container, with pacman on the Archive snapshot of the
  same date so the toolchain is the same on every run, and uploads them as the
  `baijiu-arch` artifact, which a release takes; it installs exactly the
  `makedepends` of the PKGBUILD and runs `makepkg` as a non-root user.  The
  first end-to-end build was that job's, and the `v0.1.0` release carries its
  two packages; the job builds them but does not install them.
