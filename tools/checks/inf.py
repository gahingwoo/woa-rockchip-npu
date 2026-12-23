#!/usr/bin/env python3
# inf.py - read every driver's INF the way Windows does and look for what
# would only show on a board or after an hour of building.
#
#   inf.py [--known known.txt] <folder or .inf/.inx> ...
#   inf.py --boards <drivers.tsv> <board-ids.tsv> <drivers folder>
#   inf.py --selftest
#
# For each INF: every section it names exists, every file it copies is listed
# in SourceDisksFiles, the service it adds starts a file it copies, every
# %string% has a text, the date and version of DriverVer can be read and are
# not in the future, the class and its GUID belong together, and it is for
# ARM64 with a build number Windows understands.
#
# --boards: for each line of board-ids.tsv, does the INF in the source take
# that ID on each Windows build the line names, and is the driver on the
# board's list? check_ids.py asks the same of
# the finished package; this needs no build. Drivers of other repositories
# are left out.
#
# InfVerif (static-analysis.yml) checks far more, but needs Windows and a build.
#
# SPDX-License-Identifier: GPL-2.0-only

import datetime
import glob
import os
import re
import sys

BUILDS = (19041, 19045, 22000, 22621, 22631, 26100, 26200, 26300)
CLASSES = {     # Microsoft's "System-Defined Device Setup Classes"
    'system': '4d36e97d-e325-11ce-bfc1-08002be10318', 'net': '4d36e972-e325-11ce-bfc1-08002be10318',
    'display': '4d36e968-e325-11ce-bfc1-08002be10318', 'media': '4d36e96c-e325-11ce-bfc1-08002be10318',
    'hidclass': '745a17a0-74d3-11d0-b6fe-00a0c90f57da', 'usb': '36fc9e60-c465-11cf-8056-444553540000',
    'bluetooth': 'e0cbf06c-cd8b-4647-bb8a-263b43f0f974', 'scsiadapter': '4d36e97b-e325-11ce-bfc1-08002be10318',
    'ports': '4d36e978-e325-11ce-bfc1-08002be10318', 'sdhost': 'a0a588a4-c46f-4b37-b7ea-c82fe89870c6',
    'camera': 'ca3e7ab9-b4c3-4ae6-8251-579ef933890f', 'computeaccelerator': 'f01a9d53-3ff6-48d2-9f97-c8a7004be10c',
}


def text_of(path):
    with open(path, 'rb') as f:
        raw = f.read()
    return raw.decode('utf-16' if raw[:2] in (b'\xff\xfe', b'\xfe\xff') else 'utf-8-sig', 'replace')


def uncomment(line):
    out, quoted = '', False
    for c in line:
        if c == '"':
            quoted = not quoted
        if c == ';' and not quoted:
            break
        out += c
    return out.strip()


def split(value):
    """The comma separated fields; a comma inside quotes stays."""
    return [x.strip().strip('"') for x in re.findall(r'((?:"[^"]*"|[^,"])*)(?:,|$)', value)][:-1] or ['']


class Inf:
    def __init__(self, path, text=None):
        self.path, self.text = path, text_of(path) if text is None else text
        self.sections, cur, hold = {}, None, ''
        for line in self.text.splitlines():
            line = hold + uncomment(line)
            hold = ''
            if line.endswith('\\') and not line.endswith('\\\\') and '"' not in line[-2:]:
                hold = line[:-1]
                continue
            if line.startswith('[') and line.endswith(']'):
                cur = self.sections.setdefault(line[1:-1].strip().lower(), [])
            elif cur is not None and line:
                k, eq, v = line.partition('=')
                cur.append((k.strip(), v.strip() if eq else None))
        self.strings = {k.lower() for s in self.sections if s == 'strings' or s.startswith('strings.')
                        for k, _ in self.sections[s]}
        self.template = path.lower().endswith('.inx')

    def get(self, section, key):
        return [v for k, v in self.sections.get(section.lower(), []) if k.lower() == key.lower() and v is not None]

    def models(self):
        """[(decoration, lowest build, models section, its lines)] for ARM64."""
        out = []
        for _, v in self.sections.get('manufacturer', []):
            f = split(v or '')
            for d in f[1:]:
                if re.match(r'nt(arm64|\$arch\$)', d, re.I):
                    m = re.fullmatch(r'nt(?:arm64|\$arch\$)(?:\.10\.0(?:\.\d*\.\d*(?:\.(\d+))?)?)?', d, re.I)
                    name = f'{f[0]}.{d}'
                    out.append((d, int(m[1] or 0) if m else None, name, self.sections.get(name.lower())))
        return out

    def ids(self, build):
        """The hardware IDs this INF takes on a build of Windows."""
        fit = [(lo, lines) for _, lo, _, lines in self.models() if lo is not None and lo <= build and lines is not None]
        if not fit:
            return set()
        top = max(lo for lo, _ in fit)
        return {x.upper() for lo, lines in fit if lo == top for _, v in lines for x in split(v or '')[1:]}


