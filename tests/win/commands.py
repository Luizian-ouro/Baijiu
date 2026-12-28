#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Command line programs that come with Windows.

usage: commands.py <lsw> [test...]

LSW_TESTS is the directory with fileop64.exe and fileop32.exe.
"""
import faulthandler
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time

# where it was when the time was up
faulthandler.register(signal.SIGTERM, chain=True)

lsw = sys.argv[1]
failures = checks = 0


def check(condition, text):
    global failures, checks
    checks += 1
    if not condition:
        failures += 1
        print('failed: ' + text, flush=True)


def run(*args, stdin=b'', cwd=None):
    """Returns the exit code and the output with the line ends of Linux."""
    child = subprocess.run([lsw, *args], input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=cwd, timeout=200)
    # what the server says about synchronization isn't from the program
    text = child.stdout + re.sub(rb'^(lsw|wineserver|fsync|ntsync): .*\n', b'', child.stderr, flags=re.M)
    return child.returncode, text.decode('cp437').replace('\r\n', '\n')


def expect(code, output, *args, **kwargs):
    """The output may be a string or, for a part of it, a regular expression."""
    ret, text = run(*args, **kwargs)
    if hasattr(output, 'search'):
        fine = output.search(text)
        output = output.pattern
    else:
        fine = output is None or text == output
    check(ret == code and fine, '%s returned %d instead of %d and wrote %r instead of %r' % (args, ret, code, text, output))
    return text


def rx(text, flags=0):
    return re.compile(text, flags | re.M)


def windows(path):
    return 'Z:' + path.replace('/', '\\')


def write(path, data=b'', age=None, mode=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'wb') as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    if age is not None:
        os.utime(path, (time.time() - age, time.time() - age))
    if mode is not None:
        os.chmod(path, mode)


def tree(path):
    """All files with what is in them; directories have None."""
    ret = {}
    for root, dirs, files in os.walk(path):
        for d in dirs:
            ret[os.path.relpath(os.path.join(root, d), path)] = None
        for f in files:
            with open(os.path.join(root, f), 'rb') as file:
                ret[os.path.relpath(os.path.join(root, f), path)] = file.read()
    return ret


def test_choice():
    expect(1, '[Y,N]?Y\n', 'choice.exe', stdin=b'y\n')
    expect(2, 'Go on? [Y,N]?N\n', 'choice.exe', '/m', 'Go on?', stdin=b'n\n')
    expect(3, rx(r'3\n$'), 'choice.exe', '/c', '123', '/n', stdin=b'x3\n')
    expect(1, rx(r'\[a,A\]\?a\n$'), 'choice.exe', '/cs', '/c', 'aA', stdin=b'a\n')
    expect(2, rx(r'\[a,A\]\?A\n$'), 'choice.exe', '/cs', '/c', 'aA', stdin=b'A\n')
    expect(255, rx('^ERROR: '), 'choice.exe', '/c', 'aa')
    expect(255, rx('^ERROR: '), 'choice.exe', '/t', '5')
    expect(255, rx('^ERROR: '), 'choice.exe', '/nothing')
    expect(0, rx(r'^CHOICE \[/C choices\]'), 'choice.exe', '/?')
    # nobody answers, neither the program nor the command of cmd
    for command in ('choice.exe',), ('cmd', '/c', 'choice'):
        child = subprocess.Popen([lsw, *command, '/t', '2', '/d', 'n'], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        try:
            ret = child.wait(100)
        except subprocess.TimeoutExpired:
            child.kill()
            ret = -1
        text = child.stdout.read() if ret >= 0 else b''
        check(ret == 2 and text == b'[Y,N]?N\r\n', '%s with a time limit returned %d and wrote %r' % (command, ret, text))
        child.stdin.close()


def test_more(d):
    write(d + '/lines', b'one\r\ntwo\r\n\r\n\r\n\r\nthree\tx\r\n')
    write(d + '/unicode', 'ein\r\nzwei\r\n'.encode('utf-16'))
    expect(0, 'one\ntwo\n\n\n\nthree   x\n', 'more.com', windows(d + '/lines'))
    expect(0, 'one\ntwo\n\nthree   x\n', 'more.com', '/s', windows(d + '/lines'))
    expect(0, 'three x\n', 'more.com', '/t2', '+6', windows(d + '/lines'))
    expect(0, 'ein\nzwei\n', 'more.com', windows(d + '/unicode'))
    expect(0, 'from\nstdin\n', 'more.com', stdin=b'from\r\nstdin\r\n')
    ret, _ = run('more.com', windows(d + '/missing'))
    check(ret == 1, 'more.com returned %d for a missing file' % ret)


def test_tree(d):
    for name in ('b/c/file', 'b/file2', 'd/file3', 'file4'):
        write(d + '/' + name)
    text = expect(0, None, 'tree.com', windows(d), '/a')
    check(text.endswith('+---b\n|   \\---c\n\\---d\n'), 'the tree is %r' % text)
    text = expect(0, None, 'tree.com', windows(d), '/a', '/f')
    lines = [line.rstrip() for line in text.split('\n')]
    check(lines[3:] == ['|   file4', '|', '+---b', '|   |   file2', '|   |', '|   \\---c', '|           file', '|',
                        '\\---d', '        file3', '', ''], 'the tree with files is %r' % lines)
    text = expect(0, None, 'tree.com', windows(d))
    check('\u251c\u2500\u2500\u2500b\n\u2502   \u2514\u2500\u2500\u2500c\n\u2514\u2500\u2500\u2500d\n' in text,
          'the tree with lines is %r' % text)


def test_clip():
    expect(0, '', 'clip.exe', stdin=b'some text\r\n')
    expect(1, rx('^ERROR: '), 'clip.exe', '/x')


def test_forfiles(d):
    write(d + '/a.txt', '12345')
    write(d + '/b c.txt', '1')
    write(d + '/old.log', '1', age=10 * 86400)
    write(d + '/sub/deep.txt')
    w = windows(d)
    expect(0, '\n"a.txt"\n"b c.txt"\n"old.log"\n"sub"\n', 'forfiles', '/p', w)
    expect(0, '\n"a" "txt" FALSE 5\n"b c" "txt" FALSE 1\n', 'forfiles', '/p', w, '/m', '*.txt', '/c',
           'cmd /c echo @fname @ext @isdir @fsize')
    expect(0, '\n".\\a.txt"\n".\\b c.txt"\n".\\sub\\deep.txt"\n', 'forfiles', '/p', w, '/s', '/m', '*.TXT', '/c',
           'cmd /c echo @RELPATH')
    expect(0, '\n"%s\\sub\\deep.txt" "x y"\n' % w, 'forfiles', '/p', w, '/s', '/m', 'deep*', '/c', 'cmd /c echo @path 0x22x y0x22')
    expect(0, '\n"old.log"\n', 'forfiles', '/p', w, '/d', '-5')
    expect(0, '\n"a.txt"\n"b c.txt"\n"sub"\n', 'forfiles', '/p', w, '/d', '-0', '/c', 'cmd /c if not @file==0x22old.log0x22 echo @file')
    # runs in the directory of the file, and the name of the program may be there twice
    expect(0, rx(r'^1$'), 'forfiles', '/p', w, '/m', 'b*', '/c', 'cmd cmd /c type @file')
    expect(1, 'ERROR: Files of type "*.no" not found.\n', 'forfiles', '/p', w, '/m', '*.no')
    expect(1, 'ERROR: No files found with the specified search criteria.\n', 'forfiles', '/p', w, '/d', '+01/01/2100')
    expect(1, rx('^ERROR: '), 'forfiles', '/p', w + '\\none')


def test_tzutil():
    text = expect(0, rx(r'^UTC$'), 'tzutil', '/l')
    check(text.count('\n\n') > 100, 'there are only %d time zones' % text.count('\n\n'))
    check('\nW. Europe Standard Time\n' in text, 'the time zone of Berlin is missing')
    zone = expect(0, rx(r'\A[\w .+-]+\Z'), 'tzutil', '/g')
    expect(0, '', 'tzutil', '/s', zone)
    expect(1, rx('is not valid'), 'tzutil', '/s', 'Middle of nowhere')


def test_lists():
    expect(0, rx(r'^Physical Address +Transport Name *\n=+ =+$|^INFO: No network adapters'), 'getmac')
    expect(0, rx(r'^("([0-9A-F]{2}-){5}[0-9A-F]{2}","(\\Device\\Tcpip_\{[0-9A-F-]{36}\}|Media disconnected)"\n)*|INFO: .*\Z', re.I),
           'getmac', '/fo', 'csv', '/nh')
    expect(1, rx('^ERROR: '), 'getmac', '/fo', 'list', '/nh')
    text = expect(0, rx(r'^"Module Name","Display Name","Driver Type","Link Date"$'), 'driverquery', '/fo', 'csv')
    check('"Kernel"' in text and '"File System"' in text, 'driverquery wrote %r' % text)
    expect(0, rx(r'^Path: +C:\\windows\\system32\\drivers\\[^\\]*\.sys$', re.I), 'driverquery', '/v', '/fo', 'list')
    expect(0, rx(r'^DeviceName +InfName +IsSigned Manufacturer'), 'driverquery', '/si')


def test_takeown(d):
    write(d + '/file')
    write(d + '/sub/file2')
    line = r'^SUCCESS: The file \(or folder\): "%s" now owned by user ".+\\.+"\.$'
    expect(0, rx(line % re.escape(windows(d + '/file'))), 'takeown', '/f', windows(d + '/file'))
    text = expect(0, None, 'takeown', '/r', '/d', 'y', '/f', windows(d))
    check(text.count('SUCCESS') == 4, 'takeown /r wrote %r' % text)
    expect(1, rx('^ERROR: '), 'takeown', '/f', windows(d + '/none'))
    expect(1, rx("^ERROR: .*'/F'"), 'takeown')


def test_waitfor():
    start = time.time()
    expect(1, rx("^ERROR: Timed out waiting for 'LswNothing'\\.$"), 'waitfor', '/t', '2', 'LswNothing')
    check(time.time() - start >= 2, 'waitfor did not wait')
    expect(1, rx('^ERROR: '), 'waitfor', '/si', 'LswNothing')
    waiter = subprocess.Popen([lsw, 'waitfor', '/t', '150', 'LswSignal'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    for _ in range(50):
        ret, text = run('waitfor', '/si', 'LswSignal')
        if not ret:
            break
        time.sleep(1)
    check(not ret and text == '\nSUCCESS: Specified signal was sent.\n', 'sending a signal returned %d %r' % (ret, text))
    out = waiter.communicate(timeout=160)[0]
    check(waiter.returncode == 0 and b'SUCCESS: Signal received.' in out, 'waiting returned %d %r' % (waiter.returncode, out))


BALANCED = '381b4222-f694-41f0-9685-ff5bb260df2e'
SPEED = '8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c'
COPY = '11111111-2222-3333-4444-555555555555'


def test_sc(d):
    name = 'LswCommandTest'
    program = r'C:\windows\system32\svchost.exe'
    run('sc', 'delete', name)
    # exit codes are those of Windows, of which Linux passes on the lowest byte
    missing = 1060 & 0xff
    expect(missing, rx(r'^\[SC\] .*FAILED 1060:'), 'sc', 'query', name)
    expect(0, rx(r'^\[SC\] CreateService SUCCESS'), 'sc', 'create', name, 'binPath=', program, 'start=', 'demand',
           'DisplayName=', 'A test', 'depend=', 'RpcSs/PlugPlay')
    text = expect(0, rx(r'^SERVICE_NAME: ' + name), 'sc', 'qc', name)
    for line in (r'TYPE +: 10 +WIN32_OWN_PROCESS', r'START_TYPE +: 3 +DEMAND_START', r'BINARY_PATH_NAME +: ' + re.escape(program),
                 r'DISPLAY_NAME +: A test', r'DEPENDENCIES +: RpcSs\n +: PlugPlay'):
        check(re.search(line, text), 'sc qc: %r is missing in %r' % (line, text))
    expect(1073 & 0xff, rx(r'FAILED 1073:'), 'sc', 'create', name, 'binPath=', program)
    expect(0, rx('SUCCESS'), 'sc', 'config', name, 'start=', 'disabled', 'group=', 'My group')
    text = expect(0, None, 'sc', 'qc', name)
    check(re.search(r'START_TYPE +: 4 +DISABLED', text) and re.search(r'LOAD_ORDER_GROUP +: My group', text), 'sc config: %r' % text)
    expect(1058 & 0xff, rx(r'FAILED 1058:'), 'sc', 'start', name)
    expect(0, rx('SUCCESS'), 'sc', 'description', name, 'What it does')
    expect(0, rx('What it does'), 'sc', 'qdescription', name)
    expect(0, rx('A test'), 'sc', 'getdisplayname', name)
    expect(0, rx(name), 'sc', 'getkeyname', 'A test')
    text = expect(0, rx(r'STATE +: 1 +STOPPED'), 'sc', 'query', name)
    check(re.search(r'WIN32_EXIT_CODE +: 1077 ', text), 'sc query: %r' % text)
    expect(0, rx(r'^SERVICE_NAME: %s$' % name), 'sc', 'enumdepend', 'PlugPlay')
    expect(0, rx(r'STATE +: 4 +RUNNING'), 'sc', 'query', 'PlugPlay')
    text = expect(0, rx(r'^SERVICE_NAME: PlugPlay$'), 'sc', 'query')
    check(name not in text, 'sc query: %r is not running' % name)
    expect(0, rx(r'^SERVICE_NAME: %s$' % name), 'sc', 'query', 'type=', 'service', 'state=', 'all')

    # what happens when it fails
    expect(0, rx('SUCCESS'), 'sc', 'failure', name, 'reset=', '60', 'actions=', 'restart/1000/run/2000//', 'command=', 'x.exe')
    text = expect(0, None, 'sc', 'qfailure', name)
    for line in (r'RESET_PERIOD .*: 60$', r'COMMAND_LINE +: x\.exe$', r'RESTART -- Delay = 1000 ', r'RUN PROCESS -- Delay = 2000 '):
        check(re.search(line, text, re.M), 'sc qfailure: %r is missing in %r' % (line, text))
    # who may do what
    text = expect(0, rx(r'^D:\(A;'), 'sc', 'sdshow', name)
    sddl = 'D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)'
    expect(0, rx('SUCCESS'), 'sc', 'sdset', name, sddl)
    text = expect(0, None, 'sc', 'sdshow', name)
    check(text.strip() == sddl, 'sc sdshow: %r' % text)
    expect(0, rx(r'^D:\(A;'), 'sc', 'sdshow', 'scmanager')

    # quotation marks around the path of the program, as installers do it
    write(d + '/create.bat', '@sc create %s2 binPath= "\\"C:\\Program Files\\x.exe\\" -s" start= auto\r\n'
                             '@sc qc %s2 | find "BINARY"\r\n@sc delete %s2\r\n' % (name, name, name))
    expect(0, rx(r': "C:\\Program Files\\x\.exe" -s$'), 'cmd', '/c', windows(d + '/create.bat'))

    expect(0, rx(r'^\[SC\] DeleteService SUCCESS'), 'sc', 'delete', name)
    expect(missing, rx(r'FAILED 1060:'), 'sc', 'qc', name)
    expect(1639 & 0xff, rx(r'Unrecognized'), 'sc', 'bogus', name)


def test_xcopy(d):
    names = ('one', 'two', 'sub/three', 'sub/deep/four', 'third/five')
    for name in names:
        write(d + '/from/' + name, name)
    source, target = windows(d + '/from'), windows(d + '/to')
    new = {k: v for k, v in tree(d + '/from').items()}

    def reset():
        for name in names:
            write(d + '/to/' + name, 'old')

    def changed():
        return [name for name in names if open(d + '/to/' + name).read() == name]

    expect(0, rx('^5 .*copied'), 'xcopy', source, target + '\\', '/e', '/q')
    check(tree(d + '/to') == new, 'xcopy made %r' % tree(d + '/to'))
    # every question has a line of its own as its answer
    reset()
    text = expect(0, rx('^2 .*copied'), 'xcopy', source, target, '/e', '/q', stdin=b'y\r\nn\r\nn\r\ny\r\nn\r\n')
    check(len(changed()) == 2 and text.count('?') == 5, 'xcopy with answers copied %r and wrote %r' % (changed(), text))
    reset()
    text = expect(0, rx('^4 .*copied'), 'xcopy', source, target, '/e', '/q', stdin=b'n\r\nwhat\r\na\r\n')
    check(len(changed()) == 4 and text.count('?') == 3, 'xcopy with answers copied %r and wrote %r' % (changed(), text))
    # it must not ask for ever
    reset()
    text = expect(2, None, 'xcopy', source, target, '/e', '/q')
    check(not changed() and text.count('?') == 1, 'xcopy without answers copied %r and wrote %r' % (changed(), text[:200]))
    text = expect(2, None, 'xcopy', source, windows(d + '/new'), '/e', '/q')
    check(not os.path.exists(d + '/new'), 'xcopy without answers made a directory')
    expect(0, rx('^5 .*copied'), 'xcopy', source, windows(d + '/new'), '/e', '/q', stdin=b'd\r\n')
    # a file that can't be written ends it, wherever it is, unless /c is there
    reset()
    os.chmod(d + '/to/sub/three', 0o444)
    ret, text = run('xcopy', source, target, '/e', '/q', '/y')
    check(ret in (4, 5) and 'sub/three' not in changed(), 'xcopy to a protected file returned %d: %r' % (ret, text))
    ret, text = run('xcopy', source, target, '/e', '/q', '/y', '/c')
    check(ret == 0 and len(changed()) == 4, 'xcopy /c returned %d: %r' % (ret, text))
    expect(0, rx('^5 .*copied'), 'xcopy', source, target, '/e', '/q', '/y', '/r')


def test_powercfg():
    run('powercfg', '/restoredefaultschemes')
    run('powercfg', '/setactive', 'SCHEME_BALANCED')
    expect(0, '\nExisting Power Schemes (* Active)\n-----------------------------------\n'
           'Power Scheme GUID: %s  (Balanced) *\nPower Scheme GUID: %s  (High performance)\n'
           'Power Scheme GUID: a1841308-3541-4fab-bc81-f71556f20b4a  (Power saver)\n' % (BALANCED, SPEED), 'powercfg', '/list')
    expect(0, '', 'powercfg', '-setactive', SPEED)
    expect(0, 'Power Scheme GUID: %s  (High performance)\n' % SPEED, 'powercfg', '/getactivescheme')
    expect(0, '', 'powercfg', '/s', BALANCED)
    expect(0, 'Power Scheme GUID: %s  (Balanced)\n' % COPY, 'powercfg', '/duplicatescheme', BALANCED, COPY)
    expect(0, '', 'powercfg', '/changename', COPY, 'My plan', 'A test')
    expect(0, rx(r'^Power Scheme GUID: %s  \(My plan\)$' % COPY), 'powercfg', '/l')
    expect(0, '', 'powercfg', '/s', COPY)
    expect(0, '', 'powercfg', '-change', '-standby-timeout-ac', '7')
    expect(0, '', 'powercfg', '/setdcvalueindex', 'SCHEME_CURRENT', 'SUB_SLEEP', 'STANDBYIDLE', '99')
    expect(0, rx(r'GUID Alias: STANDBYIDLE\n(.*\n){4}'
                 r' +Current AC Power Setting Index: 0x000001a4\n +Current DC Power Setting Index: 0x00000063$'),
           'powercfg', '/q', COPY, 'SUB_SLEEP')
    expect(1, rx('.'), 'powercfg', '/delete', COPY)       # it is active
    expect(0, '', 'powercfg', '/s', BALANCED)
    expect(0, '', 'powercfg', '/delete', COPY)
    expect(1, rx('does not exist'), 'powercfg', '/s', COPY)
    expect(0, rx(r'^%s  SCHEME_MIN$' % SPEED), 'powercfg', '/aliases')
    expect(1, rx('^Invalid Parameters'), 'powercfg', '/nothing')


def fill_links(d):
    """A directory with links to others and a deep one below it."""
    shutil.rmtree(d, ignore_errors=True)
    write(d + '/outside/keep', '1')
    write(d + '/junction target/keep', '2')
    write(d + '/file', '3')
    write(d + '/tree' + ('/' + 'x' * 60) * 6 + '/file', '4', mode=0o444)
    write(d + '/cwd/innocent/file', '5')
    write(d + '/cwd/file', '6')
    os.symlink('../outside', d + '/tree/link')
    os.symlink('../file', d + '/tree/file link')
    ret, text = run('cmd', '/c', 'mklink', '/j', windows(d + '/tree/junction'), windows(d + '/junction target'))
    check(not ret, 'mklink returned %d %r' % (ret, text))
    return {k: v for k, v in tree(d).items() if k != 'tree' and not k.startswith('tree/')}


def test_volumes():
    """Each file system of Linux is a volume, also those without a drive letter."""
    exe = os.environ.get('LSW_TESTS', os.path.dirname(os.path.abspath(__file__)) + '/../../build/win')
    for path in '/', '/usr/bin', '/proc/self', '/dev/shm', '/tmp':
        mount = os.path.realpath(path)
        while not os.path.ismount(mount):
            mount = os.path.dirname(mount)
        if mount != '/':
            mount += '/'
        for bits in '64', '32':
            expect(0, windows(mount) + ' NTFS serial\n', exe + '/fileop%s.exe' % bits, 'volume', windows(path))


def test_delete(d):
    """Nothing but what was meant may go: not what links point to, and nothing in the current directory."""
    d += '/work'
    w = windows(d)
    exe = os.environ.get('LSW_TESTS', os.path.dirname(os.path.abspath(__file__)) + '/../../build/win')

    def left(expected, what):
        now = tree(d)
        check(now == expected, 'after %s there is %r' % (what, now))

    # whole directories
    others = fill_links(d)
    expect(0, '', 'cmd', '/c', 'rd', '/s', '/q', w + '\\tree', cwd=d + '/cwd')
    left(others, 'rd /s')
    fill_links(d)
    expect(0, '', 'cmd', '/c', 'rd', '/s', '/q', '..\\tree', cwd=d + '/cwd')
    left(others, 'rd /s of a relative path')
    expect(2, rx('.'), 'cmd', '/c', 'rd', '/s', '/q', w + '\\tree', cwd=d + '/cwd')
    left(others, 'rd /s of nothing')
    for link in 'link', 'junction':
        fill_links(d)
        expect(0, '', 'cmd', '/c', 'rd', '/s', '/q', w + '\\tree\\' + link, cwd=d + '/cwd')
        check(link not in os.listdir(d + '/tree') and {k: v for k, v in tree(d).items() if k in others} == others,
              'after rd /s of a %s there is %r' % (link, tree(d)))
    fill_links(d)
    expect(0, None, 'cmd', '/c', 'del', '/s', '/q', w + '\\tree\\*', cwd=d + '/cwd')
    check({k: v for k, v in tree(d).items() if k in others} == others and not os.path.lexists(d + '/tree/file link'),
          'after del /s there is %r' % tree(d))
    fill_links(d)
    expect(0, rx(r'<SYMLINKD> +link \[\.\.\\outside\]$'), 'cmd', '/c', 'dir', w + '\\tree')
    write(d + '/delete.vbs', 'CreateObject("Scripting.FileSystemObject").DeleteFolder "%s\\tree", True\r\n' % w)
    ret, text = run('cscript.exe', w + '\\delete.vbs')
    os.unlink(d + '/delete.vbs')
    # its paths have an end
    check({k: v for k, v in tree(d).items() if k in others} == others, 'after DeleteFolder there is %r' % tree(d))
    for bits in '64', '32':
        fileop = '%s/fileop%s.exe' % (exe, bits)
        others = fill_links(d)
        expect(0, '', fileop, 'shdelete', w + '\\tree', cwd=d + '/cwd')
        left(others, 'SHFileOperation')

        # single links
        fill_links(d)
        expect(0, '10 0\n', fileop, 'attributes', w + '\\outside')
        expect(0, '410 a000000c\n', fileop, 'attributes', w + '\\tree\\link')
        expect(0, '410 1 ..\\outside|..\\outside\n', fileop, 'readlink', w + '\\tree\\link')
        expect(4390 & 255, '', fileop, 'readlink', w + '\\outside')
        os.symlink(d + '/outside/', d + '/tree/absolute')
        expect(0, '410 0 \\??\\%s\\outside|%s\\outside\n' % (w, w), fileop, 'readlink', w + '\\tree\\absolute')
        os.unlink(d + '/tree/absolute')
        expect(145, '', fileop, 'rmdir', w + '\\outside')
        expect(0, '', fileop, 'rmdir', w + '\\tree\\link')
        expect(0, '', fileop, 'rmdir', w + '\\tree\\junction')
        expect(0, '', fileop, 'delete', w + '\\tree\\file link')
        check(os.listdir(d + '/tree') == ['x' * 60], 'some links are left: %r' % os.listdir(d + '/tree'))
        check({k: v for k, v in tree(d).items() if k in others} == others, 'after deleting links there is %r' % tree(d))
        os.symlink('../file', d + '/tree/file link')
        os.chmod(d + '/file', 0o444)
        expect(0, '', fileop, 'onclose', w + '\\tree\\file link')
        check(os.path.exists(d + '/file') and not os.path.lexists(d + '/tree/file link'), 'FILE_FLAG_DELETE_ON_CLOSE is wrong')
        os.symlink('../file', d + '/tree/file link')
        expect(0, '', fileop, 'onclose-target', w + '\\tree\\file link')
        check(os.path.exists(d + '/file') and not os.path.lexists(d + '/tree/file link'), 'a link to a file is not what goes')
        os.symlink('../file', d + '/tree/file link')
        expect(32, '', fileop, 'delete-open', w + '\\file', w + '\\file')
        expect(0, '', fileop, 'delete-open', w + '\\tree\\file link', w + '\\file')
        check(os.path.exists(d + '/file') and not os.path.lexists(d + '/tree/file link'), 'a link to an open file is not deleted')

        # new names
        fill_links(d)
        expect(0, '', fileop, 'move', w + '\\tree\\link', w + '\\moved')
        expect(0, '', fileop, 'move', w + '\\tree\\file link', w + '\\cwd\\file')
        check(os.path.islink(d + '/moved') and os.readlink(d + '/moved') == '../outside' and not os.path.lexists(d + '/tree/link'),
              'a link to a directory is not renamed')
        check(os.path.islink(d + '/cwd/file') and os.path.isfile(d + '/file') and os.path.isdir(d + '/outside'),
              'a link to a file is not renamed')

        # too deep for SHFileOperation, which must not take the current directory instead
        fill_links(d)
        ret, text = run(fileop, 'shmove', w + '\\tree' + ('\\' + 'x' * 60) * 5, w + '\\outside', cwd=d + '/cwd')
        check({k: v for k, v in tree(d).items() if k.startswith('cwd')} == {k: v for k, v in others.items() if k.startswith('cwd')},
              'after FO_MOVE (%d) there is %r' % (ret, tree(d)))

    # the directories of the user
    prefix = os.environ.get('LSW_PREFIX')
    if prefix:
        profile = prefix + '/drive_c/users/lsw-commands'
        fill_links(d)
        os.makedirs(profile, exist_ok=True)
        os.symlink(d + '/outside', profile + '/Documents')
        # a relative link that leaves drive C:
        os.symlink(os.path.relpath(d + '/outside', os.path.realpath(profile)), profile + '/outside')
        expect(0, '410 0 \\??\\%s\\outside|%s\\outside\n' % (w, w), fileop, 'readlink', 'C:\\users\\lsw-commands\\outside')
        os.unlink(profile + '/outside')
        expect(145, '', fileop, 'rmdir', 'C:\\users\\lsw-commands\\Documents')
        # drives are links in the prefix
        expect(4390 & 255, '', fileop, 'readlink', 'C:\\')
        for path in 'C:', 'C:\\', '\\\\?\\C:', '\\\\?\\C:\\':
            ret, text = run(fileop, 'rmdir', path, cwd=d + '/cwd')
            check(ret and os.path.islink(prefix + '/dosdevices/c:') and os.path.exists(prefix + '/drive_c/windows'),
                  'rmdir of %s returned %d' % (path, ret))
        ret, text = run('cmd', '/c', 'rd', '/s', '/q', 'C:\\users\\lsw-commands', cwd=d + '/cwd')
        check(ret and os.path.islink(profile + '/Documents') and os.path.exists(d + '/outside/keep'), 'the documents are gone')
        os.unlink(profile + '/Documents')
        os.rmdir(profile)


def test_scripts(d):
    script = windows(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'scripts.vbs'))
    expect(0, rx(r'^\d+ checks, 0 failures\n\Z'), 'cscript.exe', '//nologo', script, windows(d), '/name:value', 'two words', '/on+', '/off-',
           stdin=b'input\r\n')

    # errors go to stderr; those at run time don't change the exit code
    write(d + '/error.vbs', b'WScript.Echo "one"\r\nCInt "x"\r\nWScript.Echo "two"\r\n')
    expect(0, rx(r'\Aone\n.*error\.vbs\(2, 1\) Microsoft VBScript runtime error: Type mismatch.*\n\Z'), 'cscript.exe', '//nologo', windows(d + '/error.vbs'))
    write(d + '/syntax.vbs', b'WScript.Echo "one"\r\nIf x Then Then\r\n')
    expect(1, rx(r'\A.*syntax\.vbs\(2, \d+\) Microsoft VBScript compilation error: .*\n\Z'), 'cscript.exe', '//nologo', windows(d + '/syntax.vbs'))
    write(d + '/a.js', b'for (var e = new Enumerator(WScript.Arguments); !e.atEnd(); e.moveNext()) WScript.Echo(e.item());\nWScript.Quit(3);\n')
    expect(3, 'a\nb c\n', 'cscript.exe', '//nologo', windows(d + '/a.js'), 'a', 'b c')
    write(d + '/loop.vbs', b'WScript.Timeout = 2\r\nDo\r\nLoop\r\n')
    expect(1, rx('^Script execution time was exceeded'), 'cscript.exe', '//nologo', windows(d + '/loop.vbs'))
    expect(1, rx('^Input Error: '), 'cscript.exe', '//nologo', windows(d + '/none.vbs'))


def robocopy(code, d, *args, stdin=b''):
    ret, text = run('robocopy', windows(d + '/a'), windows(d + '/b'), '/r:0', '/w:0', *args, stdin=stdin)
    check(ret == code, 'robocopy %s returned %d instead of %d: %s' % (args, ret, code, text))
    return text


def counters(text, name):
    m = re.search(r'^ *%s : *([\d.]+(?: [kmgt])?) +([\d.]+(?: [kmgt])?) +([\d.]+(?: [kmgt])?) +([\d.]+(?: [kmgt])?) +'
                  r'([\d.]+(?: [kmgt])?) +([\d.]+(?: [kmgt])?)$' % name, text, re.M)
    return list(m.groups()) if m else None


def fill(d):
    for name in ('a', 'b'):
        shutil.rmtree(d + '/' + name, ignore_errors=True)
    write(d + '/a/one.txt', 'one', age=1000)
    write(d + '/a/two.dat', b'2' * 3000, age=2000000)
    write(d + '/a/sub/three.txt', 'three', age=3000)
    write(d + '/a/sub/deep/f\u00fcnf.txt', 'five', age=5000)
    os.makedirs(d + '/a/empty/more')


def test_robocopy(d):
    a, b = d + '/a', d + '/b'
    fill(d)
    text = robocopy(1, d)
    check(tree(b) == {'one.txt': b'one', 'two.dat': b'2' * 3000}, 'without options there is %r' % tree(b))
    check(counters(text, 'Dirs') == ['1', '1', '0', '0', '0', '0'], 'the directories are %r' % text)
    check(counters(text, 'Files') == ['2', '2', '0', '0', '0', '0'], 'the files are %r' % text)
    check(counters(text, 'Bytes') == ['2.93 k', '2.93 k', '0', '0', '0', '0'], 'the bytes are %r' % text)
    check('\t  New Dir          2\t%s\\\n' % windows(a) in text, 'the line of the directory is not in %r' % text)
    check('\t    New File  \t\t       3\tone.txt\r100%  \n' in text, 'the line of the file is not in %r' % text)
    for name in ('one.txt', 'two.dat'):
        x, y = os.stat(a + '/' + name), os.stat(b + '/' + name)
        check(abs(x.st_mtime - y.st_mtime) < 0.001, 'the time of %s is different' % name)

    text = robocopy(0, d)
    check(counters(text, 'Files') == ['2', '0', '2', '0', '0', '0'], 'again the files are %r' % text)
    check('one.txt' not in text, 'a file that is not copied is in %r' % text)
    check(re.search(r'^\t +same +\t\t +3\tone.txt$', robocopy(0, d, '/v'), re.M), 'the same file is not shown')
    check(counters(robocopy(1, d, '/is'), 'Files') == ['2', '2', '0', '0', '0', '0'], '/IS does not copy')

    # directories
    text = robocopy(1, d, '/s')
    check(tree(b) == {k: v for k, v in tree(a).items() if not k.startswith('empty')}, 'with /S there is %r' % tree(b))
    check(counters(text, 'Dirs') == ['5', '2', '3', '0', '0', '0'], 'with /S the directories are %r' % text)
    robocopy(1, d, '/e')
    check(tree(b) == tree(a), 'with /E there is %r' % tree(b))
    fill(d)
    robocopy(1, d, '/e', '/lev:2')
    check(sorted(tree(b)) == ['empty', 'one.txt', 'sub', 'sub/three.txt', 'two.dat'], 'with /LEV:2 there is %r' % tree(b))

    # what exists only at the destination
    fill(d)
    robocopy(1, d, '/e')
    write(b + '/extra.txt', 'x')
    write(b + '/extra dir/sub/file', 'x', mode=0o444)
    write(b + '/keep/file', 'x')
    text = robocopy(2, d, '/e')
    check('\t  *EXTRA File \t\t       1\textra.txt\n' in text and '\t*EXTRA Dir        -1\t%s\\extra dir\\\n' % windows(b) in text,
          'the extra files are not in %r' % text)
    check(os.path.exists(b + '/extra.txt'), 'an extra file is gone')
    robocopy(2, d, '/mir', '/l')
    check(os.path.exists(b + '/extra.txt'), '/L deletes files')
    robocopy(2, d, '/mir', '/xd', 'keep')
    check(tree(b) == {**tree(a), 'keep': None, 'keep/file': b'x'}, 'with /MIR there is %r' % tree(b))
    robocopy(0, d, '/mir', '/xx')
    check(os.path.exists(b + '/keep'), '/XX deletes directories')
    robocopy(2, d, '/mir')
    check(tree(b) == tree(a), 'after /MIR there is %r' % tree(b))

    # which files
    fill(d)
    robocopy(1, d, '*.txt', '/s')
    check(sorted(tree(b)) == ['one.txt', 'sub', 'sub/deep', 'sub/deep/f\u00fcnf.txt', 'sub/three.txt'], 'with *.txt there is %r' % tree(b))
    for options, names in ((('/xf', 'one*', '/xd', windows(a + '/sub/deep'), 'empty', '/s'), ['sub', 'sub/three.txt', 'two.dat']),
                           (('/max:100',), ['one.txt']), (('/min:1k',), ['two.dat']),
                           (('/maxage:5',), ['one.txt']), (('/minage:5',), ['two.dat']),
                           (('/create', '/e'), sorted(tree(a)))):
        fill(d)
        robocopy(1, d, *options)
        check(sorted(tree(b)) == names, 'with %s there is %r' % (options, tree(b)))
    check(not any(tree(b).values()), '/CREATE copies data')
    fill(d)
    write(b + '/one.txt', 'new', age=10)
    write(b + '/two.dat', 'old', age=3000000)
    text = robocopy(1, d, '/xo')
    check(tree(b) == {'one.txt': b'new', 'two.dat': b'2' * 3000} and re.search(r'^\t    Newer     \t\t', text, re.M),
          'with /XO there is %r %r' % (tree(b), text))
    text = robocopy(1, d)
    check(tree(b)['one.txt'] == b'one' and re.search(r'^\t    Older     \t\t', text, re.M), 'the older file is not copied: %r' % text)
    write(a + '/one.txt', 'four', age=1000)
    shutil.copystat(a + '/one.txt', b + '/one.txt')
    check(re.search(r'^\t    Changed   \t\t', robocopy(1, d), re.M) and tree(b)['one.txt'] == b'four', 'a changed file is not copied')

    # files and directories in the place of each other
    fill(d)
    os.makedirs(b + '/one.txt')
    text = robocopy(5, d)
    check(counters(text, 'Files') == ['2', '1', '0', '1', '0', '0'], 'with a mismatch the files are %r' % text)

    # attributes
    fill(d)
    os.chmod(a + '/one.txt', 0o444)
    write(b + '/one.txt', 'x', mode=0o444)
    robocopy(1, d)
    check(tree(b)['one.txt'] == b'one' and not os.stat(b + '/one.txt').st_mode & stat.S_IWUSR, 'the read-only file is not copied')
    robocopy(1, d, '/is', '/a-:R')
    check(os.stat(b + '/one.txt').st_mode & stat.S_IWUSR, 'the copy still is read-only')

    # moving
    fill(d)
    expected = tree(a)
    robocopy(1, d, '/e', '/mov')
    check(tree(b) == expected and not any(tree(a).values()) and 'sub' in tree(a), 'after /MOV there is %r and %r' % (tree(a), tree(b)))
    fill(d)
    robocopy(1, d, '/e', '/move')
    check(tree(b) == expected and not os.path.exists(a), 'after /MOVE there is %r' % tree(b))

    # links
    fill(d)
    os.symlink('sub', a + '/link')
    robocopy(1, d, '/s', '/xj')
    check(not os.path.lexists(b + '/link') and 'sub' in tree(b), 'a link is copied with /XJ')
    robocopy(1, d, '/e')
    check(os.path.isdir(b + '/link') and not os.path.islink(b + '/link') and os.path.exists(b + '/link/three.txt'),
          'what a link points to is not copied')
    write(d + '/outside/file', 'x')
    os.symlink(d + '/outside', b + '/out')
    os.symlink(d + '/outside/file', b + '/out file')
    robocopy(2, d, '/mir')
    check(not os.path.lexists(b + '/out') and not os.path.lexists(b + '/out file') and tree(d + '/outside') == {'file': b'x'},
          '/MIR follows links: %r' % tree(d + '/outside'))

    # deep directories
    fill(d)
    deep = a + ('/' + 'x' * 60) * 7
    write(deep + '/file', 'deep')
    robocopy(1, d, '/e')
    check(tree(b) == tree(a), 'the deep directory is not copied')

    # a big one, and the progress
    fill(d)
    write(a + '/big', os.urandom(1 << 20) * 20)
    text = robocopy(1, d, 'big')
    check(tree(b) == {'big': tree(a)['big']}, 'the big file is different')
    check('\t  20.0 m\tbig\r' in text, 'the size is not in %r' % text)
    check(counters(text, 'Bytes')[1] == '20.00 m', 'the bytes are %r' % text)

    # the output
    fill(d)
    text = robocopy(1, d, '/njh', '/njs', '/ndl', '/nc', '/ns', '/np', '/fp')
    check(text == '\t\t%s\n\t\t%s\n' % (windows(a + '/one.txt'), windows(a + '/two.dat')), 'the short output is %r' % text)
    fill(d)
    log = d + '/log.txt'
    text = robocopy(1, d, '/log:' + windows(log), '/np')
    with open(log, 'rb') as f:
        data = f.read()
    check('one.txt' not in text and b'\tone.txt\r\n' in data, 'the log is %r' % data)
    robocopy(0, d, '/unilog+:' + windows(log) + '2', '/tee')
    with open(log + '2', 'rb') as f:
        check('Files :' in f.read().decode('utf-16'), 'the log in Unicode is wrong')

    # jobs
    fill(d)
    robocopy(0, d, '*.txt', '/s', '/xd', 'deep', '/save:' + windows(d + '/job'), '/quit')
    check(not os.path.exists(b), '/QUIT copies')
    expect(1, None, 'robocopy', '/job:' + windows(d + '/job'))
    check(sorted(tree(b)) == ['one.txt', 'sub', 'sub/three.txt'], 'the job has copied %r' % tree(b))

    # errors
    expect(16, rx(r'ERROR 2 \(0x00000002\) Accessing Source Directory .*\\none\\$'), 'robocopy', windows(d + '/none'), windows(b))
    expect(16, rx(r'^ERROR : Invalid Parameter #3 : "/nothing"$'), 'robocopy', windows(a), windows(b), '/nothing')
    expect(16, rx('No Destination Directory'), 'robocopy', windows(a))


def main():
    names = sys.argv[2:] or ['choice', 'more', 'tree', 'clip', 'forfiles', 'tzutil', 'lists', 'takeown', 'waitfor', 'sc', 'xcopy', 'powercfg', 'robocopy',
                             'volumes', 'delete', 'scripts']
    for name in names:
        test = globals()['test_' + name]
        before = failures
        with tempfile.TemporaryDirectory(prefix='lsw-commands-') as d:
            if test.__code__.co_argcount:
                test(d)
            else:
                test()
        print('%s: %s' % (name, 'failed' if failures > before else 'fine'), flush=True)
    print('commands: %d checks, %d failures' % (checks, failures))
    return min(failures, 100)


sys.exit(main())
