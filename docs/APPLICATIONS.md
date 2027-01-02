# Applications that have been run

What was run, with which build, and how to run it again.  Each row is a
measurement of one revision on one machine, not a promise for another build.
None of it is in CI: the suite below is too large for the nightly, and the runs
are periodic and by hand.

## FFmpeg's FATE suite, cross-compiled for Windows

FFmpeg's own test suite, FATE, cross-compiled for 64-bit Windows with mingw-w64
and run through `bju`.  This is FATE's sample-free selection, not the whole of
the suite: `SAMPLES` was not set, so FATE printed "only a subset of the fate
tests will be run because SAMPLES is not specified" and selected 4,358 tests.
4,354 of them ran, 4,352 passed, 2 failed, and 4 were never started.

The two failures were `lavf-mxf` and `hlsenc-program`, and each of their `.rep`
files carries the same error: `wine client error:0: recvmsg: Connection reset
by peer`.  Without a program of the prefix running, its `wineserver` ends and the
services it started go with it, so the next program a test runs meets a reset
connection.  That is the cause the commands suite of `tests/win/run.sh` guards
against, with a keeper that `tests/win/commands.py` starts for each test so the
prefix's server stays up (commits `5139de6` and `f3ddfeb`).  It is the prefix's
server going away in the middle of a test, not a difference in FFmpeg or in the
Windows API.

The four that were never started are `seek-lavf-mxf`,
`concat-demuxer-simple1-lavf-mxf`, `concat-demuxer-extended-lavf-mxf` and
`concat-demuxer-chapters-lavf-mxf`.  Each of them depends on `fate-lavf-mxf`
(`tests/fate/seek.mak` and `tests/fate/concatdec.mak`), so when that test
failed, `make -k` skipped them rather than run them: they have no `.rep` file
in the `bju` pass, and they do in the `LSW_DISABLE=1` pass below.

| | |
|---|---|
| LSW | 0.1.0, the module at ABI 1, `bju` from `/opt/lsw/current` |
| FFmpeg | `N-131267-g9394096ec4`, the `9.1.git` of commit `9394096ec4` |
| cross compiler | `x86_64-w64-mingw32-gcc` 16.2.0 (mingw-w64), with `nasm` |
| configured with | `./configure --arch=x86_64 --target-os=mingw32 --cross-prefix=x86_64-w64-mingw32- --extra-ldflags=-static --target-exec=bju` |
| linked | statically: the `.exe` files import only Windows' own DLLs, not `libgcc_s_seh-1.dll` or `libstdc++-6.dll` |
| selected | 4,358 tests, the selection FATE makes when `SAMPLES` is not set |
| run | `make -k -j"$(nproc)" fate`, with `bju` as the executor of each test program, on the machine itself with `lsw.ko` loaded; 58 minutes |
| results | 4,354 reports: 4,352 passed and 2 failed; 4 not run because `lavf-mxf` failed |

The counts belong to that selection and to that revision: with the external
fate-suite, or with another build of FFmpeg, they are different.

Of the two failures, the reference for `lavf-mxf` holds three blocks of three
lines (nine lines), one for each sub-run of `lavf_container_timecode`: nodrop,
drop and plain.  The run produced the second and third blocks (six lines), so
only the first block is missing — md5 `1643ba98725eef66497c16d925d59a97`, size
`526393` bytes, `CRC=0x8dddfaab` — which is the nodrop sub-run that met the
reset.  The diff FATE prints shows only that block deleted because its
trailing context reaches into the second block; the third block is unchanged
and not shown.  `hlsenc-program` printed none of the six lines it should.

To reproduce it:

```sh
git clone https://git.ffmpeg.org/ffmpeg.git
cd ffmpeg
git checkout 9394096ec4
./configure --arch=x86_64 --target-os=mingw32 \
	--cross-prefix=x86_64-w64-mingw32- \
	--extra-ldflags=-static --target-exec=bju
make -k -j"$(nproc)" fate
```

The tools this needs that a Linux machine does not usually have are the cross
compiler and `nasm`: `x86_64-w64-mingw32-gcc`, `x86_64-w64-mingw32-g++` and
`nasm`.  `bju` must be on `PATH`, and the prefix it uses (the default one unless
`LSW_PREFIX` or `WINEPREFIX` says otherwise) must be able to start a program.
No `SAMPLES` is needed for the selection above.

