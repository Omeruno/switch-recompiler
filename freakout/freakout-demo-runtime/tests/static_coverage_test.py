import struct
from types import SimpleNamespace
import unittest

from capstone import Cs, CS_ARCH_X86, CS_MODE_32

from static_coverage import extend_static_coverage


class StaticCoverageTest(unittest.TestCase):
    def test_direct_call_and_relocated_jump_table(self):
        base = 0x400000
        entry = base + 0x1000
        table = base + 0x2000
        image = bytearray(b'\xcc' * 0x2100)
        image[0x1000:0x100c] = bytes.fromhex('e8 0b 00 00 00 ff 24 85 00 20 40 00')
        image[0x1010:0x1016] = bytes.fromhex('b8 01 00 00 00 c3')
        image[0x1020:0x1026] = bytes.fromhex('68 0c 20 40 00 c3')
        image[0x1030] = image[0x1040] = image[0x1050] = image[0x1060] = 0xc3
        image[0x1070] = 0xc3
        struct.pack_into('<5I', image, 0x2000,
                         entry + 0x20, entry + 0x12, entry + 0x40, entry + 0x30, entry + 0x50)
        struct.pack_into('<I', image, 0x2020, entry + 0x70)
        section = SimpleNamespace(VirtualAddress=0x1000, SizeOfRawData=0x100,
                                  Misc_VirtualSize=0x100, Characteristics=0x20000000)
        readonly = SimpleNamespace(VirtualAddress=0x2000, SizeOfRawData=0x100,
                                   Misc_VirtualSize=0x100, Characteristics=0x40000040)
        module = SimpleNamespace(OPTIONAL_HEADER=SimpleNamespace(ImageBase=base, SizeOfImage=len(image)),
                                 sections=[section, readonly])
        decoder = Cs(CS_ARCH_X86, CS_MODE_32)
        decoder.detail = True
        lifter = SimpleNamespace(md=decoder, reloc_vas={entry + 8, entry + 0x21, table, table + 4,
                                                      table + 12, table + 16, table + 32},
                                 translate=lambda instruction, labels: ())
        sizes = {entry: 5}
        report = extend_static_coverage(module, lifter,
                                        lambda address, length: bytes(image[address - base:address - base + length]),
                                        sizes, [entry + 0x60])

        self.assertEqual(sizes, {entry: 5, entry + 5: 7, entry + 0x10: 6, entry + 0x20: 6,
                                 entry + 0x30: 1, entry + 0x50: 1, entry + 0x60: 1, entry + 0x70: 1})
        self.assertEqual(report['entry_points'], 1)
        self.assertEqual(report['jump_tables'], 1)
        self.assertEqual(report['referenced_code_tables'], 2)
        self.assertEqual(report['rejected'], {'inside instruction': 1})
