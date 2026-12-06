#!/usr/bin/env python3
"""wasmcheck: what pkgcheck is for an .app, for a WebAssembly app (.wasm).

    tools/wasmcheck.py hello.wasm [more.wasm ...]
    tools/wasmcheck.py --json hello.wasm         one JSON object per app

A .wasm app has no machine code to inspect: the wasm package interprets it, and
everything it can do to the board is a call through the "rpc" import module,
which checks every pointer against the app's own memory. So the questions here are
not about addresses but about whether it will run at all, asked before it is
published rather than on somebody's board:

  * it is a WebAssembly module, well formed section by section;
  * it names itself: an "rpc_app" custom section with a command name, a version
    and a help line (RPC_APP in C, rpc::app! in Rust);
  * every import is a function of the "rpc" module that the runtime provides,
    with the signature the runtime gives it (read from os/apps/wasm/imports.cpp,
    so this cannot drift from what a board has);
  * it exports rpc_main () -> i32 (or _start () -> ());
  * it exports __heap_base and __data_end, so the runtime can give it the memory
    it uses rather than whole 64 KB pages, without which it cannot run on a Pico;
  * it is at most 32 KB.

The runtime validates every function body when it loads a module (and `pkg
install` has it do so), so this does not; os/host/wasmrt_test.cpp holds that
part to account.
"""
import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
IMPORTS_CPP = os.path.join(HERE, '..', 'os', 'apps', 'wasm', 'imports.cpp')
MAX_BYTES = 32 * 1024
NAME_RE = re.compile(r'^[a-z][a-z0-9_-]{0,18}$')
VALTYPE = {0x7f: 'i', 0x7e: 'I', 0x7d: 'f', 0x7c: 'F'}


def load_api(path=IMPORTS_CPP):
    """name -> WAMR signature ("(ii)i") from the runtime's own table."""
    api = {}
    for m in re.finditer(r'\{"(\w+)",\s*\(void \*\)\w+,\s*"([^"]*)"', open(path).read()):
        api[m.group(1)] = m.group(2)
    return api


class Bad(Exception):
    pass


class Reader:
    def __init__(self, data, start=0, end=None):
        self.d, self.p = data, start
        self.end = len(data) if end is None else end

    def byte(self):
        if self.p >= self.end:
            raise Bad('cut short')
        b = self.d[self.p]
        self.p += 1
        return b

    def u32(self):
        v = shift = 0
        while True:
            b = self.byte()
            v |= (b & 0x7f) << shift
            if not b & 0x80:
                return v
            shift += 7
            if shift > 28:
                raise Bad('a number is too long')

    def take(self, n):
        if n > self.end - self.p:
            raise Bad('cut short')
        s = self.d[self.p:self.p + n]
        self.p += n
        return s

    def name(self):
        return self.take(self.u32()).decode('utf-8', 'replace')


def sig_of(params, results):
    return '(' + ''.join(VALTYPE.get(t, '?') for t in params) + ')' + \
           ''.join(VALTYPE.get(t, '?') for t in results)


