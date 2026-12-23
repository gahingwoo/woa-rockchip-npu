#!/usr/bin/env python3
# isr.py - what may an interrupt routine reach?
#
#   isr.py [--known known.txt] [--root Function ...] <driver folder> ...
#   isr.py --selftest
#
# For each driver: from its interrupt routines (WDF_INTERRUPT_CONFIG_INIT,
# EVT_WDF_INTERRUPT_ISR, and those named with --root) follow the calls inside
# the driver's own source, and report a kernel routine that may not run at
# that level. rk3xi2c mapped its buffers in the ISR for months, which showed as
# MEMORY_MANAGEMENT crashes in other drivers and only while USB-C was polled.
#
# It reads text and follows names: a call through a function pointer is not
# seen, a macro is. Interrupt objects that ask for PassiveHandling are left
# out. What is meant is marked in the known file with the reason.
#
# SPDX-License-Identifier: GPL-2.0-only

import glob
import os
import re
import sys

# Documented for PASSIVE_LEVEL, APC_LEVEL or DISPATCH_LEVEL at most.
BAD = re.compile(r'^(MmGetSystemAddressForMdl(Safe)?|MmMapLockedPages\w*|MmUnmapLockedPages|MmMapIoSpace\w*|MmUnmapIoSpace|'
                 r'MmAllocate\w+|MmFree\w+|ExAllocatePool\w*|ExFreePool\w*|KeWaitFor\w+|KeDelayExecutionThread|KeSetEvent|'
                 r'KeAcquireSpinLock|KeAcquireSpinLockAtDpcLevel|ExAcquireFastMutex\w*|ExAcquireResource\w+|'
                 r'Zw\w+|RtlWriteRegistryValue|RtlQueryRegistryValues\w*|PsCreateSystemThread|IoAllocateWorkItem|'
                 r'WdfRequestComplete\w*|WdfMemoryCreate\w*|WdfSpinLockAcquire|WdfWaitLockAcquire|WdfRegistry\w+|'
                 r'WdfIoTarget\w+Synchronously|WdfTimerStart|WdfWorkItemEnqueue|WdfRequestRetrieve\w+Mdl)$')
WORDS = {'if', 'for', 'while', 'switch', 'return', 'sizeof', 'defined', 'do', 'else', 'case'}


def clean(text):
    """Without comments, strings and #if 0 parts; line numbers stay."""
    keep = lambda m: '\n' * m[0].count('\n') + ' '
    text = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', keep, text, flags=re.S)
    return re.sub(r'^[ \t]*#[ \t]*if[ \t]+0\b.*?^[ \t]*#[ \t]*(?:endif|else)[^\n]*', keep, text, flags=re.S | re.M)


def functions(path, text):
    """{name: (path, line, body)}: a name, a parameter list, then a brace."""
    out = {}
    for m in re.finditer(r'\b([A-Za-z_][\w:]*)[ \t\r\n]*\(', text):
        name = m[1]
        if name in WORDS:
            continue
        i, depth = m.end(), 1
        while i < len(text) and depth:
            depth += {'(': 1, ')': -1}.get(text[i], 0)
            i += 1
        rest = re.match(r'\s*(?:const\b|noexcept\b|override\b|\s)*\{', text[i:])
        if not rest or depth:
            continue
        j, depth = i + rest.end(), 1
        while j < len(text) and depth:
            depth += {'{': 1, '}': -1}.get(text[j], 0)
            j += 1
        out.setdefault(name, (path, text.count('\n', 0, m.start()) + 1, text[i:j]))
    return out


def macros(text):
    """{name: body} of the function-like macros."""
    return {m[1]: m[2] for m in re.finditer(r'^[ \t]*#[ \t]*define[ \t]+(\w+)\([^)\n]*\)((?:[^\n]*\\\r?\n)*[^\n]*)', text, re.M)}


