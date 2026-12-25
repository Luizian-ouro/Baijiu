# LSW - Linux Subsystem for Windows

Run Windows executables and DLLs on Linux as if they were native programs.
LSW is WSL turned around: a kernel module, `lsw.ko`, that gives Windows code the
kernel services it expects, underneath the Windows user space that Proton
provides.

**Status: early development.** See [docs/STATUS.md](docs/STATUS.md) for what works
and what has been tested.
