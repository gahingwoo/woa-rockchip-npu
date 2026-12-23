#!/usr/bin/env python3
# scripts.py - mistakes in .cmd and .ps1 files that only show on a user's
# Windows: this reads them on any machine, in a second.
#
#   scripts.py [--known known.txt] <folder or file> ...
#   scripts.py --selftest
#
# .cmd  - every line ends in CR LF. cmd.exe reads a file with LF alone in
#         blocks and can miss a label at the edge of one: "The system cannot
#         find the batch label specified", on some machines, for some files.
#       - every "goto x" and "call :x" has its label
#       - plain ASCII: cmd.exe reads anything else in the machine's code page
# .ps1  - plain ASCII, or UTF-8 with a BOM: Windows PowerShell 5.1 takes a file
#         without one for the machine's code page
# both  - a script that takes a driver out of Windows' driver database does it
#         in both: one is in the DRIVERS hive, one (for boot drivers) in SYSTEM
#
# Files are read as git checks them out, so .gitattributes decides line ends.
#
# SPDX-License-Identifier: GPL-2.0-only

import os
import re
import sys


def labels(text):
    out = []
    lines = [l for l in text.splitlines() if not re.match(r'\s*@?\s*(rem\b|::)', l, re.I)]
    have = {m[1].lower() for l in lines if (m := re.match(r'\s*:([\w.\-]+)', l))} | {'eof'}
    for l in lines:
        l = re.sub(r'\becho\b[^&|)]*', '', l, flags=re.I)
        # "goto :eof" and "goto name"; %x% in a name cannot be known here
        for m in re.finditer(r'\bgoto\s*:?\s*([\w.\-%!]+)|\bcall\s+:([\w.\-%!]+)', l, re.I):
            name = (m[1] or m[2]).lower()
            if not re.search('[%!]', name) and name not in have:
                out.append(f'no label :{name}')
    return out


def check(name, raw):
    p, ext = [], os.path.splitext(name)[1].lower()
    bom = raw[:3] == b'\xef\xbb\xbf'
    text = raw.decode('utf-16' if raw[:2] in (b'\xff\xfe', b'\xfe\xff') else 'utf-8', 'replace')
    high = next((n for n, l in enumerate(text.lstrip('\ufeff').splitlines(), 1) if not l.isascii()), None)
    if ext in ('.cmd', '.bat'):
        lone = len(re.findall(rb'(?<!\r)\n', raw))
        if lone:
            p.append(f'{lone} lines end in LF alone: cmd.exe can miss a label (add the file to .gitattributes)')
        if high or bom:
            p.append(f'line {high or 1} is not plain ASCII')
        p += labels(text)
    elif high and not bom and raw[:2] not in (b'\xff\xfe', b'\xfe\xff'):
        p.append(f'line {high} is not plain ASCII and the file has no BOM: Windows PowerShell 5.1 reads it wrong')
    code = '\n'.join(l for l in text.splitlines() if not re.match(r'\s*(rem\b|::|#)', l, re.I))
    if re.search(r'DriverDatabase\\DeviceIds', code) and re.search(r'reg delete|Remove-ItemProperty|DeleteValue', code):
        if not re.search(r'config\\SYSTEM\b|HKLM:?\\SYSTEM\\DriverDatabase|\bSYSTEM\b.{0,12}\bDRIVERS\b|\bDRIVERS\b.{0,12}\bSYSTEM\b', code):
            p.append('takes a driver out of the driver database of the DRIVERS hive only: SYSTEM has another one')
    return list(dict.fromkeys(p))


def selftest():
    ok = b'@echo off\r\ncall :sub 1\r\nif errorlevel 1 goto bad\r\ngoto :eof\r\n:sub\r\necho goto nowhere\r\nexit /b 0\r\n:bad\r\n'
    assert check('a.cmd', ok) == [], check('a.cmd', ok)
    assert 'LF alone' in check('a.cmd', ok.replace(b'\r\n', b'\n'))[0]
    assert 'LF alone' in check('a.cmd', ok + b'x\n')[0]
    assert check('a.cmd', ok.replace(b':sub\r', b':sup\r')) == ['no label :sub']
    assert 'ASCII' in check('a.cmd', ok + 'echo \u00e9\r\n'.encode())[0]
    assert 'BOM' in check('a.ps1', 'Write-Host "\u00e9"\n'.encode())[0]
    assert check('a.ps1', 'Write-Host "\u00e9"\n'.encode('utf-8-sig')) == []
    one = b"Remove-ItemProperty -LiteralPath 'HKLM:\\DRIVERS\\DriverDatabase\\DeviceIds\\x' -Name y\n"
    assert 'hive only' in check('a.ps1', one)[0]
    both = b"foreach ($h in 'DRIVERS', 'SYSTEM') { Remove-ItemProperty \"HKLM:\\$h\\DriverDatabase\\DeviceIds\\x\" y }\n"
    assert check('a.ps1', both) == []
    print('scripts.py: self-test passed')


def main():
    a, known = sys.argv[1:], []
    if a == ['--selftest']:
        return selftest()
    if a[:1] == ['--known']:
        known = [k for l in open(a[1], encoding='utf-8') if (k := l.split('#')[0].strip())]
        a = a[2:]
    files = []
    for x in a:
        if os.path.isdir(x):
            files += [os.path.join(d, f) for d, _, fs in os.walk(x) for f in fs]
        else:
            files.append(x)
    files = sorted(f for f in files if f.lower().endswith(('.cmd', '.bat', '.ps1')))
    if not files:
        sys.exit('no .cmd or .ps1 file found')
    bad = 0
    for f in files:
        with open(f, 'rb') as h:
            for p in check(f, h.read()):
                line = f'{os.path.basename(f)}: {p}'
                if any(k in line for k in known):
                    print('known:', line)
                    continue
                bad += 1
                print(f'::error file={f}::{line}' if os.environ.get('CI') else f'ERROR {f}: {p}')
    print(f'{len(files)} scripts read, {bad} problems')
    sys.exit(bool(bad))


if __name__ == '__main__':
    main()
