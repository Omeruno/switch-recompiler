#include "cpu.h"
#include <assert.h>
#include <math.h>

static void check_parity(CPU *cpu, uint32_t result)
{
    unsigned even = (__builtin_popcount(result & 255) & 1) == 0;
    assert(fo_parity_flag(cpu) == even);
    uint32_t flags = eflags_pack(cpu);
    assert(((flags >> 2) & 1) == even);
    eflags_unpack(cpu, flags);
    assert(fo_parity_flag(cpu) == even);
}

int main(void)
{
    CPU cpu = {0};
    assert(!fo_parity_flag(&cpu));
    for (unsigned value = 0; value < 256; ++value) {
        flags_logic8(&cpu, value);
        check_parity(&cpu, value);
        uint32_t wide = 0xe7d5d200u | value;
        flags_logic32(&cpu, wide);
        check_parity(&cpu, wide);
        uint32_t sum = flags_add32(&cpu, UINT32_MAX, wide);
        check_parity(&cpu, sum);
        uint32_t difference = flags_sub32(&cpu, 0, wide);
        check_parity(&cpu, difference);
    }

    flags_logic32(&cpu, 1);
    do_sahf(&cpu, 4);
    assert(fo_parity_flag(&cpu));
    fcompare_eflags(&cpu, 1.0, 1.0);
    assert(!fo_parity_flag(&cpu));
    fcompare_eflags(&cpu, NAN, 1.0);
    assert(fo_parity_flag(&cpu));
    return 0;
}
