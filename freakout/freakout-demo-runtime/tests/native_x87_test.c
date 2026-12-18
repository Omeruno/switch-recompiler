// Isolated helper comparison against hardware x87 on x86-64.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "cpu.h"
static uint8_t bytes[16];
uint8_t *fo_guest_low = bytes;
uint8_t *guest_pointer_high(uint32_t address) { (void)address; abort(); }

static void compare(CPU *c, double a, double b)
{
    int16_t s;
    int32_t i;
    int64_t q;
    unsigned short flags;
    double rounded;
    __asm__ volatile ("fldl %1; fistps %0" : "=m"(s) : "m"(a) : "st");
    __asm__ volatile ("fldl %1; fistpl %0" : "=m"(i) : "m"(a) : "st");
    __asm__ volatile ("fldl %1; fistpq %0" : "=m"(q) : "m"(a) : "st");
    __asm__ volatile ("fldl %1; frndint; fstpl %0" : "=m"(rounded) : "m"(a) : "st");
    __asm__ volatile ("fldl %2; fldl %1; fucompp; fnstsw %%ax"
                      : "=a"(flags) : "m"(a), "m"(b) : "st", "st(1)");
    fo_wri16(c, 0, a);
    fo_wri32(c, 4, a);
    fo_wri64(c, 8, a);
    assert(!memcmp(bytes, &s, 2) && !memcmp(bytes + 4, &i, 4) && !memcmp(bytes + 8, &q, 8));
    double actual = fo_round(c, a);
    assert((isnan(actual) && isnan(rounded)) || !memcmp(&actual, &rounded, 8));
    fcompare(c, a, b);
    assert((c->fpu_sw & 0x4700u) == (flags & 0x4700u));
}

int main(void)
{
    CPU cpu = {0};
    unsigned short old;
    __asm__ volatile ("fnstcw %0" : "=m"(old));
    const double edges[] = { NAN, INFINITY, -INFINITY, 0., -0., .5, -.5, 1.5, 2.5,
        -2.5, 32767.5, -32768.5, 0x1p31, -0x1p31, 0x1p63, -0x1p63, 0x1.fffffffffffffp62 };
    for (unsigned mode = 0; mode < 4; ++mode) {
        unsigned short control = (old & ~0xc00u) | (mode << 10) | 63;
        __asm__ volatile ("fldcw %0" :: "m"(control));
        cpu.fo_control = mode << 8;
        for (unsigned j = 0; j < sizeof edges / sizeof *edges; ++j)
            compare(&cpu, edges[j], (j & 1) ? 0 : edges[j]);
        uint64_t bits = 1;
        for (unsigned j = 0; j < 25000; ++j) {
            double x;
            bits = bits * UINT64_C(6364136223846793005) + 1;
            memcpy(&x, &bits, sizeof x);
            compare(&cpu, x, 0.);
        }
    }
    __asm__ volatile ("fnclex; fldcw %0" :: "m"(old));
    puts("x87: 100068 cases passed");
}
