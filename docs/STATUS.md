# Status

What has been tested, and what has not. All of it was developed on one machine
without a graphics card and without hardware virtualization, so:

* the module has only ever run in QEMU, with software emulation of the processor,
* Direct3D has only been tested with Mesa's software renderer (lavapipe),
* **no real GPU has been tested, and only a few 3D programs, see below.**

| Part | State | Tested |
|------|-------|--------|
| Synchronization objects, completion ports in `lsw.ko` | works | own tests, the kernel's ntsync tests and a fuzzer on Linux 6.8 and 7.0, and on 7.4 with the debugging options |
| Requests to `wineserver` through `lsw.ko` | works | own tests and the fuzzer on 6.8 and 7.0, and on 7.4 with the debugging options; on 7.0 the tests of this project for objects, files, the registry, ALPC, sockets, WinRT and drivers |
| Raw NT system calls | works | 6.8, 7.0 |
| Running `.exe` and `.dll` files directly | works | 6.8, 7.0 |
| Win32 programs, 32-bit and 64-bit | works | own tests; Wine's conformance tests for ntdll and part of kernel32, see below |
| Wait completion packets | work | own tests on 6.8, 7.0 and 7.4; without the module as well |
| Local procedure calls (ALPC) | requests, datagrams, callbacks, handles, shared memory, impersonation, completion ports. No completion lists, no security contexts, not the older LPC functions | own test with clients in threads and processes, 32-bit and 64-bit, on 7.0; without the module as well |
| Windows Runtime | what desktop programs with .NET or WinUI 3 have asked for so far: error information, addresses, deferrals, the application object, dispatcher queues, settings of the user interface, languages, private message endpoints of CoreMessaging | own test, 32-bit and 64-bit, without the module |
| Consoles | the console window, consoles on a Unix terminal and pseudo consoles (`CreatePseudoConsole()`, and the `conpty.dll` that terminal programs bring along), with the usual terminal sequences: colours, styles, wide characters, the alternate screen, mouse, pasting, new sizes. No sixel graphics, no handing over to another terminal | own test that compares the screen of a pseudo console with what programs have written, 32-bit and 64-bit, without the module; Wine's console tests |
| Pipes of the Linux shell as standard input and output | do what anonymous pipes of Windows do | own test, 32-bit and 64-bit, with pipes and sockets; 27 MB through Python 3.12, Node.js 22 and `cat` of MSYS2; Git, PowerShell 7.4, ripgrep, `cmd`, without the module; the own test also with it, on 7.0 |
| Links of Linux to directories | are symbolic links for Windows programs too, with their targets. Deleting, moving and renaming them does so to the link, not to what it points to; links to files look like the files, but deleting one deletes the link. Links that point nowhere can't be seen, so a directory with one of them isn't empty and stays | own test, 32-bit and 64-bit; `rm -rf` and `ls` of MSYS2, `git clean`, Python 3.12, Node.js 22, PowerShell 7.4, `cmd`, VBScript; Wine's tests; without the module |
| Command line programs of Windows | many are there. New in LSW: `choice`, `clip`, `driverquery`, `forfiles`, `format`, `getmac`, `more`, `powercfg`, `robocopy`, `takeown`, `tree`, `tzutil`, `waitfor`, besides those for networks, drivers and tasks. `robocopy` copies one file at a time (`/MT` is accepted) and has no backup mode. Missing, among others: `bitsadmin`, `cmdkey`, `comp`, `compact`, `curl`, `mountvol`, `nslookup`, `replace`, `tracert`, `w32tm`; `wevtutil` does nothing | own test of about 260 checks, without the module; most of them also with it, on 7.0 |
| Scripts (`cscript`, `wscript`) | VBScript and JScript in `.vbs` and `.js` files, with arguments, the standard streams, time limits, events of objects and messages for errors; `Scripting.FileSystemObject`, `WScript.Shell`, `WScript.Network` and `Shell.Application` with the windows of the Explorer. Missing: `.wsf` files, encoded scripts, debuggers | own test of about 90 checks; Wine's tests, those of 12.0-rc3 for VBScript included; without the module. What Windows does was taken from its documentation, not compared |
| Compressed folders (`.zip`) | the Explorer, file dialogs and `Shell.Application` show them as folders; their files can be opened, unpacked and added. Missing: encrypted entries, compression other than Deflate (Deflate64, LZMA), moving and deleting entries, dragging them out of the window | own test through VBScript; without the module |
| Libraries that programs bring with them | are preferred to ours if they aren't from Microsoft or have no version, as mods do it with `dinput8.dll`, `version.dll` or `winhttp.dll`; no overrides are needed. Ours are always used for AMD AGS, OpenCL, CUDA, the Vulkan loader and `wpcap.dll`, since those need the driver of Windows | own test, 32-bit and 64-bit |
| C runtime (`msvcrt.dll`, `ucrtbase.dll` and the versions between) | the state of Wine 12.0-rc3 | Wine's tests; without the module |
| Languages of the user interface | the lists of preferred languages of the system, the user, the process and the thread | Wine's tests; without the module |
| Volume labels | can be read and set; the label is kept in the file `.windows-label` at the root of the drive | Wine's tests; without the module |
| Sparse files | regions without data can be made and listed. Missing: `FSCTL_SET_SPARSE` doesn't change the attributes of the file | own test, 32-bit and 64-bit; without the module |
| Package names | the functions that make, check and split full names, family names and application ids of packages; `PackageManager` and `PackageCatalog` say that there are none. No packages can be installed, so programs never have an identity | Wine's tests; without the module |
| Notifications (toasts) | from the classic XML or templates, with text, pictures, buttons, a field for a reply, choices, progress bars and updates of them; groups, tags, the history of the program, the events for clicks, and starting a program through its COM class. They go to the notification service of the desktop, or are windows of our own if there is none. Most services have no fields and lists; the program then gets the values that it set itself. Missing: pictures from the web, scheduled ones after the end of the program, a list of old ones, badges and tiles | own test of about 270 checks, 32-bit and 64-bit, on 7.0; Electron 33 without the module |
| Global hotkeys (`RegisterHotKey()`) | work while a program of Linux has the focus, if the window manager or another program hasn't taken the keys; then the function fails, as on Windows. Only on X11: under Wayland, XWayland gets the keys only for windows of its own. `GlobalHotkeys`=`N` in `HKCU\Software\Wine\X11 Driver` turns it off | own test of about 50 checks, 32-bit and 64-bit, on 7.0; PowerToys Run opens and gets the focus, without the module |
| Virtual desktops | `IVirtualDesktopManager` knows one desktop with all windows. The workspaces of the Linux desktop aren't shown to programs | Wine's test; PowerToys' FancyZones starts |
| Accounts of services | `LogonUser()` gives tokens for `SYSTEM`, `LocalService` and `NetworkService`. Services themselves still run as the user | Wine's tests, 32-bit and 64-bit; without the module |
| Services | can be made, changed and controlled by programs and with `sc`. A service that fails is started again, or a command is run, as its settings say; computers are never restarted for that. Services that others depend on don't stop before those. Who may do what with a service, its required privileges and the type of its SID are only stored and have no effect | own test, 32-bit and 64-bit, on Linux 7.0 with and 6.18 without the module; Wine's tests, without the module |
| Sockets | control data for sending and receiving (`WSASendMsg()`, `WSARecvMsg()`), among it ECN and the segmentation of datagrams, as programs with QUIC use it | Wine's tests; without the module |
| Power plans | the three of Windows and their settings can be read, changed, copied and chosen, through `powrprof.dll` and `powercfg`. **They have no effect**: the power management is the business of Linux | own test, without the module |
| Unix sockets (`AF_UNIX`) | stream sockets, also between Windows and Linux programs, for paths below the drives of the prefix. Binding relative to a directory handle is missing | own test, 32-bit and 64-bit, without the module |
| App containers | programs start in them, with the tokens, capabilities, names and directories that they expect. **They don't protect anything**: access rights ignore the container, so the sandbox of a browser is weaker than on Windows | own test, 32-bit and 64-bit, and Firefox 153, without the module |
| Touch and pen input | the functions exist and touch events of X11 arrive as pointer messages; the size of a contact is unknown, and there are no data from pens (pressure, tilt) | Wine's tests, **not with a touch screen** |
| Gestures (interaction contexts) | tapping, holding, dragging, scaling, rotating, inertia, cross slides and the mouse wheel. The distances and times are our own choice where Microsoft doesn't document them | own test, 32-bit and 64-bit, without the module |
| Direct3D 11 | works | own test, 6.8, 7.0 |
| Direct3D 12 | works | own test, 7.0. QEMU 8.2 executes an AVX2 instruction of lavapipe wrongly and the test crashes, with or without LSW, unless AVX2 is switched off |
| Direct3D 8, 9, 10 | works | own tests, 7.0 |
| DirectComposition | swap chains and surfaces that a program moves, scales, clips and stacks in its windows. From `Windows.UI.Composition`: plain colours, brushes with drawn surfaces and swap chains, inset clips, and compositors that the program commits itself. Translucent contents are mixed with what is behind them if that is a single colour, and not at all for Direct3D 12. Windows without contents of their own are transparent where nothing is shown, and only there clips have round corners. Visuals can send the mouse to another window. No rotation, effects or animations over time | own test, 32-bit and 64-bit, on 7.0, with the X11 driver; surfaces only without the module. With Wayland one visual should work, **not tested** |
| Pictures (WIC) | conversion between all pixel formats with colours, from 1 bit to floating point and CMYK, with palettes and dithering; colour transforms with ICC profiles. Scaling with all interpolation modes; which cubic curve Windows uses isn't documented. Formats with unnamed channels or YCbCr are not converted | own test, 32-bit and 64-bit, without the module; Wine's tests for the codecs |
| Property system (`propsys.dll`) | values and their conversions, memory stores, the serialized format, property changes, and descriptions of the properties that Windows documents. Schemas that programs register are ignored | own test, 32-bit and 64-bit, without the module; Wine's tests |
| List views (common controls 6) | groups in all views, with headers, footers, links, collapsing and the keyboard; the tile view. Missing: groups in lists whose items belong to the program (`LVS_OWNERDATA`), insertion marks, work areas | own test, 32-bit and 64-bit, without the module; Wine's tests |
| Buffered painting (uxtheme) | buffers of all formats with alpha, blending and excluded parts; animations between two states | own test, 32-bit and 64-bit, without the module |
| Window frames (`dwmapi.dll`) | frames that reach into the client area (`DwmExtendFrameIntoClientArea()`), as title bars of programs need them: what is painted with alpha is mixed with the frame, and the system draws the caption buttons and reacts to them. Light, dark and chosen colours. The frame doesn't show through Direct3D contents, and there are no thumbnails, no cloaking and no blurred backgrounds | own test, 32-bit and 64-bit, on 7.0 and without the module |
| Transparent windows | windows whose alpha channel the desktop uses: `DwmEnableBlurBehindWindow()`, and frames that cover a window without borders. For GDI, Direct3D 9, Direct3D 10 and 11 without the flip model, Vulkan (`VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR`) and OpenGL, also when it is turned on or off later. Needs a compositor on Linux, which all common desktops have. Not with Wayland's own driver yet | own test of about 670 checks, 32-bit and 64-bit, with GLX and EGL; PowerToys Always On Top draws its border, without the module; the own test also on 7.0 |
| Direct2D geometries | combinations, outlines, comparisons, areas, lengths, bounds, arcs, strokes (`Widen()`, hit tests, bounds) and groups. Geometry realizations, gradient meshes and ink are missing | own tests, 32-bit and 64-bit, without the module; Wine's tests for Direct2D |
| Direct2D drawing | layers, blend modes and composition; all 65 built-in effects; effects that programs define themselves (pixel, vertex and compute shaders, resource textures); colour contexts and ICC profiles with curves and a matrix (not ones with lookup tables). Microsoft doesn't publish what some photo effects compute: contrast, exposure, sepia, emboss and vignette are fitted to the pictures in its documentation; temperature and tint, highlights and shadows, sharpen, edge detection, soft chroma keys and HDR tone mapping only look alike. Command lists (as images, inputs of effects and brushes), image brushes, meshes, opacity masks, and gradients in all colour spaces work. Strokes have dashes, all kinds of ends and corners, and widths that don't depend on the transform. Smooth (antialiased) edges of shapes are missing | own tests, 32-bit and 64-bit, without the module: the pixels are compared with the documented formulas; Wine's tests for Direct2D |
| Animation Manager (`uianimation.dll`) | variables, transitions, storyboards, priorities, events and the timer. The interfaces of version 2 are missing | own test, 32-bit and 64-bit, without the module; Wine's tests |
| Shader compiler (`d3dcompiler_*.dll`) | Wine's compiler for HLSL; linking functions from libraries; reflection, with the same results as Microsoft's version for the shaders that were compared | own test for linking; Wine's tests; a comparison by hand with Microsoft's file for reflection |
| Resources in files for languages (`.mui`) | work, except for `GetFileMUIPath()` | own test, 32-bit and 64-bit, without the module |
| Fonts | Arial, Times New Roman, Courier New, Consolas, Segoe UI, Lucida Console and Microsoft Sans Serif are replaced by the Liberation fonts, with the right widths for the first three; other Windows fonts by the closest one that is installed on the host | own test, 32-bit and 64-bit; Wine's tests for DirectWrite |
| Kernel drivers that serve programs | works. Most of the documented functions for drivers are there, also those that file system filters and security programs need; missing are the transaction manager, the logs of CLFS, hardware errors (WHEA) and what is for storage controllers | own driver on 6.8 and 7.0; Wine's driver tests, without the module |
| Drivers for Microsoft's framework (KMDF) | works | own drivers for versions 1.15 to 1.33 of the framework, 32-bit and 64-bit, and ViGEmBus 1.22 (64-bit), on 7.0 |
| Plug and play drivers, installing drivers, `pnputil` | works for virtual devices and USB devices. Drivers are told about devices of others that come and go, and can report devices that they find themselves | own bus driver with devices behind it, installed from `.inf` files, an emulated USB device, and ViGEmBus and HidHide with their own installers, on 7.0 |
| USB devices (WinUSB, libusb), devices with several functions | works, with access to `/dev/bus/usb`; no streams, no power management | own test with an emulated device, 32-bit and 64-bit, and the programs that come with libusb 1.0.27, on 7.0, **not with a real device** |
| File system filters (minifilters) | work, except for mapped files; filters don't see the files that other drivers open. All documented functions of the filter manager are there; those for transactions and oplocks only say that there are none | own filter with a test of about 13500 checks, 32-bit and 64-bit, without the module, an earlier version of it also on 7.0; Microsoft's samples (passThrough, minispy, scanner, simrep and others), without the module |
| Task scheduler | works: tasks at a time or a date, on logon, at the start, when idle, on demand, with their policies, time limits and restarts, through COM, scripts and `schtasks` | own test of 172 checks, 64-bit and 32-bit, and a slower one for repeated tasks and restarts; on 7.0; Wine's tests for `taskschd`, `schedsvc` and `schtasks` without the module |
| File system drivers | WinFsp and Dokan work: drives, folders, network shares, mapped files, programs that are started from there, locks, oplocks, notifications, streams, reparse points, security. File systems for disks work too, on disks that a driver of the prefix makes. Transactions are missing | all of WinFsp's own tests that its test program runs by default, for 2.1, 32-bit and 64-bit, on a drive, in a folder and as a share; an own test of about 1150 checks on the memory file systems of WinFsp 2.1 (C and .NET) and Dokan 2.3.1 and on Dokan's mirror, as a drive, in a folder, as a removable and a network drive and as a share. With the module on 7.0, too: the own test on WinFsp's and Dokan's drives and WinFsp's share, and all of those tests of WinFsp's, 32-bit and 64-bit. For disks: Microsoft's own drivers for FAT and CDs, built from the published source code (64-bit, without the module), on images in ImDisk. The FAT driver passes the same test of 1,170 checks on FAT12, FAT16 and FAT32, from 64-bit and 32-bit programs, and `fsck.fat` finds nothing wrong afterwards; the CD driver reads discs with and without Joliet names. WinBtrfs 1.9, installed as it comes, passes 1,355 checks, from 64-bit and 32-bit programs (without the module, too). It reads what Linux has written, also compressed with zlib, LZO and Zstandard, Linux reads the same files from its disks, and `btrfs check` finds no errors. Ext2Fsd 0.71 for ext4, installed with its own setup program, passes the 295 of these checks that it is made for; its hard links, symbolic links and read-only files behave in their own way. Files, links and names survive in both directions, and `e2fsck` finds no errors. Both have also passed a round of tests with the module on 7.0 |
| Disks and CDs of drivers (`diskfs.sys`) | programs that show an image file or memory as a drive get the file systems of Windows for it: NTFS, FAT12, FAT16, FAT32 and exFAT, reading and writing; ISO 9660 with Joliet names, and UDF, reading. NTFS has sparse files, hard links, junctions and symbolic links; compressed files can be read, and are expanded where something is written. **Missing on NTFS:** other streams than the contents (`file:name`), security descriptors (everybody can do everything), encrypted files, those that Windows compresses for its own programs (`compact /exe`), and the change journal. `format` and `fmifs.dll` make NTFS, FAT and exFAT file systems. `chkdsk` is missing, and so is opening files by their number. It has nothing to do with the disks of the computer: those belong to Linux, and `format` refuses them | own driver with a disk in memory, 32-bit and 64-bit, whose file systems pass the same test of about 1200 to 1350 checks as WinFsp's, also in a virtual machine with the module; ImDisk 2.1.1 (64-bit) with images that `mkntfs`, `mkfs.fat`, `mkfs.exfat` and `genisoimage` made, where the checking programs of Linux found nothing wrong after the test and after copying files; `format` from 720 KB to 3 TB, checked by them too. The NTFS code alone: several hundred runs with thousands of random changes each, on eight layouts, also with full disks and with files that `ntfs-3g` had made, after which an own program that checks everything on the volume found no mistakes and `ntfs-3g` read the same contents; damaged volumes don't crash it. Real Windows hasn't seen any of these volumes |
| Network drivers (miniports for NDIS 4 to 6) | virtual adapters work, as VPN clients and programs for games over a virtual local network have them: addresses, routes, neighbours, DHCP, multicast groups, name servers through systemd-resolved, notifications; also through `netsh`, `route`, `arp` and `ipconfig` | OpenVPN's TAP driver 9.27, installed with its `devcon`, Wintun 0.14.1 (which many VPN clients use) through its library, and own tests that are the other end of the network, 32-bit and 64-bit, on Linux 7.0 with and 6.18 without the module. The drivers of ZeroTier (zttap300) and SoftEther VPN (Neo6) pass the same test, on Linux 7.0 with and 6.18 without the module; the programs themselves have not been tried with them. Without the module also tun2socks 2.5.2 and sing-box 1.10.7, also with its option `strict_route`, which adds filters: Linux programs reached a test server through them. IPv6 and systemd-resolved have not been tested. Drivers for NDIS 5, which programs of the time of Windows XP to 7 have: those of OpenVPN 2.1.4 (2010), 2.2.2 (2011) and tap-windows 9.9.2 (2013), pass the same test, and up to four adapters work side by side. OpenVPN 2.1.4 was installed with its own setup program, and its tunnel, without encryption, carried the traffic of a Linux program; an own driver (`tests/win/testmini.c`) has the three ways of such drivers to send and receive, with a test of about 800 checks. These on Linux 7.0 with and 6.18 without the module, except for the driver of 2011, which has only been tried without it |
| Network protocol drivers (NDIS 5 and 6) | drivers that bind to network adapters, to capture and send frames: they see the Ethernet interfaces of Linux, also when these come and go or lose their link. The frames that they send are not received by Linux itself on the same interface. They can be installed from their INF file, by their setup program or with `netcfg`. Not for Wi-Fi in monitor mode | WinPcap 4.1.3 with its own driver, 32-bit and 64-bit, `wpcap.dll` and WinDump; Win10Pcap 10.2 (both drivers); Microsoft's sample driver ndisprot; the driver SeLow of SoftEther VPN 5.02 (64-bit), installed from its INF file in the way its program does that; an own driver with an NDIS 6, an NDIS 5 and an NDIS 4 protocol (`tests/win/testprot.c`), whose test also passes with the module on Linux 7.0. The others on Linux 6.18 without the module, in a network of two machines on one; sending is slow with Win10Pcap (about 130 frames per second), because its driver gets 2.5 MB from the program for each one. The programs of Wireshark have not been tried |
| Network filter drivers (NDIS 6 light-weight filters) | drivers that are between a network adapter and everything that uses it, and can see, change, drop, delay and make up its Ethernet frames, those of Linux programs included; several drivers form a stack for each adapter. Needs Linux 6.6. They can be installed from their INF file, like protocol drivers. NDIS 5 filter drivers and intermediate drivers are missing | Microsoft's sample driver ndislwf, one and two instances, 32-bit and 64-bit: a server could be reached through them, at 500 to 600 MB/s. An own driver (`tests/win/testlwf.c`) with a test of about 7200 checks: frames that it changes, drops, copies, keeps for later and makes, in both directions; requests, events, pausing while data is transferred, adapters that come and go, two drivers in one process and in two, together with a protocol driver. That test on Linux 7.0 with and 6.18 without the module, Microsoft's driver only without |
| Network configuration (`netcfgx.dll`, `netcfg`) | setup programs can install and remove network protocols, services, filter drivers and clients, and change what is bound to what and in which order; drivers follow at once. The objects of such components (notify objects) are told about all of it. The dialogs of Windows for this are missing, and so is telling a running driver about new settings (`SendPnpReconfig`) | an own test of about 800 checks with a filter driver, a protocol driver with a notify object and a service, 32-bit and 64-bit, on Linux 7.0 with and 6.18 without the module; the INF files of Microsoft's samples ndislwf and ndisprot, and SoftEther's SeLow; Wine's test for `netcfgx` |
| Sockets for drivers (WSK) | datagrams, streams, listening, events, control data; also the IP helper functions for drivers. Not filtered by the Windows Firewall. `WskSendEx`, `WskReceiveEx` and the network module registrar (NMR) are missing | own driver with a test of about 1950 checks, 32-bit and 64-bit, on Linux 7.0 with and 6.18 without the module; WireGuard's driver (next row) |
| WireGuard's driver (WireGuard-NT 0.10.1) | works through its library `wireguard.dll`; not tried: the program WireGuard for Windows | own test, 32-bit and 64-bit, against a peer written in Python (on Linux 7.0 with and 6.18 without the module) and against the WireGuard of Linux 7.0 |
| Serial ports that a driver makes | pairs of connected ports (com0com 3.0) work: numbers for new ports, settings, timeouts, control lines, events; also `mode`. No dialogs for the settings of ports, no detection of devices behind a port | com0com with its setup program, its own tools and its uninstaller, an own test of about 280 checks at both ends, 32-bit and 64-bit, and pyserial 3.5; the installation, the own test and the command line tool also with the module, on 7.0 |
| Audio drivers | virtual sound cards work: programs find their devices next to those of Linux and can play and record there, in shared and exclusive mode, with loopback, volume and conversion of formats; devices can come and go. The driver's own volume control isn't connected to the one that programs see. **Linux programs don't see these devices**, there is no MIDI, and cards that are real hardware can't work, see interrupts and DMA below | own driver with two virtual cables, 32-bit and 64-bit, and a test that gets back what it has played bit for bit; Scream 4.0, 32-bit and 64-bit, whose packets have the right sound; Virtual Audio Driver 25.7 (with a changed `.inf` file, since its own asks for Windows 11). All of these on 6.18 without the module so far; in the emulator with the module, the test of the own driver fails because sound comes too late. With such a device as the only one, Wine's tests for `mmdevapi`, `dsound` and `winmm` pass |
| Windows Firewall | rules, groups and profiles can be added, changed and looked up, through COM, scripts and `netsh`. Rules that block apply to the Windows programs of the prefix. **Connections from outside are allowed by default**, and rules for services, packages and ICMP messages have no effect | own test of 290 checks, 32-bit and 64-bit, on Linux 7.0 and 6.8 with and 6.18 without the module; Wine's tests for `hnetcfg` |
| Windows Filtering Platform | the functions for programs: providers, sublayers, filters, callouts, sessions, transactions, notifications, security, objects that stay, events. Filters for what sockets may do (bind, listen, accept, connect) are enforced for the Windows programs of the prefix, **not for name lookups, pings and Linux programs**. Filters for packets only have an effect while a driver has a callout (next row), those of other layers have none | own test of 929 checks, 32-bit and 64-bit, IPv4 and IPv6, on Linux 7.0 and 6.8 with and 6.18 without the module. Wine's tests for `ws2_32` have the same results with and without filters |
| Drivers that look at packets (callouts) | they can read, block, change and send the IP packets that come in, go out or are forwarded, and the segments, datagrams and ICMP messages in them, those of Linux programs included. For the sockets of the prefix's Windows programs they learn which conversation a packet belongs to. No callouts for ICMP errors, for packets that Windows throws away, and for frames of the network adapter | the test program of WinDivert 2.2.2, all 241 tests, 32-bit and 64-bit; its examples `passthru`, `netdump`, `netfilter`, `webfilter` and `streamdump`; GoodbyeDPI 0.2.2, whose changes to HTTP and DNS arrived; these without the module and only IPv4. Two of Microsoft's samples, unmodified (64-bit, without the module, only IPv4): `inspect`, which allows or blocks the connections, segments and datagrams to an address, and `ddproxy`, which sends datagrams to another address and brings the answers back. An own driver with a test of about 2,600 checks for IPv4 alone, 32-bit and 64-bit, also mixed, on Linux 7.0 with the module and IPv6, and on 6.18 without both |
| Drivers that decide about connections (callouts for sockets, `ALE`) | they can allow, block, delay and redirect what the sockets of the prefix's Windows programs do, and attach data to connections. **Only TCP connections and connected datagram sockets can be redirected** | an own driver with a test of about 1,000 checks, 32-bit and 64-bit, also mixed, on Linux 7.0 with and 6.18 without the module; the socket and flow layers of WinDivert 2.2.2 |
| Drivers that look at the data of connections (stream callouts) | they can read, hold back, remove, change and add data of the TCP connections of the prefix's Windows programs, and end connections. Connections that were there before the driver's filter aren't seen, nor are those of Linux programs. If the process of the driver crashes, its connections end | an own driver with a test of about 2,030 checks, 32-bit and 64-bit, also mixed, on Linux 7.0 with the module and IPv6, and on 6.18 without both. Microsoft's sample that replaces words in connections (stmedit, 64-bit): with one callout all of 12 transfers of up to 3.5 MB are right. With its second callout, which edits while it is called, some words aren't replaced, as the sample forgets to look at data that comes after it has asked for more; with that corrected in it all 12 are right. Wine's test for sockets while a driver sees all connections: a few more failures than without, about urgent data and an error that comes late |
| Software devices, queries for device interfaces, private namespaces, the list of loaded drivers | work, with these limits: devices ignore their security descriptor and parent, queries are for interfaces only | own tests, 32-bit and 64-bit; Wine's tests for `cfgmgr32`, `setupapi` and `Windows.Devices.Enumeration` have no new failures |
| Registry callbacks of drivers | work | own driver, 32-bit and 64-bit, on 7.0; Microsoft's sample (regfltr) except for transactions, without the module |
| Ports, MSRs, PCI configuration, device memory for drivers | works if allowed, no interrupts, no DMA | own driver on 6.8 and 7.0, WinRing0 1.2 (32-bit and 64-bit) on 7.0, with devices that QEMU emulates, **not on a real machine**; PawnIO 2.2 with its installer and signed modules, so far without the module and so without hardware |
| EasyAntiCheat, BattlEye | the clients for Linux are found and passed on | with stand-ins, **not with a game** |
| Installing, uninstalling | works | Ubuntu 24.04, 7.0 |