A `bju session` keeps the prefix's server up for the whole suite.  On
2027-01-02 the two failing tests were run under a session, with a temporary
prefix and `bju v0.1.3` built from `c8eb0d2`, against a Wine 11.0 tree with the
`wineusb.sys` descriptor fix (`a03cef7`,
`patches/wine/1161-wineusb.sys-Read-the-descriptors-of-a-device-again.patch`;
the installed 0.1.0 tree did not have it), with the `lsw` module at ABI 1
loaded.  The serial command

```sh
make fate-lavf-mxf fate-hlsenc-program
```

passed both tests in 2.8 s: `tests/data/fate/lavf-mxf.rep` and
`tests/data/fate/hlsenc-program.rep` both have status `0` (`lavf-mxf:0::`,
`hlsenc-program:0::`).  The complete 4,358-test suite was not rerun under a
session; the only complete second pass measured is the `LSW_DISABLE=1` one,
which ran all 4,358 tests without the module and passed all of them.

For a full run under a session, with an isolated prefix:

```sh
tmp=$(mktemp -d)
export HOME=$tmp XDG_DATA_HOME=$tmp/data XDG_CONFIG_HOME=$tmp/config \
	XDG_CACHE_HOME=$tmp/cache XDG_RUNTIME_DIR=$tmp/run
mkdir -p "$XDG_RUNTIME_DIR" && chmod 700 "$XDG_RUNTIME_DIR"
bju create fate
export LSW_PREFIX=$XDG_DATA_HOME/lsw/prefixes/fate
bju session start fate
make -k -j"$(nproc)" fate
bju session stop fate
```

With `LSW_DISABLE=1` the same suite runs without the module.

## HandBrake 1.12

HandBrake 1.12.0.0 (build `d565485a636f021ae0807b0fa9ad765feac35bd3`) runs under
LSW.  It is a .NET application: `HandBrake.exe` asks for `net10.0` and
`Microsoft.WindowsDesktop.App`, which is WPF, and the run had the .NET 10
Desktop Runtime 10.0.16 for x64 installed in the prefix.  The GUI run is the
program starting and running, not a measured encode.

```sh
# the x86_64 Windows GUI build from https://handbrake.fr/downloads.php: unpack
# it into a directory of its own
bju windowsdesktop-runtime-10.0.16-win-x64.exe   # if the prefix has no .NET 10
bju HandBrake.exe                                # from that directory
```

A measured encode was run with `HandBrakeCLI.exe` 1.12.0 from the official
`HandBrakeCLI-1.12.0-win-x86_64.zip` (SHA-256
`1b2e6b7dbd78e434d681a5171f779358ea0b4b73392fc182804c146bd37af4b7`;
`HandBrake 1.12.0 (2026122000) - MinGW x86_64`), not the GUI.  The CLI needs no
.NET runtime.  On 2027-01-02, with `bju v0.1.3` built from `c8eb0d2`, a Wine
11.0 tree with the `wineusb.sys` descriptor fix (`a03cef7`), the `lsw` module at
ABI 1 loaded, a temporary prefix and its session running:

```sh
# 2-second 320x240 30 fps mpeg4/mp2 clip, made by the same ffmpeg.exe build
bju ffmpeg.exe -hide_banner -loglevel error \
	-f lavfi -i testsrc2=size=320x240:rate=30 \
	-f lavfi -i sine=frequency=440:sample_rate=48000 \
	-t 2 -c:v mpeg4 -q:v 3 -c:a mp2 -b:a 128k -y clip.avi
bju HandBrakeCLI.exe -i clip.avi -o output.mp4 --preset "Very Fast 480p30"
```

The clip was 388,586 bytes (SHA-256
`6fb43826385909bbed3be03a0ea63441257c8f3cf04a85bf54f3a3a3a5cf79b0`).  The
encode exited 0 in 1.13 s wall, 0.465 s user, 0.154 s system, and wrote 121,258
bytes (SHA-256
`5ba59b30023729203704a330e3c57249e9108e81a6670e09e120e9981ce4980d`; a second
run gave the same encoded stream hashes with a different MP4 file hash, from
container metadata).  HandBrake's log reports 60 video frames in and out,
H.264 Main level 3.1 from x264 (77,236 bytes), AAC 48 kHz mono at 156 kbps
(40,386 bytes) and no decoder errors; `ffprobe.exe` reports H.264 320x240 at
30 fps, AAC 48 kHz mono, 2.016 s.  This is a short synthetic clip, not a
real-world encode benchmark.
