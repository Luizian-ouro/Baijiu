# What WSL does, and what LSW does

WSL runs Linux on Windows; Baijiu, which is LSW forked, runs Windows on Linux.  A capability of WSL's is
therefore something that LSW has to have in the other direction.  The rows are in
WSL's own order, from `wsl --install` to the guarantees about what a distribution
may do to the machine.

The third column is what keeps the second one honest: a test, or the reason why
there is none.  Every path in it exists under `tests/`.

| WSL capability | LSW today | test that pins it | gap |
|---|---|---|---|
| Install and enable | `scripts/install-user.sh` and `scripts/install-module.sh` install a version into `/opt/lsw/<version>`, point `/opt/lsw/current` at it and load `lsw.ko` through DKMS | `tests/install.sh` | needs root, DKMS and a compiler; there are no distribution packages, and no `lsw --install` that does the two scripts itself |
| Update and roll back | `lsw update` builds the pinned version into a staging directory and moves it into place, `lsw update --version <v>` switches to a version that is installed, `lsw update --check` reports drift; `scripts/fetch-sources.sh` takes tarballs whose SHA-256 is pinned | `tests/install.sh`, `tests/cli.sh` (`lsw version`) | the build path needs a source tree and hours; no signed packages, no delta download |
| List, import, export, unregister | `lsw list`, `lsw export`, `lsw import`, `lsw remove` | `tests/cli.sh` | nothing is compressed while it runs, and the archive is a local file: no stream from another machine |
| Default distribution | `lsw default [NAME]`, and `LSW_PREFIX` or `WINEPREFIX` to override it per program | `tests/cli.sh` | none known |
| Per-distribution configuration | `<prefix>/lsw.conf`, read with `lsw config`, `lsw config set --prefix` | `tests/cli.sh` | only the keys that LSW reads (`general`, `interop`, `net`, `session`); anything else is kept but has no effect |
| Global configuration | `~/.config/lsw/config` | `tests/cli.sh` | the file is INI, not WSL's `wsl.conf` format, and there is no `boot.command` |
| Resident lifetime | `lsw-session` keeps `wineserver -p` and `services.exe` up per prefix; `packaging/lsw-session@.service` runs it as a user unit with `--idle-timeout 600` | `tests/session.sh` | one session per prefix, and it ends after ten idle minutes unless a program is still using the prefix; no socket activation |
| Services | `services.exe` is started by the session and restarted up to three times, so services of the prefix keep running without a program; `lsw service list|start NAME|stop NAME|query NAME|config NAME ...` reaches them from Linux through the SCM, and their state stays Windows' own | `tests/cli.sh` (the command and the arguments it gives `sc`) and `tests/win/services.c` in `tests/win/run.sh` (the services themselves) | none known; the output and exit status are those of Wine's `sc` |
| Scheduled tasks | `schtasks` creates, changes and queries tasks, and `lsw-session` starts the Task Scheduler and keeps it up, so a task at a time runs with no program of the prefix alive: measured with Wine from this tree, a `TimeTrigger` 10 s out ran after the registering program had exited, with only `services.exe`/`svchost` up. A task created by `schtasks` keeps its default `DisallowStartIfOnBatteries=true` and, as on Windows, does not start while the machine is on battery; measured on 7.4 on a laptop: `Ready`/`0x41303`, `/run` did not start it, `/run /i` did, and a `TimeTrigger` with the condition off ran. The packaged unit's `--idle-timeout 600` still ends the prefix after ten idle minutes, so a trigger later than that has nothing to run it | `tests/win/tasks.c` in `tests/win/run.sh` (the objects and the clock, with the condition off) and `tests/win/tasks-session.sh` (the session alone, in the emulator) | no test for the battery condition, because the emulator has no battery; a schedule later than the session's idle timeout is not served |
| Run a Windows program from Linux | the kernel's `binfmt` handler starts `lsw`, which execs Wine with the environment of the prefix | `tests/launcher.sh` | none for PE files; `unix.exe` in the other row is the other direction |
| Run a Linux program from Windows | `unix.exe` in `drive_c/windows/system32`, built from `tools/unix.c`, runs `start /wait /unix` and gives back the exit status; `-p` maps `Z:\path` to `/path` | `tests/interop.sh` | needs Wine to run; the test's Wine half exits 2 on a machine without an installation |
| PATH | `WINEPATH` starts with `C:\windows\system32`, `C:\windows` and the PowerShell directory, then the directories of Linux as `Z:` paths, in order, without repeats; `interop.append_linux_path = false` takes them out | `tests/interop.sh` | the Windows PATH of the registry is not changed, only what Wine puts in front of it |
| Working directory | the program starts in the directory of the shell: Wine maps it to the `Z:` path, and `try_dos_path(".")` in `tools/lsw.c` confirms that it maps | `tests/interop.sh` | none known |
| Environment passing | `LSWENV=name,other/p` copies variables into the environment of Windows, with `/p` mapping the value to a `Z:` path | `tests/interop.sh` | it is one variable with a list, not WSL's whole environment, and there is no inverse |
| File system access | `lsw mounts` lists the drives of the prefix from both sides, `lsw path` names a file for the other side, and the `Z:` drive is all of Linux | `tests/path.sh` | a file system that a Windows driver mounts (WinFsp, Dokan, `diskfs`) lives in the host of the driver and stays invisible to Linux programs, which `docs/STATUS.md` says |
| Windows and the graphical session | Wine's own drivers put Windows windows on the display of the session (X11 or Wayland); Alt+Tab, media keys and COM servers of the shell work | `tests/desktop.sh` and `tests/win/*.c` in `tests/win/run.sh` | no WSLg-like remote session: the display is the one of the user, and a headless machine needs Xvfb or Wayland of its own |
| Clipboard | Wine's X11 or Wayland clipboard, formats through `winex11.drv` | none of ours | unmeasured by a test of LSW; Wine's own `user32:clipboard` tests are the closest |
| Notifications | the shell's tray and balloon notifications through Wine's shell32, and `packaging/lsw.desktop` for what starts from Linux | none of ours | no notification daemon integration test |
| Audio | Wine's audio drivers reach PulseAudio or PipeWire; `docs/STATUS.md` has the details of what works | `tests/win/audio.c` in `tests/win/run.sh` | no MIDI, and devices that are real hardware cannot work |
| GPU and compute | DXVK and vkd3d-proton on Vulkan for Direct3D, and Wine's OpenCL and Vulkan loaders | `tests/win/d3d11.c`, `tests/win/d3d12.c` and `tests/win/bench.sh` | no CUDA; OpenCL depends on what the driver of the card has |
| Networking | Wine's sockets are Linux sockets; the drivers of the prefix get their adapters through `lsw-net`, `lsw net status` shows them, and `net.allow_l2 = false` keeps them from the frames of the machine | `tests/net/guard.sh`, `tests/net/capture.py`, `tests/net/inject_bound.sh` | no layer 2 by default for a prefix that says no, no DNS proxy, and no `localhostForwarding` counterpart |
| USB | `wineusb.sys` and the USB stack of Wine give drivers the devices that udev allows, see `docs/STATUS.md` | `tests/win/usb.c` in `tests/win/run.sh`, `tests/usb/` | no `usbipd` counterpart: a device of another machine cannot be attached |
| Diagnostics | `lsw doctor` (twelve checks, `ok`/`warn`/`fail`, `--json`), `lsw version` (module ABI, pins, prefix), `lsw net status`, `lsw status` | `tests/cli.sh` | no tracing of Windows programs and no `dmesg` of the driver hosts; `WINEDEBUG` is the only way in |
| Security model | a driver host runs with the SYSTEM token and bypasses the security descriptors of devices, so containment is fault isolation, not a trust boundary; `max_user_mb` and `hw=` limit what it takes from the kernel | `tests/kernel/lsw_call_test.c` for the charge, and `docs/ARCHITECTURE.md` for the model | there is no equivalent of WSL's separate interop user, and `hw=full` is root for the prefix |
| Honest documentation | `docs/STATUS.md` has one row per part of Windows with what works and what does not, and this table says which row has no harness | none: the gate of this table is that every harness it names exists | the rows of `docs/STATUS.md` that say "own test" are inside the emulator and only run nightly |

## What has no counterpart at all

WSL has a few things that only make sense in its direction, and this table has no
row for them: distributions as packages of the Microsoft Store, the Windows
terminal integration, `\\wsl$\` as a network share, and the `wsl.exe` of Windows.
LSW's direction has two that WSL does not need: running the 32-bit Windows of a
prefix and installing kernel drivers of Windows, which `docs/STATUS.md` covers.
