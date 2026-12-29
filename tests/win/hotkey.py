#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""hotkey.py <lsw> <hotkey.exe>: hotkeys of Windows programs while a Linux program has the focus.

Needs an X server, xdotool and xev."""
import ctypes
import os
import queue
import re
import subprocess
import sys
import threading
import time

ALT, CONTROL, SHIFT, WIN, NOREPEAT = 1, 2, 4, 8, 0x4000
SLOW = float(os.environ.get("SLOW", "1"))
checks = failures = 0


def check(what, got, expected):
    global checks, failures
    checks += 1
    if "VERBOSE" in os.environ:
        print(f"{what}: {got!r}", flush=True)
    if got != expected:
        failures += 1
        print(f"{what}: {got!r}, expected {expected!r}", flush=True)


class Program:
    def __init__(self, args):
        self.process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.DEVNULL, text=True, bufsize=1)
        self.lines = queue.Queue()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.process.stdout:
            self.lines.put(line.strip())

    def expect(self, prefix, seconds=300):
        """wait for a line that starts like this"""
        end = time.time() + seconds
        while True:
            line = self.lines.get(timeout=max(0.1, end - time.time()))
            if line.startswith(prefix):
                return line

    def get(self, seconds=1.0):
        """everything until nothing arrives any more; keys repeat for ever"""
        lines = []
        end = time.time() + 5 * SLOW
        try:
            while time.time() < end:
                lines.append(self.lines.get(timeout=seconds * SLOW))
        except queue.Empty:
            pass
        return lines

    def command(self, line):
        self.process.stdin.write(line + "\n")
        return self.expect(line.split()[0], 60)


def focus_window(name):
    """there may be no window manager that would do it"""
    for _ in range(100):
        found = subprocess.run(["xdotool", "search", "--onlyvisible", "--name", f"^{name}$"],
                               stdout=subprocess.PIPE, text=True).stdout.split()
        if found:
            break
        time.sleep(0.1)
    time.sleep(0.5 * SLOW)
    xdotool("windowfocus", "--sync", found[0])
    time.sleep(0.5 * SLOW)


class Windows(Program):
    def __init__(self, lsw, exe, name):
        super().__init__([lsw, exe, name])
        self.name = name
        self.expect("ready")

    def focus(self):
        self.command("focus")
        focus_window(self.name)
        self.get(0.3)


class Xev(Program):
    """a Linux program that prints the keys that it gets"""
    def __init__(self):
        super().__init__(["xev", "-event", "keyboard", "-event", "focus", "-name", "lsw xev",
                          "-geometry", "200x100+400+300"])

    def focus(self):
        focus_window("lsw xev")
        self.get(0.3)

    def keys(self):
        """the names of the keys that were pressed"""
        press, keys = False, []
        for line in self.get(0.5):
            if line.startswith(("KeyPress", "KeyRelease")):
                press = line.startswith("KeyPress")
            m = re.search(r"\(keysym 0x[0-9a-f]+, (\w+)\)", line)
            if m and press:
                keys.append(m.group(1))
        return keys


class Switcher(threading.Thread):
    """takes a key like the window managers do for Alt+Tab: it has the keyboard until Alt is released"""
    PRESS, RELEASE, MOD1 = 2, 3, 8

    class KeyEvent(ctypes.Structure):
        _fields_ = [("type", ctypes.c_int), ("serial", ctypes.c_ulong), ("send_event", ctypes.c_int),
                    ("display", ctypes.c_void_p), ("window", ctypes.c_ulong), ("root", ctypes.c_ulong),
                    ("subwindow", ctypes.c_ulong), ("time", ctypes.c_ulong), ("pos", ctypes.c_int * 4),
                    ("state", ctypes.c_uint), ("keycode", ctypes.c_uint), ("same_screen", ctypes.c_int),
                    ("pad", ctypes.c_long * 24)]

    def __init__(self, key):
        super().__init__(daemon=True)
        self.x11 = x11 = ctypes.CDLL("libX11.so.6")
        x11.XOpenDisplay.restype = ctypes.c_void_p
        x11.XDefaultRootWindow.restype = x11.XStringToKeysym.restype = ctypes.c_ulong
        self.display = ctypes.c_void_p(x11.XOpenDisplay(None))
        self.root = ctypes.c_ulong(x11.XDefaultRootWindow(self.display))
        self.alt = self.keycode(b"Alt_L")
        self.used = 0
        x11.XGrabKey(self.display, self.keycode(key), self.MOD1, self.root, 0, 1, 1)
        x11.XSync(self.display, 0)

    def keycode(self, name):
        return self.x11.XKeysymToKeycode(self.display, ctypes.c_ulong(self.x11.XStringToKeysym(name)))

    def run(self):
        event = self.KeyEvent()
        while True:
            self.x11.XNextEvent(self.display, ctypes.byref(event))
            if event.type == self.PRESS and not self.used:
                self.x11.XGrabKeyboard(self.display, self.root, 0, 1, 1, ctypes.c_ulong(0))
                self.used = 1
            elif event.type == self.RELEASE and event.keycode == self.alt:
                self.x11.XUngrabKeyboard(self.display, ctypes.c_ulong(0))
                self.x11.XSync(self.display, 0)


def xdotool(*args):
    subprocess.run(["xdotool", *args], check=True)


def main():
    lsw, exe = sys.argv[1:3]
    program = Windows(lsw, exe, "lsw hotkeys")
    xev = Xev()

    def reg(number, modifiers, vkey, window=0):
        return program.command(f"reg {number} {modifiers:x} {vkey:x} {window}")

    check("Ctrl+Alt+K", reg(1, CONTROL | ALT, ord("K")), "reg 1 0")
    check("F8", reg(2, 0, 0x77, 1), "reg 1 0")
    check("Ctrl+Shift+F8", reg(3, CONTROL | SHIFT, 0x77), "reg 1 0")
    check("Win+J", reg(4, WIN | NOREPEAT, ord("J")), "reg 1 0")
    check("Ctrl+5 of the keypad", reg(5, CONTROL, 0x65), "reg 1 0")
    check("the same again", reg(6, CONTROL | ALT, ord("K")), "reg 0 1409")

    def keys(*args, kinds="hotkey"):
        xdotool("key", *args)
        return [line for line in program.get() if line.startswith(kinds)]

    # a Linux program has the focus
    xev.focus()
    check("state", program.command("state"), "state")
    check("ctrl+alt+k", keys("ctrl+alt+k"), ["hotkey 1 3 4b 0"])
    check("state afterwards", program.command("state"), "state")
    check("F8", keys("F8"), ["hotkey 2 0 77 1"])
    check("ctrl+shift+F8", keys("ctrl+shift+F8"), ["hotkey 3 6 77 0"])
    check("super+j", keys("super+j"), ["hotkey 4 8 4a 0"])
    check("keys of the Linux program", [k for k in xev.keys() if k in ("k", "K", "j", "F8")], [])
    check("others", keys("k", "ctrl+k", "alt+F8", "a"), [])
    check("others in the Linux program", [k for k in xev.keys() if k in ("k", "a", "F8")], ["k", "k", "F8", "a"])
    check("state in the end", program.command("state"), "state")

    # locks don't matter, but the keypad has other keys with NumLock
    for lock in ("Caps_Lock", "Num_Lock"):
        xdotool("key", lock)
        check(f"ctrl+alt+k with {lock}", keys("ctrl+alt+k"), ["hotkey 1 3 4b 0"])
        check(f"ctrl+keypad with {lock}", keys("ctrl+KP_Begin"),
              ["hotkey 5 2 65 0"] if lock == "Num_Lock" else [])
        xdotool("key", lock)
    check("ctrl+keypad", keys("ctrl+KP_Begin"), [])

    # the order in which the keys are released
    xdotool("keydown", "ctrl", "keydown", "alt", "keydown", "k")
    check("pressed", set(program.get()), {"hotkey 1 3 4b 0"})
    check("state while pressed", program.command("state"), "state 11 12")
    xdotool("keyup", "alt")
    time.sleep(0.5 * SLOW)
    check("state without Alt", program.command("state"), "state 11")
    xdotool("keyup", "k", "keyup", "ctrl")
    program.get()
    check("state after that", program.command("state"), "state")

    # auto-repeat
    xdotool("keydown", "F8")
    time.sleep(1.5)
    xdotool("keyup", "F8")
    lines = program.get()
    check("F8 repeats", len(lines) > 2 and set(lines) == {"hotkey 2 0 77 1"}, True)
    xdotool("keydown", "super", "keydown", "j")
    time.sleep(1.5)
    xdotool("keyup", "j", "keyup", "super")
    check("Win+J doesn't", program.get(), ["hotkey 4 8 4a 0"])

    # another program of the same and of another kind has the key
    second = Windows(lsw, exe, "lsw more hotkeys")
    check("in another program", second.command(f"reg 1 {CONTROL | ALT:x} {ord('K'):x} 0"), "reg 0 1409")
    check("another key there", second.command(f"reg 1 {CONTROL | ALT:x} {ord('L'):x} 0"), "reg 1 0")
    xev.focus()
    check("ctrl+alt+l", keys("ctrl+alt+l"), [])
    check("ctrl+alt+l in the other", second.get(), ["hotkey 1 3 4c 0"])
    second.focus()
    check("ctrl+alt+k while a Windows program has the focus", keys("ctrl+alt+k"), ["hotkey 1 3 4b 0"])
    lines = second.get()
    check("nothing is left pressed there", second.command("state"), "state")
    check("and it doesn't get the key", [line for line in lines if line.startswith(("key down 4b", "syscommand"))], [])
    second.process.stdin.write("quit\n")
    second.process.wait(60)
    xev.focus()
    xev.keys()
    check("after the end of the program", keys("ctrl+alt+l"), [])
    check("the key is free again", "l" in xev.keys(), True)

    # the program itself has the focus
    program.focus()
    check("own F8", keys("F8"), ["hotkey 2 0 77 1"])
    check("own ctrl+alt+k", keys("ctrl+alt+k"), ["hotkey 1 3 4b 0"])
    check("own state", program.command("state"), "state")
    lines = keys("x", kinds="key")
    check("own other key", lines, ["key down 58", "key up 58"])

    # Alt opens the menu when it is pressed alone, but not when the window manager took the other key
    switcher = Switcher(b"F9")
    switcher.start()
    check("Alt alone", keys("alt", kinds="syscommand"), ["syscommand f100"])
    lines = keys("alt+F9", kinds=("key", "syscommand"))
    check("the key was taken", switcher.used, 1)
    check("Alt+key of the window manager", [line for line in lines if line in ("key down 78", "syscommand f100")], [])
    check("Alt is released", "released" if "key up 12" in lines else lines, "released")
    check("state after that", program.command("state"), "state")
    check("Alt alone again", keys("alt", kinds="syscommand"), ["syscommand f100"])

    # changing and giving back hotkeys
    check("another key for 1", reg(1, CONTROL | ALT, ord("M")), "reg 1 0")
    check("unregister 2", program.command("unreg 2 1"), "unreg 1 0")
    check("unregister 2 again", program.command("unreg 2 1"), "unreg 0 1419")
    check("a window that is destroyed", program.command("child"), "child 1")
    xev.focus()
    xev.keys()
    check("keys that are free", keys("ctrl+alt+k", "F8", "F7"), [])
    check("they are", [k for k in xev.keys() if k in ("k", "F8", "F7")], ["k", "F8", "F7"])
    check("ctrl+alt+m", keys("ctrl+alt+m"), ["hotkey 1 3 4d 0"])
    check("ctrl+shift+F8 is still there", keys("ctrl+shift+F8"), ["hotkey 3 6 77 0"])

    # a keyboard hook sees everything
    check("hook", program.command("hook"), "hook 1")
    xdotool("key", "ctrl+alt+m")
    lines = program.get()
    check("the hook's keys", [line for line in lines if line.startswith("hook down")],
          ["hook down a2", "hook down a4", "hook down 4d"])
    check("released for the hook", sorted(line for line in lines if line.startswith("hook up")),
          ["hook up 4d", "hook up a2", "hook up a4"])

    # the keys move
    program.process.stdin.write("quit\n")
    check("exit code", program.process.wait(60), 0)
    xev.process.terminate()
    print(f"hotkey: {checks} checks, {failures} failures")
    return min(failures, 100)


sys.exit(main())
