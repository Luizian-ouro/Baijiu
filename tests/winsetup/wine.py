#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Stands in for Wine in tests/winsetup.sh

It makes a prefix with the DLLs and fonts of $LSW_ROOT, imports files for regedit
into the registry's files, and registers DLLs: what regsvr32 does depends on the
words after "text=" with which mkimage.py has made the DLL.
"""
import os
import re
import shutil
import sys
import time

root, prefix = os.environ["LSW_ROOT"], os.environ["WINEPREFIX"]
windows = os.path.join(prefix, "drive_c/windows")
HIVES = {"HKEY_LOCAL_MACHINE": "system.reg", "HKEY_CURRENT_USER": "user.reg"}


def read_hive(name):
    """key -> {value: data}, all as in the file"""
    keys, key = {}, None
    with open(os.path.join(prefix, name)) as f:
        for line in f.read().split("\n")[2:]:
            if line.startswith("["):
                key = keys.setdefault(line[1:line.rindex("]")], {})
            elif line[:1] in ('"', "@"):
                value, _, data = line.partition("=")
                key[value] = data
    return keys


def write_hive(name, keys):
    with open(os.path.join(prefix, name + ".new"), "w") as f:
        f.write("WINE REGISTRY Version 2\n;; made by a test\n")
        for key in sorted(keys):
            f.write("\n[%s] 1700000000\n#time=1\n" % key)
            f.writelines("%s=%s\n" % v for v in sorted(keys[key].items()))
    os.rename(os.path.join(prefix, name + ".new"), os.path.join(prefix, name))


def set_value(hive, key, name, data):
    keys = read_hive(hive)
    keys.setdefault(key.replace("\\", "\\\\"), {})[name] = data
    write_hive(hive, keys)


def is_wines(path):
    with open(path, "rb") as f:
        return f.read(80)[64:69] == b"Wine "


def update():
    """what wineboot does: its own files are renewed, those of others stay"""
    stamp, now = os.path.join(prefix, ".update-timestamp"), str(int(os.stat(os.path.join(root, "share/wine/wine.inf")).st_mtime))
    if os.path.exists(stamp):
        with open(stamp) as f:
            if f.read() == now:
                return
    os.makedirs(windows, exist_ok=True)
    with open(stamp, "w") as f:
        f.write(now)
    if os.path.exists(os.path.join(root, "slow")):
        time.sleep(1)
    for source, target in (("i386", "syswow64"), ("x86_64", "system32")):
        os.makedirs(os.path.join(windows, target), exist_ok=True)
        for name in os.listdir(os.path.join(root, "lib/wine", source + "-windows")):
            to = os.path.join(windows, target, name)
            if not os.path.exists(to) or is_wines(to):
                shutil.copy(os.path.join(root, "lib/wine", source + "-windows", name), to)
    os.makedirs(os.path.join(windows, "Fonts"), exist_ok=True)
    for name in os.listdir(os.path.join(root, "share/wine/fonts")):
        if not os.path.exists(os.path.join(windows, "Fonts", name)):
            shutil.copy(os.path.join(root, "share/wine/fonts", name), os.path.join(windows, "Fonts"))
    if not os.path.exists(os.path.join(prefix, "system.reg")):
        fonts = r"Software\\Microsoft\\Windows NT\\CurrentVersion\\Fonts"
        write_hive("system.reg", {fonts: {'"Arial (TrueType)"': '"arial.ttf"'},
                                  r"Software\\Classes\\CLSID\\{xml}\\InprocServer32":
                                  {"@": r'"C:\\windows\\system32\\msxml3.dll"', '"Vendor"': r'"W\xefne"',
                                   '"Path"': r'str(2):"%x%\\a"', '"Data"': "hex:01,02"}})
        write_hive("user.reg", {r"Software\\Wine\\DllOverrides": {'"msxml6"': '"builtin"'}})
    # another library has this class too, and only those of Wine are registered
    ours = is_wines(os.path.join(windows, "system32/msxml3.dll"))
    set_value("system.reg", r"Software\Classes\Msxml2.DOMDocument", "@", '"msxml3"' if ours else '"msxml2"')


def regedit(path):
    with open(path, encoding="utf-16") as f:
        lines = f.read().split("\n")
    assert lines[0] == "Windows Registry Editor Version 5.00"
    hives = {name: read_hive(name) for name in HIVES.values()}
    for line in lines[1:]:
        if line.startswith("["):
            delete = line[1] == "-"
            hive, _, key = line[1 + delete:-1].partition("\\")
            keys, key = hives[HIVES[hive]], key.replace("\\", "\\\\")
            if delete:
                for k in [k for k in keys if (k + "\\\\").startswith(key + "\\\\")]:
                    del keys[k]
            else:
                keys.setdefault(key, {})
        elif line:
            name, data = re.fullmatch(r'(@|"(?:[^"\\]|\\.)*")=(.*)', line).groups()
            name = "".join(c if c < "\x7f" else "\\x%x" % ord(c) for c in name)
            text = re.fullmatch(r"hex\(([127])\):(.*)", data)
            if text:    # as wineserver writes it
                data = bytes.fromhex(text[2].replace(",", "")).decode("utf-16-le")[:-1]
                data = "".join(c if c < "\x7f" else "\\x%x" % ord(c) for c in data.replace("\\", "\\\\").replace('"', '\\"'))
                data = ("" if text[1] == "1" else "str(%s):" % text[1]) + '"%s"' % data
            if data == "-":
                keys[key].pop(name, None)
            else:
                keys[key][name] = data
    for name, keys in hives.items():
        write_hive(name, keys)


def regsvr32(path):
    name = path.split("\\")[-1]
    path = os.path.join(windows, *path.split("\\")[2:])
    override = re.findall(r"(?:^|;)%s=([^;]*)" % re.escape(name.replace(".dll", "")), os.environ["WINEDLLOVERRIDES"])
    wine = is_wines(path)
    with open(os.path.join(prefix, "loaded"), "a") as f:
        f.write("%s %s %s\n" % (path[len(windows) + 1:], "wine" if wine else "windows", (override or ["-"])[0]))
    with open(path, "rb") as f:
        data = f.read()
    if b"noload\0" in data:
        return 3
    if b"\0DllRegisterServer\0" not in data:
        return 4
    if b"slow\0" in data:
        time.sleep(30)
    key = r"Software\Classes\CLSID\{%s}\InprocServer32" % name.split(".")[0].replace("msxml3", "xml")
    set_value("system.reg", key, "@", r'"C:\\windows\\system32\\%s"' % name)
    if name == "msxml3.dll":
        set_value("system.reg", r"Software\Classes\Msxml2.DOMDocument", "@", '"msxml3"')
    if not wine:
        set_value("system.reg", key + "\\More", '"Native"', "dword:00000001")
    return 5 if b"fails\0" in data else 0


def main(args):
    if args[0] == "cmd":
        update()
        return 0
    if args[0] == "regedit":
        return regedit(os.path.join(windows, args[2].split("\\")[-1]))
    if args[0].endswith("regsvr32.exe"):
        return regsvr32(args[2])
    return 1


sys.exit(main(sys.argv[1:]))
