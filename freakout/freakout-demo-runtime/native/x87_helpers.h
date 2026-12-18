// Embedded into the generated cpu.h. Windows _MCW_RC is bits 8..9.
#define FO_X87_RC 0x300u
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
