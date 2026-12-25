# What it gains

**These numbers come from an emulated processor.** They were measured with
`tests/win/bench.sh` in QEMU without hardware virtualization, on Linux 7.0, with the same
Wine binary for all four columns. Everything is many times slower there than on a real
machine, and not evenly so: system calls, atomic instructions and context switches do not
cost what they cost on hardware, relative to each other. Read them as "this path has become
shorter", not as a factor to expect. Nobody has measured a game, or anything on real
hardware, yet.

Microseconds per operation, the mean of two runs; single values varied by up to 45%.

| | LSW | ntsync | fsync | wineserver |
|---|---:|---:|---:|---:|
| `SetEvent` | 2.9 | 4.3 | 2.7 | 182 |
| `SetEvent`, `WaitForSingleObject` | 4.7 | 10.8 | 10.1 | 376 |
| `WaitForSingleObject` with timeout 0, not signaled | 2.7 | 8.3 | 3.2 | 242 |
| acquire and release a mutex | 5.1 | 11.8 | 10.0 | 368 |
| release and acquire a semaphore | 4.9 | 11.6 | 9.1 | 383 |
| `WaitForMultipleObjects`, any of 8 | 7.1 | 21.9 | 11.0 | 379 |
| wake another thread and be woken by it | 147 | 160 | 140 | 469 |
| the same with `SignalObjectAndWait` | 192 | 166 | 176 | 496 |
| post to a completion port, and get it back | 13.3 | 388 | 435 | 333 |
| look into an empty completion port | 3.0 | 8.4 | 2.8 | 167 |
| wake another thread through a completion port | 162 | 780 | 797 | 477 |
| `NtSetEvent` from `ntdll.dll` | 2.3 | 4.2 | 2.3 | 161 |
| `NtSetEvent` with a `syscall` instruction of the program's own | 4.1 | 102 | 69.4 | 307 |
| read 16 bytes of a file | 12.7 | 16.9 | 14.6 | 11.5 |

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
* **Threads that really wake each other** gain nothing. That time is spent in the scheduler.
  `SignalObjectAndWait` was even slower than with ntsync in both runs.
* **Everything else is as fast as with Proton**, because it is the same code: arithmetic,
  files, drawing, Direct3D.

How much of this a program notices depends on how much time it spends there. One that is
limited by the graphics card, or by its own computations, will not get faster.

## Measuring it yourself

`tests/win/bench.sh`, as root, loads the module and prints this table for the machine it runs
on. Building it takes `make` and `make -C tests/win`.
