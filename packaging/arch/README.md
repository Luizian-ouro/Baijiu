# The Arch package

Two packages from one build:

```sh
makepkg -si
```

`baijiu` installs `/opt/lsw/<version>` and `current`, `/usr/bin/bju` and
`bju-session` (with `lsw` and `lsw-session` as links to them), the desktop file
and the Steam compatibility tool, with Wine,
DXVK/vkd3d-proton/dxvk-nvapi, KMDF, mono/gecko and the fonts.  It runs
programs without the module, through ntsync or wineserver.

`baijiu-dkms` installs `/usr/src/lsw-<version>` and `dkms.conf`, registers the
module with DKMS, builds it for the running kernel, and loads it at boot
through `/usr/lib/modules-load.d/lsw.conf`.  With it, `.exe` files are
executable as files and the kernel paths are used.

## Before building

- Kernel headers for DKMS: `linux-headers`, `linux-lts-headers`,
  `linux-zen-headers`, ... whichever kernels are used.  CachyOS kernels need
  their own headers package.
- About an hour and several GB: Wine, DXVK, vkd3d-proton and the driver
  framework are built from the pins in `scripts/versions.sh`.
- `prepare()` fetches DXVK, vkd3d-proton, dxvk-nvapi and their submodules from
  the network.  The archives are declared in `source=()` and verified against
  `versions.sh`; a fully offline build would declare the submodule pins too.
- Secure Boot: the module must be signed.  Configure DKMS
  (`/etc/dkms/framework.conf`: `mok_signing_key`, `mok_certificate`) and enroll
  the key with `mokutil`; otherwise the module does not load, and programs
  still run without it.

## Notes

- `bju update` and `scripts/uninstall.sh` are for source installations; with
  these packages, use `pacman`.
- `lsw-net` gets no capabilities from the package.  The administrator can add
  them (`cap_net_admin,cap_net_raw,cap_bpf`) for a group, as the README says.
- The user unit's `--idle-timeout 600` ends a prefix after ten idle minutes;
  a scheduled task later than that has no session.  Use a drop-in
  (`systemctl --user edit lsw-session@...`) rather than editing the package's
  unit.
- This PKGBUILD has been checked with `makepkg --printsrcinfo`; it has not
  been built end to end.  Treat the first `makepkg` as a test.