def install_sections(inf, name):
    """The section Windows picks for a [DDInstall] name on ARM64."""
    for suffix in ('.ntarm64', '.nt$arch$', '.nt', ''):
        if name.lower() + suffix in inf.sections:
            return name + suffix
    return None


def check(inf, today=None):
    p, have = [], inf.sections
    if 'version' not in have:
        return ['no [Version] section']
    for want in ('Signature', 'Class', 'ClassGuid', 'Provider', 'CatalogFile'):
        if not inf.get('Version', want) and not (want == 'CatalogFile' and inf.get('Version', 'CatalogFile.NTARM64')):
            p.append(f'[Version] has no {want}')
    cls, guid = (inf.get('Version', 'Class') or [''])[0].lower(), (inf.get('Version', 'ClassGuid') or [''])[0].strip('{}').lower()
    if cls in CLASSES and guid and guid != CLASSES[cls]:
        p.append(f'Class {cls} does not belong to ClassGuid {guid}')

    ver = (inf.get('Version', 'DriverVer') or [''])[0]
    if ver:                     # empty: stampinf fills it in
        m = re.fullmatch(r'(\d\d)/(\d\d)/(\d{4})\s*,\s*(\d+)\.(\d+)\.(\d+)\.(\d+)', ver)
        try:
            day = datetime.date(int(m[3]), int(m[1]), int(m[2]))
            if day > (today or datetime.date.today()) + datetime.timedelta(1):
                p.append(f'DriverVer {ver} is in the future: Windows ranks it above every later build')
        except (TypeError, ValueError):
            p.append(f'DriverVer "{ver}" is not mm/dd/yyyy,a.b.c.d')
        if m and max(int(x) for x in m.groups()[3:]) > 65535:
            p.append(f'DriverVer {ver}: a part above 65535')

    listed = {k.lower() for s in have if s.startswith('sourcedisksfiles') for k, _ in have[s]}
    models = inf.models()
    if not models:
        p.append('no models for ARM64 in [Manufacturer]')
    copied, installs = set(), set()

    def copy(value, where):
        for c in split(value):
            if c.startswith('@'):
                copied.add(c[1:].lower())
                if c[1:].lower() not in listed:
                    p.append(f'{where} copies {c[1:]}, which [SourceDisksFiles] does not list')
            elif c and c.lower() not in have:
                p.append(f'{where}: CopyFiles names [{c}], which is not there')
            elif c:
                for k, v in have[c.lower()]:
                    f = split(k)
                    src = (f[1] if len(f) > 1 and f[1] else f[0]).lower()
                    copied.add(f[0].lower())
                    if src not in listed:
                        p.append(f'[{c}] copies {src}, which [SourceDisksFiles] does not list')

    for dec, lo, name, lines in models:
        if lo is None:
            p.append(f'[Manufacturer]: "{dec}" is not a decoration like NTARM64.10.0...19041')
        if lines is None:
            p.append(f'[Manufacturer] names [{name}], which is not there')
            continue
        for desc, v in lines:
            f = split(v or '')
            if len(f) < 2 or not f[1]:
                if f[0]:
                    p.append(f'[{name}]: {desc} has no hardware ID')
                continue
            sec = install_sections(inf, f[0])
            if not sec:
                p.append(f'[{name}]: no install section [{f[0]}]')
                continue
            installs.add((f[0], sec))
    for base, sec in sorted(installs):
        for k, v in have[sec.lower()]:
            if k.lower() == 'copyfiles':
                copy(v, f'[{sec}]')
            if k.lower() in ('addreg', 'delreg'):
                p.extend(f'[{sec}]: {k} names [{r}], which is not there' for r in split(v) if r and r.lower() not in have)
        inbox = bool(inf.get(sec, 'Include') or inf.get(sec, 'Needs'))
        svc = next((s for s in (sec + '.services', base + '.services', base + '.nt.services') if s.lower() in have), None)
        if not svc:
            if not inbox:
                p.append(f'[{sec}] has no .Services section: the device would start without a driver')
            continue
        for k, v in have[svc.lower()]:
            if k.lower() != 'addservice':
                continue
            f = split(v)
            if not f[0]:
                continue
            if len(f) < 3 or f[2].lower() not in have:
                p.append(f'[{svc}]: AddService names [{f[2] if len(f) > 2 else ""}], which is not there')
                continue
            exe = (inf.get(f[2], 'ServiceBinary') or [''])[0]
            if not exe:
                p.append(f'[{f[2]}] has no ServiceBinary')
            elif os.path.basename(exe.replace('\\', '/')).lower() == 'wudfrd.sys':
                pass            # Windows' own host of user-mode drivers
            elif re.match(r'%1[23]%', exe) and os.path.basename(exe.replace('\\', '/')).lower() not in copied and not inbox:
                p.append(f'[{f[2]}] starts {exe}, which the INF does not copy')
            for r in split((inf.get(f[2], 'AddReg') or [''])[0]):
                if r and r.lower() not in have:
                    p.append(f'[{f[2]}]: AddReg names [{r}], which is not there')

    body = '\n'.join(uncomment(l) for l in inf.text.splitlines())
    for s in sorted({m.lower() for m in re.findall(r'%([A-Za-z_][\w.\- ]*)%', body)} - inf.strings):
        if s not in ('systemroot',):
            p.append(f'%{s}% has no line in [Strings]')
    if '\x00' in inf.text or '\ufffd' in inf.text:
        p.append('bytes that are no text: save it as UTF-8 or as UTF-16 with a BOM')
    return list(dict.fromkeys(p))


