# What it gains

**These numbers come from an emulated processor.** They were measured with
`tests/win/bench.sh` in QEMU without hardware virtualization, on Linux 7.0, with the same
Wine binary for all four columns. Everything is many times slower there than on a real
machine, and not evenly so: system calls, atomic instructions and context switches do not
cost what they cost on hardware, relative to each other. Read them as "this path has become
shorter", not as a factor to expect. Nobody has measured a game, or anything on real
hardware, yet.

Microseconds per operation, the mean of two runs; the two values were up to 60% apart. The
`wineserver` column comes from a separate run on Linux 7.4, where the module still wakes the other
thread on its own processor; from 7.5 that handoff is compiled out, so expect the numbers to move.

| | LSW | ntsync | fsync | wineserver |
|---|---:|---:|---:|---:|
| `SetEvent` | 1.7 | 3.3 | 1.6 | 147 |
| `SetEvent`, `WaitForSingleObject` | 4.0 | 9.5 | 7.3 | 308 |
| `WaitForSingleObject` with timeout 0, not signaled | 2.2 | 5.4 | 2.1 | 182 |
| acquire and release a mutex | 3.5 | 9.1 | 6.0 | 324 |
| release and acquire a semaphore | 3.5 | 8.1 | 6.6 | 353 |
| `WaitForMultipleObjects`, any of 8 | 4.7 | 14.3 | 8.6 | 348 |
| wake another thread and be woken by it | 130 | 135 | 108 | 398 |
| the same with `SignalObjectAndWait` | 125 | 129 | 135 | 408 |
| post to a completion port, and get it back | 8.2 | 315 | 368 | 310 |
| look into an empty completion port | 1.9 | 5.9 | 2.6 | 148 |
| wake another thread through a completion port | 129 | 722 | 628 | 421 |
| `NtSetEvent` from `ntdll.dll` | 2.0 | 3.3 | 1.7 | 142 |
| `NtSetEvent` with a `syscall` instruction of the program's own | 2.8 | 66.8 | 52.8 | 297 |
| read 16 bytes of a file | 8.2 | 12.8 | 10.4 | 9.1 |
| read a registry value | 183 | 186 | 191 | 160 |
| open and close a registry key | 391 | 380 | 423 | 322 |
| create and close an event | 555 | 413 | 335 | 324 |
| post a window message, and get it back | 494 | 359 | 397 | 336 |
| open and close a file | 4365 | 4266 | 4118 | 3344 |

ntsync is the driver in the stock kernel that current versions of Proton use, fsync what
older ones use, and wineserver what is left without either.

## What they say

* **Completion ports** are where LSW gains most. ntsync and fsync don't cover them, so each
  operation is a request to `wineserver` and back. Servers, launchers and many asset loaders
  are built on them.
* **System calls that programs make themselves**, as copy protection and anti-cheat software
  does, no longer take a signal.
* **Objects that nobody waits for** take about half the time they take with ntsync, because
  there is no system call. fsync does the same for some operations, but it cannot do
  everything Windows does; that is what ntsync was made for.
* **Threads that really wake each other** gain little. That time is spent in the scheduler.
  `SignalObjectAndWait` wakes the other thread on the same processor now. In a second pair of runs,
  with LSW and ntsync only, it took 77 microseconds against 121; in this table there is no difference.
* **Requests to `wineserver`**, the last five rows, gain nothing in the emulated machine. Measured
  alternately in one machine, they were 15 to 40% slower through the module than through pipes
  (`LSW_PIPES=1`). On a real processor it should be the other way round, see below.
* **Everything else is as fast as with Proton**, because it is the same code: arithmetic,
  files, drawing, Direct3D.

## What the emulator can't show

With the module, a program and `wineserver` hand one processor to each other, where with pipes each
wakes the other one on another processor if one is idle. What that is worth can be measured on a real
processor without the module, by allowing the program and `wineserver` only one processor
(`taskset -c 1`). Requests through pipes on a Xeon at 2.3 GHz, itself in a virtual machine, but with
hardware virtualization; microseconds, the mean of two runs that were less than 15% apart:

| | on any processor | on one |
|---|---:|---:|
| read a registry value | 25.8 | 3.3 |
| open and close a registry key | 50.7 | 6.1 |
| create and close an event | 50.8 | 6.2 |
| post a window message, and get it back | 51.5 | 6.4 |
| open and close a file | 59.3 | 12.6 |

So nearly all of the time is spent on waking each other, and that is what the module avoids. In the
emulated machine a round trip takes the same time on one processor as on two, and changing from one
process to another costs more than on a real one.

**That the module gets close to the right column on real hardware is likely, but nobody has measured
it**: the machine with the Xeon doesn't allow loading modules. Without a hypervisor, waking another
processor is also cheaper than there.

How much of this a program notices depends on how much time it spends there. One that is
limited by the graphics card, or by its own computations, will not get faster.

## Measuring it yourself

`tests/win/bench.sh`, as root, loads the module and prints this table for the machine it runs
on. Building it takes `make` and `make -C tests/win`. `tests/win/bench.sh lsw pipes` compares the two
ways to `wineserver`, and results from real hardware are welcome.