def check(path, api):
    """{'errors': [...], 'warnings': [...], 'app': {...}} for one file."""
    out = {'file': path, 'errors': [], 'warnings': [], 'app': None}
    data = open(path, 'rb').read()
    err = out['errors'].append
    if len(data) > MAX_BYTES:
        err('%d bytes; an app can be at most %d' % (len(data), MAX_BYTES))
    if data[:4] != b'\0asm':
        err('not a WebAssembly module')
        return out
    if data[4:8] != b'\x01\0\0\0':
        err('not binary format version 1')
        return out
    types, imports, exports, globals_, funcs = [], [], {}, [], 0
    try:
        r = Reader(data, 8)
        while r.p < r.end:
            sid = r.byte()
            size = r.u32()
            s = Reader(data, r.p, r.p + size)
            r.take(size)
            if sid == 0:
                nm = s.name()
                if nm == 'rpc_app':
                    if out['app'] is not None:
                        err('two rpc_app sections')
                    body = data[s.p:s.end]
                    parts = body[1:].split(b'\0')
                    if not body or body[0] != 1 or len(parts) < 4:
                        err('the rpc_app section is malformed')
                    else:
                        name, ver, hlp = (p.decode('ascii', 'replace') for p in parts[:3])
                        out['app'] = {'name': name, 'version': ver, 'help': hlp}
            elif sid == 1:
                for _ in range(s.u32()):
                    if s.byte() != 0x60:
                        raise Bad('a type that is not a function type')
                    params = [s.byte() for _ in range(s.u32())]
                    results = [s.byte() for _ in range(s.u32())]
                    types.append((params, results))
            elif sid == 2:
                for _ in range(s.u32()):
                    mod, field, kind = s.name(), s.name(), s.byte()
                    if kind == 0:
                        imports.append((mod, field, s.u32()))
                    else:
                        imports.append((mod, field, None))
                        break
            elif sid == 3:
                funcs = s.u32()
            elif sid == 6:
                for _ in range(s.u32()):
                    s.byte()
                    s.byte()
                    op = s.byte()
                    val = s.u32() if op == 0x41 else None
                    while s.byte() != 0x0b:
                        pass
                    globals_.append(val)
            elif sid == 7:
                for _ in range(s.u32()):
                    nm, kind, idx = s.name(), s.byte(), s.u32()
                    exports[nm] = (kind, idx)
    except Bad as e:
        err(str(e))
        return out

    a = out['app']
    if a is None:
        err('no rpc_app section: name it with RPC_APP(...) (C) or rpc::app!(...) (Rust)')
    else:
        if not NAME_RE.match(a['name']):
            err("'%s' is not a command name (a-z first, then a-z 0-9 - _, 19 at most)" % a['name'])
        if not 0 < len(a['version']) < 12:
            err('the version must be 1 to 11 characters')
        if len(a['help']) > 47:
            err('the help line is longer than 47 characters')

    nimp = 0
    for mod, field, t in imports:
        if t is None or mod != 'rpc':
            err('imports %s.%s, which the OS does not provide%s' % (
                mod, field, ' (WASI: printf, malloc and friends; use the rpc calls)'
                if mod.startswith('wasi') else ''))
            continue
        nimp += 1
        if field not in api:
            err('imports rpc.%s, which the runtime does not have' % field)
        elif t >= len(types) or sig_of(*types[t]) != api[field]:
            err('rpc.%s has the signature %s; the runtime gives it %s' % (
                field, sig_of(*types[t]) if t < len(types) else '?', api[field]))

    entry = exports.get('rpc_main') or exports.get('_start')
    if not entry or entry[0] != 0:
        err('no entry point: export rpc_main (RPC_MAIN in C)')
    for marker in ('__heap_base', '__data_end'):
        if marker not in exports:
            out['warnings'].append(
                'does not export %s, so the runtime cannot shrink its memory to what it '
                'uses: it gets whole 64 KB pages, more than a Pico has for an app' % marker)
    if a and not out['errors']:
        hb = exports.get('__heap_base')
        if hb and hb[0] == 3 and hb[1] < len(globals_) and globals_[hb[1]] is not None:
            a['memory'] = globals_[hb[1]]
    out['size'] = len(data)
    return out


def main(argv):
    as_json = '--json' in argv
    files = [a for a in argv if not a.startswith('--')]
    if not files:
        print(__doc__)
        return 2
    api = load_api()
    bad = 0
    for f in files:
        res = check(f, api)
        bad += bool(res['errors'])
        if as_json:
            print(json.dumps(res))
            continue
        for e in res['errors']:
            print('%s: error: %s' % (f, e))
        for w in res['warnings']:
            print('%s: warning: %s' % (f, w))
        if not res['errors']:
            a = res['app']
            print('%s: ok  %s %s, %d bytes%s' % (f, a['name'], a['version'], res['size'],
                  ', memory %d bytes' % a['memory'] if 'memory' in a else ''))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