## Programs that have been run

With the module, on Linux 7.0: 7-Zip (32-bit and 64-bit), SQLite, ripgrep, Python 3.8
(32-bit) and 3.12, Node.js 22, Go 1.23, NuGet (.NET Framework, on Wine's Mono),
PowerShell 7.4 (.NET 8), PuTTY, Notepad++, Git 2.47 for Windows with its shell (MSYS2, a relative of
Cygwin), and Electron 33 (Chromium 130, 32-bit and 64-bit) with a page that uses WebGL. LibreHardwareMonitor starts and shows its
window; whether it shows the right values can only be seen on a real machine, because the
virtual one has no sensors. Version 0.9.6, which uses PawnIO, crashes on Wine's Mono unless its network sensors are
turned off (`nicMenuItem`), because Mono lacks a function for them.

Without the module, and only as far as their first windows unless something else is said, more programs have
been run on the machine that LSW is developed on:

* Office and tools: Firefox 128 and 153 ESR (including an update of itself), Visual Studio Code 1.96, KeePassXC,
  KeePass 2, FileZilla 3.68, Transmission 4.0 (installed with its MSI), Ditto, DB Browser for SQLite, WinSCP, HeidiSQL 12.8, PeaZip 10.1, Geany 2.0, SciTE 5.5, SumatraPDF 3.5, qBittorrent 5.0, CrystalDiskInfo (finds no disks in a container), Telegram, x64dbg, Greenshot,
  WinMerge, Everything, NotepadNext, CMake 3.31, ILSpy, ShareX, ScreenToGif, Git Bash, Git GUI and gitk,
  MSYS2's terminal, WezTerm, Alacritty 0.14, Java 21 (`-version`), jadx 1.5, DbGate 5.5, mRemoteNG 1.76, RustDesk 1.3, Wireshark 4.4 (without capturing),
  Double Commander 1.1, BleachBit 4.6, WizTree 4.30, Joplin 3.1, Process Hacker 2.39, Cutter 2.3, Lite XL 2.1, Chromium 131, the Image Resizer of PowerToys 0.87 (.NET 9, WPF),
  System Informer 3.2, WinDirStat 2.2, Rufus 4.6 (its window only), AutoHotkey 2, ImHex 1.36, Flow Launcher 1.19,
  dnSpyEx 6.5, Obsidian 1.7, Mumble 1.5, SourceGit 8.43 (Avalonia), LocalSend 1.16 (Flutter), qView 6.1 (Qt),
  QuickLook 3.7 (its own icons are empty boxes), DBeaver 24.3 (Java, SWT; its main window).
* For developers and servers: Bun 1.1 and Deno 2.1 (files, child processes, an HTTP server), uv 0.5, GitHub's `gh` 2.64,
  Hugo 0.140 (builds a site), yt-dlp 2024.12 (without a download), w64devkit 2.0 (compiles C++ with GCC, debugs it with GDB, `make`), Zig 0.13
  (compiles its own language, and C for 32-bit Windows), nginx 1.27 (with several requests at a time, new settings while it runs), Redis 7.4 (built with MSYS2; also saves in the background, which needs `fork()`),
  MariaDB 11.4 (installed as a service, with several clients, over TCP and a named pipe).
* In a terminal: `cmd`, PowerShell 7.4 (installed with its MSI) with its line editor, the prompts of Python 3.12 and Node.js 22, and the shell, Vim,
  less and nano of Git for Windows, including typing, new window sizes and Ctrl+C.
* Media and graphics: VLC, mpv, MPC-HC, MPC-BE 1.8, MKVToolNix 89, LosslessCut 3.64, fre:ac 1.1, HandBrakeCLI 1.8 (encodes H.264, HEVC and AV1) and HandBrake 1.9 (.NET 8), OBS Studio 31, Audacity, GIMP 2.10 (installed with its setup program), Krita 5.2,
  Inkscape 1.4, Blender 4.2, ImageGlass 9.1 (.NET 8), paint.net 5.1 (.NET 9; painting, filling and its windows work),
  the synthesizer Surge XT 1.3 (made with JUCE, as many music programs are), LMMS 1.2 (up to its first question).
* Games and emulators: GZDoom 4.13 (in the first map of Freedoom), Celeste 64 1.1 (.NET), Shattered Pixel Dungeon 2.5 (Java), the engine LÖVE 11.5 (32-bit and 64-bit, with shaders and sound), DOSBox Staging 0.82, Cataclysm DDA 0.H (its menu), Endless Sky 0.10, DDNet 18.8, Teeworlds 0.7, Warzone 2100 4.5, the editor of Godot 4.3, Luanti 5.10, OpenTTD 14.1, ScummVM 2.9, OpenMW 0.48 (launcher and editor), DuckStation,
  Cemu 2.5, Dolphin 2412, PCSX2, PPSSPP (32-bit and 64-bit), RetroArch 1.19, xemu, Playnite, Heroic 2.15,
  Prism Launcher, the first page of Steam's setup program. OpenRCT2 gets as far as asking for the data of
  the game, OpenRA to the question whether it shall download them, osu! (lazer) to the first page of its
  setup. xemu needs a sound device.

These don't work:

* Windows Terminal, and everything else that is built on the XAML of Windows itself (`Windows.UI.Xaml`:
  UWP and WinUI 2). Wine doesn't have it, and it can't be installed.
* Programs with WinUI 3, which bring their own XAML and compositor along, are only half there. The hosts
  file editor of PowerToys 0.87 looks right, with its title bar, dialogs, buttons and menus with their shadows,
  except that icons are empty boxes. The keyboard and the mouse work.
* SyncTrayzor 1.1: Wine's Mono fails to read its settings.
* PowerToys as a whole: its main program ends right after it has started, FancyZones crashes.

3D programs, without the module and with the software renderer: the examples of Dear ImGui for Direct3D 9
and 11 (32-bit), a project in Godot 4.5.1 with its Direct3D 12 renderer, which presents through DirectComposition
(32-bit and 64-bit), and Daggerfall Unity (Unity 2019.4, Direct3D 11, 64-bit) up to its setup menu, because
the data of the game was not there.

ViGEmBus, the driver behind most programs that emulate a game controller, installs with its
own setup program. Its Xbox 360 controllers reach programs through XInput and DirectInput, its
DualShock 4 controllers through HID and DirectInput; input, rumble, lights and unplugging work,
from 32-bit and 64-bit programs.

HidHide 1.5, which hides controllers from programs, installs with its own setup program. It hides
the controllers of ViGEmBus from HID, XInput and DirectInput, except for the programs on its list.
A restart of LSW (`lsw kill`) takes the place of the reboot that it asks for.

Process Monitor 4 records what programs do with files, the registry, processes and threads, and
Process Explorer 17 shows its list of processes. Both load their own driver. Process Monitor shows no
network activity, because Wine has no event tracing. They have been run without the module so far.

DebugView 5 shows the debug messages of programs and, with "Capture Kernel", those of drivers. As on Windows,
drivers' messages below the error level have to be enabled first. WinObj 3 shows the object tree. CPU-Z 2.15
loads its driver and starts; what it reads from the hardware depends on the module's `hw` parameter. RAMMap
doesn't work: it shows the physical memory of a Windows kernel, which doesn't exist here. These have been run
without the module so far.

Scream 4.0 is a sound card that sends what it plays over the network. Its driver installs with the `devcon` that it
brings along, and a receiver on Linux gets the sound without gaps. By default it sends to a multicast address.

com0com 3.0 makes pairs of serial ports, for programs that talk to an emulated device. It installs and uninstalls
with its own setup program; its command line tool works. Its graphical one hasn't been tried.

The programs that libusb 1.0.27 for Windows brings along (`listdevs`, `testlibusb`, `xusb`, `stress_mt` and others)
find an emulated USB device, read its descriptors and talk to it.

TightVNC 2.8 installs with its MSI and runs as a service: a client sees the screen and can use the keyboard and
the mouse. Its removal works too.

The setup programs of the Visual C++ 2015-2022 runtime, 32-bit and 64-bit, run to the end.

## Wine's conformance tests

Compared with the same Wine on the stock ntsync driver, there is no test that fails
because of LSW, as far as they have been run. Three results differ from run to run and
are to be repeated on a faster machine: `ntdll:exception` on x86-64 and i386, which
depends on timing or runs out of time, and `kernel32:sync` on i386. Not run yet: the
process and mailslot tests of `kernel32`, `kernelbase`, `ws2_32`.

Wine's driver test (`ntoskrnl.exe:ntoskrnl`, x86-64) has no failures with LSW, and 17
checks that are marked as known failures of Wine now succeed. With the same Wine without
these changes 22 fail, most of them because listing the devices that have an interface
deleted those that had none in use. The tests for game controllers and other HID devices
(`dinput:hid`, `dinput:hotplug`, `hid:device`), which bring their own drivers along, have no
failures either.

With a filter on every file operation (Microsoft's minispy and swapBuffers for 64-bit,
passThrough for 32-bit), `ntdll:file`, `ntdll:directory` and `kernel32:file` have no failures that
they don't have without one. The same is true for `ntdll:reg` and `advapi32:registry` with two
registry callbacks.

Later changes to Wine were compared without the module. `advapi32:security` has the same 24 failures with and
without them, `ntdll:file` 6, `iphlpapi` 66, `dxgi:dxgi` 34. `user32:input` went from 4 failures to none,
`win32u:win32u` (x86-64) from 5 to none. Because the fonts of Windows are replaced by others, `gdi32:font` has 370
failures and `gdiplus:font` 4. `mfplat:mfplat` crashes with this version of Wine, with or without LSW.

The tests for the device tree in `cfgmgr32:cfgmgr32` are new and have not been run on Windows.

## What cannot work

Drivers and anti-cheat systems that need the real Windows kernel, and drivers that need
interrupts or DMA; see the README.

These kinds of drivers don't work yet: network drivers for NDIS 5 that filter adapters or are between two others
("intermediate" drivers), filters for keyboards and mice, drivers for Kernel Streaming (AVStream) and for the User-Mode Driver Framework (UMDF).

Tasks of the task scheduler run only while a program runs in the prefix, because nothing of
Windows is there otherwise; those that ask for it are caught up on at the next start. Tasks that
start on an event of the event log, when a session is locked or unlocked, or through a COM object
are stored but don't run. `lsw sc config Schedule start= disabled` turns the scheduler off.