def find(paths):
    for p in paths:
        if os.path.isdir(p):
            yield from sorted(f for e in ('inf', 'inx') for f in glob.glob(os.path.join(p, '**', '*.' + e), recursive=True))
        else:
            yield p


def boards(drivers_tsv, ids_tsv, folder):
    """Problems of the board lists against the INFs in the source."""
    rows, problems = {}, []

    def on(row):
        out = set(row[1].split(','))
        return out | {'tspi3m', 'cm5io', 'rock4d'} if 'all' in out else out
    for l in open(drivers_tsv, encoding='utf-8'):
        f = l.split()
        if f and not l.startswith('#') and len(f) >= 4:
            rows[f[0]] = f
    infs = {os.path.splitext(os.path.basename(p))[0].lower(): Inf(p) for p in find([folder])}
    seen = 0
    for n, l in enumerate(open(ids_tsv, encoding='utf-8'), 1):
        f = l.split()
        if not f or l.startswith('#'):
            continue
        if len(f) != 4:
            problems.append(f'{os.path.basename(ids_tsv)} line {n}: want 4 columns, got {len(f)}')
            continue
        lo, _, hi = f[2].partition('-')
        lo, hi = (19041, 22631) if f[2] == 'RK3576' else (int(lo), int(hi or 99999))
        want = f[3].split(',')
        for d in want:
            if d not in rows:
                problems.append(f'line {n}: {d} has no line in {os.path.basename(drivers_tsv)}')
        for b in f[0].split(','):
            if not any(b in on(rows[d]) for d in want if d in rows):
                problems.append(f'line {n}: {f[1]} is on {b}, but {f[3]} is not on its list in {os.path.basename(drivers_tsv)}')
        ours = [d for d in want if d in rows and rows[d][3] == 'woa']
        if len(ours) != len(want):
            continue            # the INF is in another repository
        lost = [d for d in ours if d.lower() not in infs]
        if lost:
            problems.append(f'line {n}: no {lost[0]}.inf or .inx below {folder}')
            continue
        for b in (x for x in BUILDS if lo <= x <= hi):
            seen += 1
            if not any(f[1].upper() in infs[d.lower()].ids(b) for d in ours):
                problems.append(f'line {n}: on build {b} no INF of {f[3]} takes {f[1]} ({f[0]})')
    if not seen:
        problems.append('nothing compared')
    return problems


