# How LSW works

```
   program.exe / library.dll          Direct3D 8-11 ──► DXVK ─────────┐
        │  Win32 API                  Direct3D 12 ────► vkd3d-proton ─┤► Vulkan driver
        ▼                                                             │
   Proton's Wine: kernel32, user32, ntdll ... ────────────────────────┘
        │
   ─────┼──────── lsw.ko ───────────────────────────────────────────────
        ├─ execve("program.exe")    PE images are executable files
        ├─ /dev/lsw                 events, mutexes, semaphores, waits,
        │                           completion ports; shared-memory fast path
        └─ raw `syscall`            NT system calls made by the program itself
```

Windows programs need two things: an implementation of the Windows API, and a
kernel that behaves like NT. The first is a huge amount of work that the Wine
and Proton projects have done, and LSW uses it instead of starting over. The
second is where an ordinary Linux process has to pretend, and where Proton
spends time that Windows does not. That is what `lsw.ko` is for.

## Running `.exe` and `.dll` files (`kernel/lsw_binfmt.c`)

The module registers a binary format. When `execve()` meets a file that starts
with `MZ`, it reads the PE headers. For i386 and x86-64 programs and DLLs it
starts `/usr/bin/lsw --exe path args...` (or `--dll`), like `#!` does for
scripts. Everything else with an `MZ` header (DOS programs, EFI applications,
kernel images, drivers, ARM code) is left alone, which a `binfmt_misc` rule cannot
do.

`lsw` (`tools/lsw.c`) selects the prefix, sets up the environment and replaces
itself with Wine's loader, so no process stays in between and signals and exit
codes work. DLLs run through `rundll32` of the right bitness: `./x.dll Entry args`.

32-bit programs run in 64-bit processes through Wine's WoW64 layer. No 32-bit
Linux libraries are needed.

## Synchronization objects (`kernel/lsw_sync.c`)

`/dev/lsw` understands everything that Linux's `/dev/ntsync` does, with the same
ioctl numbers and semantics, and passes the kernel's own tests for it. It adds
the following.

**State in shared memory.** ntsync needs a system call for every operation, even
for setting an event that nobody waits for. In LSW each object has a 64-byte slot
in an area that every process of the prefix maps. As long as nobody waits, the
slot *is* the object: programs signal, reset and acquire it with one atomic
instruction. When a thread has to block, the kernel sets the `LSW_STATE_KERNEL`
bit, which takes the object over until the last waiter is gone; atomic
operations in user space then fail and use the ioctl. The bit is in the same word
as the state, so there is no window between the two.

Processes of a prefix trust each other with the state of their objects, as they
always have in Wine. The kernel does not trust it: it validates what it reads and
keeps wait queues, ownership and references in its own memory, so a corrupted
slot confuses programs in that prefix and nothing else.

**Completion ports.** I/O completion ports are the center of most Windows server
software, thread pools and many game engines. Wine keeps them in the server
process, so every packet costs several round trips. LSW has them in the kernel:
packets are queued by an ioctl, threads are released last-in first-out, several
packets can be removed at once, and a port can be waited on like any object.

**Signal and wait in one call**, for `SignalObjectAndWait()`.

## Raw system calls (`kernel/lsw_syscall.c`)

Some programs, copy protection above all, contain `syscall` instructions with NT
system call numbers. To Linux those are Linux system calls. Proton installs a
seccomp filter, which is run for *every* system call of the process, and gets a
`SIGSYS` signal for the ones coming from Windows code; the handler then repairs the
registers.

LSW uses syscall user dispatch, a Linux feature that catches system calls from
outside a given address range without a filter. Instead of sending the signal, the
module makes the thread continue in Wine's system call dispatcher, as if the
program had called it. The registers are what they would be on Windows. The
module only does this for threads that ask for it by placing a descriptor with a
magic number where the dispatch selector byte is; other users of the feature are
not affected.

`int 0x80`, a Linux system call from 32-bit code, is an access violation, as on
Windows.

Because Linux has no interface for this, the module hooks the function that sends
the signal with ftrace. If the kernel has no ftrace, the feature is reported as
missing and Wine uses seccomp.

## Wine (`patches/wine`)

The patches are small and apply to the Proton branch named in
`scripts/versions.sh`. `wineserver` opens `/dev/lsw` and still creates all objects,
checks access rights and handles names. `ntdll` caches the file descriptor and
slot of each handle and works directly on them. Without the module (or with
`LSW_DISABLE=1`), everything goes back to what Proton does: ntsync, then fsync,
then the server.

`include/uapi/lsw.h` is the interface, and `lib/lsw_fast.h` holds the lock-free
operations. Wine has a copy of both; `scripts/export-patches.sh` checks that
they are the same.

## Direct3D

DXVK and vkd3d-proton are installed in `lib/wine/dxvk` and take the place of Wine's
OpenGL-based Direct3D for all programs. `LSW_WINED3D=1` brings the latter back,
for machines without a Vulkan 1.3 driver. Shaders that programs compile at run time
with `D3DCompile()` go through vkd3d's HLSL compiler, which LSW updates to a
newer version than Proton has.
