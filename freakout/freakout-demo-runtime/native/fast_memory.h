// Private to generated block translation units. The host still uses cpu.h.
// The two mappings are stable for one advance(). Keep all address arithmetic
// on the guest side 32-bit, including wraparound before the range checks.
static inline __attribute__((always_inline))
uint8_t *fo_map(uint8_t *low, uint8_t *crt, uint32_t a, unsigned bytes)
{
    if (__builtin_expect(a <= FO_GUEST_MEMORY - bytes, 1))
        return low + a;
    if (a - 0x7c340000u <= 0xe0000u - bytes)
        return crt + (a - 0x7c340000u);
    __builtin_trap();
}

#define FO_ACCESS(suffix, type) \
static inline __attribute__((always_inline)) \
type fo_load_##suffix(uint8_t *low, uint8_t *crt, uint32_t a) { \
    type v; \
    memcpy(&v, fo_map(low, crt, a, sizeof v), sizeof v); \
    return v; \
} \
static inline __attribute__((always_inline)) \
void fo_store_##suffix(uint8_t *low, uint8_t *crt, uint32_t a, type v) { \
    memcpy(fo_map(low, crt, a, sizeof v), &v, sizeof v); \
}
FO_ACCESS(8, uint8_t)
FO_ACCESS(16, uint16_t)
FO_ACCESS(32, uint32_t)
FO_ACCESS(64, uint64_t)
FO_ACCESS(f, float)
FO_ACCESS(d, double)
FO_ACCESS(x, XMM)
#undef FO_ACCESS

#define rd8(a) fo_load_8(fo_low, fo_crt, (a))
#define rd16(a) fo_load_16(fo_low, fo_crt, (a))
#define rd32(a) fo_load_32(fo_low, fo_crt, (a))
#define rd64(a) fo_load_64(fo_low, fo_crt, (a))
#define wr8(a,v) fo_store_8(fo_low, fo_crt, (a), (v))
#define wr16(a,v) fo_store_16(fo_low, fo_crt, (a), (v))
#define wr32(a,v) fo_store_32(fo_low, fo_crt, (a), (v))
#define wr64(a,v) fo_store_64(fo_low, fo_crt, (a), (v))
#define rdss(a) fo_load_f(fo_low, fo_crt, (a))
#define rdsd(a) fo_load_d(fo_low, fo_crt, (a))
#define rdxm(a) fo_load_x(fo_low, fo_crt, (a))
#define wrss(a,v) fo_store_f(fo_low, fo_crt, (a), (v))
#define wrsd(a,v) fo_store_d(fo_low, fo_crt, (a), (v))
#define wrxm(a,v) fo_store_x(fo_low, fo_crt, (a), (v))
#define rdf32(a) ((double)rdss(a))
#define rdf64(a) rdsd(a)
#define wrf32(a,v) wrss(a,v)
#define wrf64(a,v) wrsd(a,v)
#define rdi16(a) ((double)(int16_t)rd16(a))
#define rdi32(a) ((double)(int32_t)rd32(a))
#define rdi64(a) ((double)(int64_t)rd64(a))

// Evaluate the source (including ESP or an ESP-relative load) before pushing.
static inline __attribute__((always_inline))
void fo_push(CPU *cpu, uint8_t *fo_low, uint8_t *fo_crt, uint32_t v)
{
    cpu->esp -= 4;
    wr32(cpu->esp, v);
}
static inline __attribute__((always_inline))
uint32_t fo_pop(CPU *cpu, uint8_t *fo_low, uint8_t *fo_crt)
{
    uint32_t v = rd32(cpu->esp);
    cpu->esp += 4;
    return v;
}
#define push32(cpu,v) fo_push((cpu), fo_low, fo_crt, (v))
#define pop32(cpu) fo_pop((cpu), fo_low, fo_crt)

// Publish EIP only at a real dispatcher boundary. Avoid native recursion on
// compilers without guaranteed tail calls. Each linked edge consumes one slot.
#if defined(__has_attribute) && __has_attribute(musttail)
#define FO_DIRECT(block, address) do { \
    if (__builtin_expect(fo_left != 0, 1)) { \
        [[gnu::musttail]] return block(c, fo_low, fo_crt, fo_left - 1); \
    } \
    c->eip = (address); \
    return 0; \
} while (0)
#else
#define FO_DIRECT(block, address) do { c->eip = (address); return fo_left; } while (0)
#endif
