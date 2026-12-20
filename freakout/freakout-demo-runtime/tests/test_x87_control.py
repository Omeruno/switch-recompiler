"""Run with python tests/test_x87_control.py /path/to/pcrecomp. No game files."""
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from native.x87 import configure, translate_control

# Save old mode, load a mode from the stack, convert a double, restore, read back.
CODE = bytes.fromhex("d97c2410 d96c2412 dd442418 db5c2420 d96c2410 d97c2424")
PREAMBLE = """#include <stdint.h>
static uint8_t bytes[128];
static inline uint8_t *guest_pointer(uint32_t a) { return bytes + a; }
"""
DRIVER = """
#include <assert.h>
#include "cpu.h"
static void fragment(CPU *c) {
%s
}
int main(void) {
    CPU cpu = {.esp = 8, .fo_control = 0x9001fu};
    const int expect[2][4] = {{2, 1, 2, 1}, {-2, -2, -1, -1}};
    for (unsigned sign = 0; sign < 2; ++sign) {
        for (unsigned rc = 0; rc < 4; ++rc) {
            wr16(cpu.esp + 18, 0x027fu | (rc << 10));
            wrf64(cpu.esp + 24, sign ? -1.75 : 1.75);
            fragment(&cpu);
            assert((int32_t)rd32(cpu.esp + 32) == expect[sign][rc]);
            assert(rd16(cpu.esp + 16) == 0x027fu && rd16(cpu.esp + 36) == 0x027fu);
            assert(cpu.fo_control == 0x9001fu && !cpu.fpu_top);
        }
    }
}
"""


def check(upstream):
    sys.path.insert(0, str(upstream / "tools/lift"))
    from lift32_cpu import Lifter
    lifter = Lifter("test", 0x1000)
    lines = []
    insns = list(lifter.md.disasm(CODE, 0x400000))
    assert len(insns) == 6
    for ins in insns:
        if ins.mnemonic in ("fldcw", "fnstcw"):
            lines.extend(translate_control(lifter, ins))
        else:
            lines.extend(lifter.translate(ins, set()))
    header = (upstream / "runtime/recomp32_cpu/cpu.h").read_text()
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        (path / "cpu.h").write_text(PREAMBLE + header.replace("(uintptr_t)a", "guest_pointer(a)"))
        (path / "blocks.c").write_text(DRIVER % "\n".join(lines))
        configure(path)
        subprocess.run(["cc", "-O2", "blocks.c", "-lm", "-o", "fragment"], cwd=path, check=True)
        subprocess.run(["./fragment"], cwd=path, check=True)


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve())
