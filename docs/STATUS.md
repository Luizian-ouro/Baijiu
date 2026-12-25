# Status

| Part | State | Tested on |
|------|-------|-----------|
| `/dev/lsw`: ntsync-compatible NT sync objects with lock-free user-space path | works | Linux 6.8, 7.0 (QEMU) |
| `/dev/lsw`: I/O completion ports | works | Linux 6.8, 7.0 (QEMU) |
| Raw NT `syscall` redirection without signals | works | Linux 6.8, 7.0 (QEMU) |
| `execve()` of PE images | builds, untested | |
| Wine/Proton integration | in progress | |
| Direct3D 11 / 12 on Vulkan | in progress | |
