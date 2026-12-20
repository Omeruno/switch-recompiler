"""Isolate the 0x55EB10 arithmetic routine. No scene, assets, drivers or main loop."""

import hashlib
import random
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.x86_const import (
    UC_X86_REG_ECX,
    UC_X86_REG_EDX,
    UC_X86_REG_ESP,
    UC_X86_REG_EAX,
    UC_X86_REG_EIP,
    UC_X86_REG_FPCW,
    UC_X86_REG_FPSW,
    UC_X86_REG_FPTAG,
)
from unicorn.arm64_const import (
    UC_ARM64_REG_SP,
    UC_ARM64_REG_X0,
    UC_ARM64_REG_X1,
    UC_ARM64_REG_X2,
    UC_ARM64_REG_X3,
    UC_ARM64_REG_LR,
    UC_ARM64_REG_PC,
)

START = 0x55EB10
END = 0x55ED38
BASE = 0x2000000
STOP = 0x118000
STATE = 0x120000
STACK = 0x8800
RETURN = 0x9000
DATA = 0x4000
OBJ = DATA
FROM = DATA + 36
TO = DATA + 48
OUT = DATA + 60


def setup(src):
    assert (
        hashlib.sha256(src.read_bytes()).hexdigest()
        == "4d38d6f2892443e289162638bf8bcca1e588209a091d19cb9f5f113a2a6c209c"
    )
    pe = pefile.PE(str(src), fast_load=True)
    # Map only the arithmetic routine and the three constants it references.
    x = Uc(UC_ARCH_X86, UC_MODE_32)
    a = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    a.mem_map(0x100000, 0x50000)
    for u, b in [(x, 0), (a, BASE)]:
        u.mem_map(b, 0x700000)
        for k in (0x6A770C, 0x6A7718, 0x6B50B0):
            u.mem_write(b + k, pe.get_data(k - 0x400000, 4))
    x.mem_write(START, pe.get_data(START - 0x400000, END - START))
    return x, a


def compile_block(obj):
    with tempfile.TemporaryDirectory() as d:
        wd = Path(d)
        (wd / "entry.c").write_text("""
extern unsigned L_0055EB10(void *,void *,void *,unsigned);
unsigned fo_trace_active, g_image_delta;
void fo_trace_return(unsigned sp){__builtin_trap();}
__attribute__((section(".entry"))) unsigned run(void *cpu,void *low,void *crt,unsigned n){
    return L_0055EB10(cpu,low,crt,n);
}""")
        (wd / "layout.ld").write_text(
            "ENTRY(run) SECTIONS { . = 0x100000; .text : { *(.entry) *(.text*) } . = ALIGN(0x10000); .data : { *(.data*) } .bss : { *(.bss*) } }"
        )
        subprocess.run(
            [
                "aarch64-none-elf-gcc",
                "-nostdlib",
                "-O1",
                "-ffunction-sections",
                "-Wl,--gc-sections",
                "-Tlayout.ld",
                "entry.c",
                str(obj.resolve()),
                "-o",
                "body.elf",
            ],
            cwd=wd,
            check=True,
        )
        subprocess.run(
            ["aarch64-none-elf-objcopy", "-O", "binary", "body.elf", "body.bin"],
            cwd=wd,
            check=True,
        )
        return (wd / "body.bin").read_bytes()


def probe(x, a, values):
    b = struct.pack("<15fI", *values, 0x7FC12345)
    for u, base in [(x, 0), (a, BASE)]:
        u.mem_write(base + DATA, b)
        u.mem_write(base + STACK, struct.pack("<III", RETURN, TO, OUT))
    for k, v in [
        (UC_X86_REG_ECX, OBJ),
        (UC_X86_REG_EDX, FROM),
        (UC_X86_REG_ESP, STACK),
        (UC_X86_REG_FPCW, 0x27F),
        (UC_X86_REG_FPSW, 0),
        (UC_X86_REG_FPTAG, 0xFFFF),
    ]:
        x.reg_write(k, v)
    x.emu_start(START, RETURN, count=250)
    assert (
        x.reg_read(UC_X86_REG_EIP) == RETURN
        and x.reg_read(UC_X86_REG_ESP) == STACK + 12
    )
    ref = (x.reg_read(UC_X86_REG_EAX) & 255, bytes(x.mem_read(OUT, 4)))
    assert not (x.reg_read(UC_X86_REG_FPSW) & 0x3800)
    # CPU offsets from the Steam runtime, including ESP, EIP and x87 TOP.
    a.mem_write(
        STATE, struct.pack("<9I", 0, OBJ, FROM, 0, STACK, 0, 0, 0, START) + bytes(512)
    )
    a.mem_write(STATE + 264, struct.pack("<I", 0x9001F))
    for k, v in [
        (UC_ARM64_REG_X0, STATE),
        (UC_ARM64_REG_X1, BASE),
        (UC_ARM64_REG_X2, 0),
        (UC_ARM64_REG_X3, 64),
        (UC_ARM64_REG_LR, STOP),
        (UC_ARM64_REG_SP, 0x140000),
    ]:
        a.reg_write(k, v)
    a.emu_start(0x100000, STOP, count=5000)
    assert a.reg_read(UC_ARM64_REG_PC) == STOP
    regs = struct.unpack("<9I", a.mem_read(STATE, 36))
    assert (
        regs[4] == STACK + 12
        and regs[8] == RETURN
        and not any(a.mem_read(STATE + 128, 4))
    ), regs
    return ref, (regs[0] & 255, bytes(a.mem_read(BASE + OUT, 4)))


def vectors():
    # A vertex and two edge vectors, followed by segment endpoints.
    tri = (0, 0, 0, 1, 0, 0, 0, 1, 0)
    for p, q in [
        (1, 0),
        (0.25, 0.25),
        (0.5, 0.5),
        (0.5, 0.5000001),
        (-1e-8, 0.5),
        (0, 0),
    ]:
        for z, y in [
            (1, -1),
            (-1, 1),
            (1, 1),
            (0, -1),
            (1, 0),
            (1e-7, 0),
            (1.001e-7, 0),
        ]:
            yield tri + (p, q, z, p, q, y)
    rng = random.Random(3501)
    for _ in range(1024):
        yield tuple(rng.uniform(-20, 20) for _ in range(15))
    for _ in range(1024):
        p, q = rng.random(), rng.random()
        yield tri + (p, q, 1, p, q, -1)


if __name__ == "__main__":
    if len(sys.argv) != 3 or not __debug__:
        sys.exit(
            "Run without -O: python segment_triangle_test.py FreakOut.exe blocks-part-0055.o"
        )
    x, a = setup(Path(sys.argv[1]))
    a.mem_write(0x100000, compile_block(Path(sys.argv[2])))
    diff = hits = written = 0
    for i, v in enumerate(vectors()):
        before, after = probe(x, a, v)
        hits += before[0]
        written += before[1] != bytes.fromhex("4523c17f")
        if before != after:
            if diff < 3:
                print("difference", i, before, after)
            diff += 1
    print(i + 1, "cases", hits, "accepted", written, "stored", diff, "differences")
    assert hits == 561 and written == 573 and not diff
