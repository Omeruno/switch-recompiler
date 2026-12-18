"""Small synthetic ARM64 fragment. No game code or assets are executed."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import (UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_ARM64_REG_X1,
                                 UC_ARM64_REG_X2, UC_ARM64_REG_LR)

NATIVE = Path(__file__).resolve().parents[1] / 'native'
sys.path.insert(0, str(NATIVE))
from fast_blocks import transform

HEAD = '''#include "cpu.h"
#include <stdlib.h>
static inline void dispatch(CPU *c, uint32_t target) { c->eip = target; }
extern unsigned fo_block_budget;
#define FO_DIRECT(block, address) do { c->eip = address; if (fo_block_budget) { --fo_block_budget; [[gnu::musttail]] return block(c); } return; } while (0)
void L_00400010(CPU *c);
'''
FRAGMENT = '''void L_00400000(CPU *restrict c) {
    push32(c, c->esp);
    wr32(3, rd32(0x7c340008u) + c->ecx);
    c->eax += rd32(3);
    FO_DIRECT(L_00400010, 0x00400010u);
}
void L_00400010(CPU *restrict c) {
    c->ebx = pop32(c);
    wrf32(17, rdf32(0x7c340000u) + 1.25);
    if (--c->ecx) { dispatch(c, 0x00400000u); return; }
    dispatch(c, 0x00644DA0u);
}
'''
RUN = '''
uint8_t *fo_guest_low;
static uint8_t *runtime_mem;
unsigned fo_block_budget;
uint8_t *guest_pointer_high(uint32_t addr) {
    if (addr - 0x7c340000u >= 0xe0000u) __builtin_trap();
    return runtime_mem + (addr - 0x7c340000u);
}
__attribute__((section(".entry"))) unsigned run(CPU *c, uint8_t *low, uint8_t *crt, unsigned n) {
    fo_guest_low = low;
    runtime_mem = crt;
    c->esp = 256;
    c->ecx = 5;
    wr32(0x7c340008u, 42);
    wrf32(0x7c340000u, 2.5);
    c->eip = 0x00400000;
    while (n && c->eip != 0x00644da0) {
        STEP
    }
    return n;
}
'''
OLD = '''fo_block_budget = n - 1;
    if (c->eip == 0x400000) L_00400000(c); else L_00400010(c);
    n = fo_block_budget;'''
NEW = '''n = c->eip == 0x400000 ? L_00400000(c, low, crt, n-1) : L_00400010(c, low, crt, n-1);'''


def compile_fragment(root, optimized):
    src = HEAD + FRAGMENT
    if optimized:
        src, links = transform(src, {'00400000', '00400010'})
        assert links == 1
        src += '\n#undef wr32\n#undef wrf32\n'
    (root/'test.c').write_text(src + RUN.replace('STEP', NEW if optimized else OLD))
    (root/'layout.ld').write_text('SECTIONS { . = 0x100000; .text : { *(.entry) *(.text*) } .data : { *(.data*) } .bss : { *(.bss*) } }')
    subprocess.run(['aarch64-none-elf-gcc', '-O1', '-nostdlib', '-I', NATIVE/'generated-steam',
                    '-I', NATIVE, '-Tlayout.ld', 'test.c', '-o', 'test.elf'],
                   cwd=root, check=True)
    subprocess.run(['aarch64-none-elf-objcopy', '-O', 'binary', 'test.elf', 'bin'], cwd=root, check=True)
    return (root/'bin').read_bytes()


def execute(binary, budget):
    from unicorn.arm64_const import UC_ARM64_REG_X3
    u = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    u.mem_map(0x100000, 0x100000)
    u.mem_write(0x100000, binary)
    for reg, value in ((UC_ARM64_REG_SP, 0x1f0000), (UC_ARM64_REG_X0, 0x130000),
                       (UC_ARM64_REG_X1, 0x140000), (UC_ARM64_REG_X2, 0x150000),
                       (UC_ARM64_REG_X3, budget), (UC_ARM64_REG_LR, 0x1ffff0)):
        u.reg_write(reg, value)
    count = [0]
    def step(*args):
        count[0] += 1
    u.hook_add(UC_HOOK_CODE, step)
    u.emu_start(0x100000, 0x1ffff0, count=5000)
    assert count[0] < 5000
    return (u.reg_read(UC_ARM64_REG_X0), u.mem_read(0x130000, 512),
            u.mem_read(0x140000, 256), u.mem_read(0x150000, 256)), count[0]


class FastBlocks(unittest.TestCase):
    def test_eip_read(self):
        with self.assertRaises(ValueError):
            transform(HEAD + FRAGMENT.replace('c->eax +=', 'c->eax = c->eip +'), {'00400010'})

    @unittest.skipUnless(shutil.which('aarch64-none-elf-gcc') and (NATIVE/'generated-steam/cpu.h').exists(),
                         'requires devkitA64 and generated Steam header')
    def test_arm(self):
        with tempfile.TemporaryDirectory() as tmp:
            old, new = (compile_fragment(Path(tmp), opt) for opt in (False, True))
            for n in range(13):
                ref, before = execute(old, n)
                current, after = execute(new, n)
                self.assertEqual(ref, current, n)
            self.assertEqual(current[0], 2)
            self.assertEqual(int.from_bytes(current[1][:4], 'little'), 225)
            print('Synthetic five iterations, ARM64 instructions:', before, after)


if __name__ == '__main__':
    unittest.main()
