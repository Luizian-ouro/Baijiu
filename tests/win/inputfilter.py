#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""inputfilter.py <lsw> <inputfilter.exe>: drivers that filter the keyboard and the mouse.

The program asks for keys and motion, and gets them from xdotool.  Needs an X server and xdotool."""
import subprocess
import sys
import time


def main():
    program = subprocess.Popen(sys.argv[1:3] + ["--with-input"] + sys.argv[3:], stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, text=True, bufsize=1)
    for line in program.stdout:
        line = line.rstrip("\r\n")
        if not line.startswith("do "):
            print(line, flush=True)
            continue
        args = line.split()[1:]
        if args[0] == "focus":
            # there may be no window manager that would do it
            for _ in range(100):
                found = subprocess.run(["xdotool", "search", "--onlyvisible", "--name", "^lsw input$"],
                                       stdout=subprocess.PIPE, text=True).stdout.split()
                if found:
                    break
                time.sleep(0.1)
            args = ["windowfocus", "--sync", found[0]]
        if args[0] == "position":
            place = subprocess.run(["xdotool", "getmouselocation", "--shell"], stdout=subprocess.PIPE, text=True).stdout
            answer = " ".join(value.split("=")[1] for value in place.split()[:2])
        else:
            subprocess.run(["xdotool", *args], check=True)
            answer = "done"
        program.stdin.write(answer + "\n")
    return program.wait()


sys.exit(main())
