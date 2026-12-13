"""Check live reuse decisions using tiny synthetic ELF64 relocatable files."""
import hashlib
from pathlib import Path
import runpy
import struct
import tempfile
import unittest

reuse = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'core/guest/module-reuse.py'))


def module(build_id=b'a', token=b'12345678', change=None):
    sections = [
        ('.text', 1, 6, b'code'),
        ('.data', 1, 3, b'data'),
        ('.rela.text', 4, 0, b'reloc'),
        ('__versions', 1, 2, b'crc'),
        ('.modinfo', 1, 2, b'vermagic'),
        ('.note.gnu.build-id', 7, 2, struct.pack('<III', 4, 20, 3) + b'GNU\0' + build_id * 20),
        ('.debug_info', 1, 0, b'debug' + build_id),
        ('.rodata.str1.8', 1, 0x32, b'/diagnostic-builds/linux-msft-wsl-6.18.58.1/attempt-' +
         token + b'/workspace/kernel/include/linux/example.h\0'),
    ]
    names = b'\0.shstrtab\0' + b''.join(s[0].encode() + b'\0' for s in sections)
    sections.insert(0, ('.shstrtab', 3, 0, names))
    table = bytearray(64)
    data = bytearray(64)
    for name, kind, flags, payload in sections:
        if name == change:
            payload = bytes([payload[0] ^ 1]) + payload[1:]
        table += struct.pack('<IIQQQQIIQQ', names.index(name.encode()), kind, flags, 0,
                             len(data), len(payload), 0, 0, 1, 0)
        data.extend(payload)
    data[:6] = b'\x7fELF\x02\x01'
    struct.pack_into('<HH', data, 16, 1, 62)
    struct.pack_into('<Q', data, 40, len(data))
    struct.pack_into('<HHH', data, 58, 64, len(sections) + 1, 1)
    return data + table


class EquivalenceTests(unittest.TestCase):
    def compare(self, old, bad_hash=False):
        with tempfile.TemporaryDirectory() as tmp:
            a, b = Path(tmp) / 'a', Path(tmp) / 'b'
            current = module()
            a.write_bytes(current)
            b.write_bytes(old)
            return reuse['equivalent_module'](
                a, b, hashlib.sha256(current).hexdigest(),
                '0' * 64 if bad_hash else hashlib.sha256(old).hexdigest())

    def test_only_non_runtime_differences_allowed(self):
        self.assertTrue(self.compare(module()))
        self.assertTrue(self.compare(module(b'b', b'6v8q3i9z')))
        for section in ('.text', '.data', '.rela.text', '__versions', '.modinfo',
                        '.rodata.str1.8', '.note.gnu.build-id', '.shstrtab'):
            with self.subTest(section=section):
                self.assertFalse(self.compare(module(b'b', change=section)))

    def test_layout_and_file_identity_are_required(self):
        self.assertFalse(self.compare(module(b'b')[:-1]))
        self.assertFalse(self.compare(module(b'b', b'invalid!')))
        changed = module(b'b')
        changed[-1] ^= 1
        self.assertFalse(self.compare(changed))
        with self.assertRaisesRegex(ValueError, 'changed'):
            self.compare(module(), bad_hash=True)
