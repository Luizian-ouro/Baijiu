# The demo video

[lsw-demo.mp4](lsw-demo.mp4), two minutes, without sound.

| | |
|---|---|
| 0:04 | the module is loaded, `lsw status` |
| 0:13 | a program is compiled for Windows and started from the shell |
| 0:23 | a pipe, a 32-bit program, a function in a DLL |
| 0:36 | a kernel driver for Windows: `tests/win/driver.c` installs `testdrv.c` and tests it |
| 0:47 | Notepad++ and PowerShell 7 |
| 0:59 | Krita |
| 1:11 | the driver ViGEmBus plugs in a game controller |
| 1:28 | SuperTuxKart, Direct3D 9 |
| 1:46 | Dear ImGui with Direct3D 11, Godot with Direct3D 12 |

## How it was recorded

* **The terminal** is what `script` recorded in a virtual machine with Linux 7.0, where `lsw.ko` was
  loaded. The machine was emulated, without hardware virtualization, and many times slower than a
  real one. The video shows the recorded output without the waiting times, and lets the commands
  appear as if they were typed. Nothing in the output was changed.
* **Everything after it** was filmed in real time, on a machine that can't load kernel modules. So
  the module isn't used there: programs run as they do on any kernel without it. What programs show is
  the same with the module.
* That machine has no graphics card. Vulkan is lavapipe there, which draws with the processor, four
  cores in this case. The frame rates say nothing about a real graphics card.
* The mouse and the keyboard were moved by a script, and SuperTuxKart drove by itself. The program that
  moves the sticks of the virtual controller was written for the video.

The video shows no comparison of speed, because nobody has measured one on real hardware yet.
[BENCHMARKS.md](../BENCHMARKS.md) has the numbers there are.

## Programs in the video

[Notepad++](https://notepad-plus-plus.org) 8.7.5 (GPL),
[PowerShell](https://github.com/PowerShell/PowerShell) 7 (MIT),
[Krita](https://krita.org) 5.2.6 (GPL),
[ViGEmBus](https://github.com/nefarius/ViGEmBus) (BSD),
[Dear ImGui](https://github.com/ocornut/imgui) 1.91.6 (MIT),
[Godot](https://godotengine.org) 4.5.1 (MIT),
[SuperTuxKart](https://supertuxkart.net) 1.4 (GPL). The track in SuperTuxKart is "Hacienda" by
Jean-Manuel Clémençon, with work by others, under
[CC BY-SA 3.0](https://creativecommons.org/licenses/by-sa/3.0/) and other free licences, which the game's
`licenses.txt` and the track's `License.txt` list.