def check(sources, extra=()):
    """sources: {path: text}. -> problems"""
    funcs, macs, roots = {}, {}, set(extra)
    for path, text in sources.items():
        text = clean(text)
        funcs.update({k: v for k, v in functions(path, text).items() if k not in funcs})
        macs.update(macros(text))
        roots |= set(re.findall(r'\bEVT_WDF_INTERRUPT_ISR\s+(\w+)\s*;', text))
        roots |= set(re.findall(r'\bWDF_INTERRUPT_CONFIG_INIT\s*\(\s*[^,]+,\s*(\w+)', text))
        if re.search(r'PassiveHandling\s*=\s*TRUE', text):
            # The routine of that object runs at PASSIVE_LEVEL. Which one it
            # is cannot be told apart here, so the file's own are left out.
            roots -= set(re.findall(r'\bWDF_INTERRUPT_CONFIG_INIT\s*\(\s*[^,]+,\s*(\w+)', text))
    problems = []
    for root in sorted(r for r in roots if r in funcs):
        seen, todo = {root}, [(root, [root])]
        while todo:
            name, way = todo.pop(0)
            body = funcs[name][2] if name in funcs else macs[name]
            for m in re.finditer(r'\b([A-Za-z_]\w*)\s*\(', body):
                c = m[1]
                if BAD.match(c) and c not in funcs:
                    f = next(funcs[w] for w in reversed(way) if w in funcs)
                    p = f'{os.path.basename(f[0])}: {" > ".join(way)} calls {c}, not allowed in an interrupt routine'
                    if p not in problems:
                        problems.append(p)
                elif c not in seen and (c in funcs or c in macs):
                    seen.add(c)
                    todo.append((c, way + [c]))
    return problems, len([r for r in roots if r in funcs])


def selftest():
    src = '''EVT_WDF_INTERRUPT_ISR MyIsr;
#define GET(x) MdlByte (x)
static int MdlByte (int x) { return *(int *)MmGetSystemAddressForMdlSafe (x, 0); }
/* ZwClose (h); */
BOOLEAN MyIsr (WDFINTERRUPT I, ULONG M) { if (M) { GET (1); } return TRUE; }
void Passive (void) { ZwClose (0); }
'''
    got, n = check({'a.c': src})
    assert n == 1 and got == ['a.c: MyIsr > GET > MdlByte calls MmGetSystemAddressForMdlSafe, not allowed in an interrupt routine'], got
    assert check({'a.c': src.replace('MmGetSystemAddressForMdlSafe (x, 0)', 'Mapped')})[0] == []
    assert check({'a.c': src + 'void P (void) { WDF_INTERRUPT_CONFIG_INIT (&c, MyIsr, 0); c.PassiveHandling = TRUE; }'})[0] == []
    assert 'ZwClose' in check({'a.c': src}, ['Passive'])[0][-1] or 'ZwClose' in check({'a.c': src}, ['Passive'])[0][0]
    print('isr.py: self-test passed')


def main():
    a, known, extra = sys.argv[1:], [], []
    if a == ['--selftest']:
        return selftest()
    while a and a[0] in ('--known', '--root'):
        if a[0] == '--known':
            known = [k for l in open(a[1], encoding='utf-8') if (k := l.split('#')[0].strip())]
        else:
            extra.append(a[1])
        a = a[2:]
    folders = [x for p in a for x in sorted({os.path.dirname(v) for v in glob.glob(os.path.join(p, '**', '*.vcxproj'), recursive=True)})]
    if not folders:
        sys.exit('no driver folder (.vcxproj) found')
    bad = total = 0
    for d in folders:
        files = [f for e in ('c', 'cpp', 'h') for f in glob.glob(os.path.join(d, '**', '*.' + e), recursive=True) if '/test/' not in f]
        problems, n = check({f: open(f, encoding='utf-8', errors='replace').read() for f in files}, extra)
        total += n
        for p in problems:
            if any(k in p for k in known):
                print('known:', p)
                continue
            bad += 1
            print(('::error::' if os.environ.get('CI') else 'ERROR ') + f'{d}: {p}')
    print(f'{len(folders)} drivers, {total} interrupt routines followed, {bad} problems')
    if not total:
        sys.exit('no interrupt routine found: the check does not see anything')
    sys.exit(bool(bad))


if __name__ == '__main__':
    main()