GOOD = '''[Version]
Signature = "$WINDOWS NT$"
Class = System
ClassGuid = {4d36e97d-e325-11ce-bfc1-08002be10318}
Provider = %P%
CatalogFile = a.cat
DriverVer = 01/02/2026,1.2.3.4
[SourceDisksFiles]
a.sys = 1
[Manufacturer]
%P% = M,NTARM64.10.0...19041,NTARM64.10.0...22000
[M.NTARM64.10.0...19041]
%D% = I, ACPI\\ABCD0001
[M.NTARM64.10.0...22000]
%D% = I, ACPI\\ABCD0002
[I.NT]
CopyFiles = C
[C]
a.sys
[I.NT.Services]
AddService = a,2,S
[S]
ServiceBinary = %13%\\a.sys
[Strings]
P = "x"
D = "a, b ; c"
'''


def selftest():
    day = datetime.date(2026, 12, 23)

    def of(old='', new=''):
        assert old in GOOD, old
        return check(Inf('a.inf', GOOD.replace(old, new, 1) if old else GOOD), day)
    assert of() == [], of()
    for old, new, say in (
            ('a.sys = 1', 'b.sys = 1', 'SourceDisksFiles'), ('CopyFiles = C', 'CopyFiles = X', 'CopyFiles names [X]'),
            ('[S]', '[T]', 'AddService names [S]'), ('[I.NT.Services]', '[J.NT.Services]', 'no .Services'),
            ('%13%\\a.sys', '%13%\\c.sys', 'does not copy'), ('P = "x"', '', '%p% has no line'),
            ('01/02/2026', '02/01/2027', 'in the future'), ('01/02/2026', '2026-01-02', 'is not mm/dd/yyyy'),
            ('01/02/2026', '13/02/2026', 'is not mm/dd/yyyy'), ('Class = System', 'Class = Net', 'does not belong'),
            ('[M.NTARM64.10.0...22000]', '[M.NTARM64.10.0...22621]', 'names [M.NTARM64.10.0...22000]'),
            ('M,NTARM64.10.0...19041', 'M,NTARM64.10.0.19041', 'is not a decoration'),
            ('%D% = I, ACPI\\ABCD0001', '%D% = Z, ACPI\\ABCD0001', 'no install section [Z]')):
        got = of(old, new)
        assert any(say in g for g in got), (new, got)
    i = Inf('a.inf', GOOD)
    assert i.ids(19045) == {'ACPI\\ABCD0001'} and i.ids(26100) == {'ACPI\\ABCD0002'} and not i.ids(17763)
    print('inf.py: self-test passed')


def main():
    a = sys.argv[1:]
    if a == ['--selftest']:
        return selftest()
    known = []
    if a[:1] == ['--known']:
        known = [l.split('#')[0].strip() for l in open(a[1], encoding='utf-8')]
        known, a = [k for k in known if k], a[2:]
    if len(a) == 4 and a[0] == '--boards':
        found = [(a[2], p) for p in boards(*a[1:])]
        done = 'board lists compared with the INFs'
    elif a and not a[0].startswith('-'):
        files = list(find(a))
        found = [(f, p) for f in files for p in check(Inf(f))]
        done = f'{len(files)} INFs read'
        if not files:
            sys.exit('no INF found')
    else:
        sys.exit('usage: inf.py [--known file] <folder or file> ... | --boards <drivers.tsv> <board-ids.tsv> <folder> | --selftest')
    bad = 0
    for f, p in found:
        line = f'{os.path.basename(f)}: {p}'
        if any(k in line for k in known):
            print('known:', line)
            continue
        bad += 1
        print(f'::error file={f}::{line}' if os.environ.get('CI') else f'ERROR {f}: {p}')
    print(f'{done}, {bad} problems')
    sys.exit(bool(bad))


if __name__ == '__main__':
    main()
