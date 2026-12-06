#!/usr/bin/env python3
"""Tests for tools/wasmcheck.py: modules built byte by byte, one per case, each
checked for the answer it must get."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wasmcheck  # noqa: E402


def leb(v):
    out = bytearray()
    while True:
        b = v & 0x7f
        v >>= 7
        out.append(b | (0x80 if v else 0))
        if not v:
            return bytes(out)


def name(s):
    s = s.encode()
    return leb(len(s)) + s


def section(sid, body):
    return bytes([sid]) + leb(len(body)) + body


def module(imports=(('rpc', 'write', b'\x60\x02\x7f\x7f\x01\x7f'),), app=b'\x01t\x001.0\x00h\x00',
           markers=True, entry='rpc_main'):
    types = [t for _, _, t in imports] + [b'\x60\x00\x01\x7f']
    m = b'\0asm\x01\0\0\0'
    m += section(1, leb(len(types)) + b''.join(types))
    if imports:
        m += section(2, leb(len(imports)) + b''.join(
            name(mod) + name(f) + b'\x00' + leb(i) for i, (mod, f, _) in enumerate(imports)))
    m += section(3, leb(1) + leb(len(types) - 1))
    m += section(5, b'\x01\x00\x01')
    m += section(6, leb(3) + b'\x7f\x01\x41\x80\x08\x0b' + b'\x7f\x00\x41\x80\x08\x0b' * 2)
    ex = [name('memory') + b'\x02\x00', name(entry) + b'\x00' + leb(len(imports))]
    if markers:
        ex += [name('__data_end') + b'\x03\x01', name('__heap_base') + b'\x03\x02']
    m += section(7, leb(len(ex)) + b''.join(ex))
    m += section(10, leb(1) + leb(4) + b'\x00\x41\x00\x0b')
    if app is not None:
        m += section(0, name('rpc_app') + app)
    return m


class WasmCheckTest(unittest.TestCase):
    api = wasmcheck.load_api()

    def run_on(self, data):
        with tempfile.NamedTemporaryFile(suffix='.wasm', delete=False) as f:
            f.write(data)
        try:
            return wasmcheck.check(f.name, self.api)
        finally:
            os.unlink(f.name)

    def test_good(self):
        r = self.run_on(module())
        self.assertEqual(r['errors'], [])
        self.assertEqual(r['warnings'], [])
        self.assertEqual(r['app']['name'], 't')
        self.assertEqual(r['app']['memory'], 1024)

    def test_the_api_is_read_from_the_runtime(self):
        self.assertEqual(self.api.get('write'), '(ii)i')
        self.assertGreater(len(self.api), 30)

    def test_wasi_import_is_refused(self):
        r = self.run_on(module(imports=(('wasi_snapshot_preview1', 'fd_write',
                                         b'\x60\x04\x7f\x7f\x7f\x7f\x01\x7f'),)))
        self.assertTrue(any('wasi_snapshot_preview1.fd_write' in e for e in r['errors']))

    def test_unknown_call_is_refused(self):
        r = self.run_on(module(imports=(('rpc', 'launch_missiles', b'\x60\x00\x00'),)))
        self.assertTrue(any('does not have' in e for e in r['errors']))

    def test_wrong_signature_is_refused(self):
        r = self.run_on(module(imports=(('rpc', 'write', b'\x60\x01\x7f\x01\x7f'),)))
        self.assertTrue(any('signature' in e for e in r['errors']))

    def test_no_app_section(self):
        r = self.run_on(module(app=None))
        self.assertTrue(any('rpc_app' in e for e in r['errors']))

    def test_bad_name(self):
        r = self.run_on(module(app=b'\x01Hello\x001\x00h\x00'))
        self.assertTrue(any('command name' in e for e in r['errors']))

    def test_no_entry(self):
        r = self.run_on(module(entry='main'))
        self.assertTrue(any('entry point' in e for e in r['errors']))

    def test_no_markers_warns(self):
        r = self.run_on(module(markers=False))
        self.assertEqual(r['errors'], [])
        self.assertEqual(len(r['warnings']), 2)

    def test_every_prefix_is_answered(self):
        m = module()
        for n in range(len(m)):
            r = self.run_on(m[:n])
            self.assertTrue(r['errors'] or n in (8,), 'prefix %d accepted' % n)


if __name__ == '__main__':
    unittest.main()
