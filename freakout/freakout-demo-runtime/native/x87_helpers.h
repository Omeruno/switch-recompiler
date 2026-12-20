// Embedded into the generated cpu.h. Windows _MCW_RC is bits 8..9.
#define FO_X87_RC 0x300u
// Keep one per-thread representation shared with MSVCR71 _controlfp.
// x87 exception bits are IM, DM, ZM, OM, UM, PM. Windows uses a different
// order. Precision encodings 00/10/11 mean 24/53/64 bits on x87. Preserve
// the reserved encoding on round trips too. Only conversions and FRNDINT
// use RC here. Arithmetic precision and unmasked exceptions remain emulated
// as before (host double, no guest traps).
#define FO_X87_FIELDS 0x000f031fu
static inline void fo_fldcw(CPU *cpu, uint16_t cw)
{
    static const unsigned pc[4] = {2, 3, 1, 0};
    cpu->fo_control = (cpu->fo_control & ~FO_X87_FIELDS) |
        ((cw & 0x01u) << 4) | ((cw & 0x02u) << 18) | ((cw & 0x04u) << 1) |
        ((cw & 0x08u) >> 1) | ((cw & 0x10u) >> 3) | ((cw & 0x20u) >> 5) |
        ((cw & 0xc00u) >> 2) | (pc[(cw >> 8) & 3] << 16) | ((cw & 0x1000u) << 6);
}

static inline uint16_t fo_fnstcw(const CPU *cpu)
{
    static const unsigned pc[4] = {3, 2, 0, 1};
    unsigned f = cpu->fo_control;
    return (uint16_t)(0x40u | ((f & 0x10u) >> 4) | ((f & 0x80000u) >> 18) |
        ((f & 0x08u) >> 1) | ((f & 0x04u) << 1) | ((f & 0x02u) << 3) |
        ((f & 0x01u) << 5) | ((f & FO_X87_RC) << 2) | (pc[(f >> 16) & 3] << 8) |
        ((f & 0x40000u) >> 6));
}

static inline double fo_round(const CPU *cpu, double x)
{
    switch ((cpu->fo_control & FO_X87_RC) >> 8) {
        case 1: return floor(x);
        case 2: return ceil(x);
        case 3: return trunc(x);
        default: return nearbyint(x); // host remains in round-to-nearest-even
    }
}
#define FO_INT_STORE(bits, limit) \
static inline void fo_wri##bits(CPU *cpu, uint32_t a, double v) \
{ \
    double x = fo_round(cpu, v); \
    int##bits##_t n = (x >= -(limit) && x < (limit)) ? (int##bits##_t)x : INT##bits##_MIN; \
    memcpy(guest_pointer(a), &n, sizeof n); \
}
FO_INT_STORE(16, 0x1p15)
FO_INT_STORE(32, 0x1p31)
FO_INT_STORE(64, 0x1p63)
#undef FO_INT_STORE
