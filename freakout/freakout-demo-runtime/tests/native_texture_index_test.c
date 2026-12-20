// Isolated host fixture. Link only this unit with --gc-sections.
#include <assert.h>
#include "../native/source/d3d.c"

const Methods d3d_texture = {.dll = "texture"}, d3d_surface = {.dll = "surface"};
static uint32_t handle, args[5], output;
uint8_t *fo_guest_low;
void log_hash(FILE *f, const void *p, size_t n) { (void)f; (void)p; (void)n; abort(); }
uint8_t *guest_pointer_high(uint32_t address) { (void)address; abort(); }
uint32_t arg(Game *g, unsigned i) { (void)g; assert(i < 5); return args[i]; }
bool result(Game *g, uint32_t value, unsigned pop) { (void)g; (void)pop; return value == 0; }
uint32_t make_interface(Game *g, const Methods *m)
{
    (void)g;
    assert(m == &d3d_texture || m == &d3d_surface);
    return handle;
}
bool release(Game *g, uint32_t address) { (void)g; (void)address; return true; }
uint32_t resource_allocate(Game *g, uint32_t bytes) { (void)g; (void)bytes; abort(); }
uint8_t *game_bytes(Game *g, uint32_t a, size_t n) { (void)g; (void)a; (void)n; abort(); }

static uint32_t level_handle(unsigned i, unsigned level)
{
    return 0x200000 + (i * MAX_MIPS + level) * 16;
}

int main(void)
{
    Game *g = calloc(1, sizeof *g);
    assert(g);
    uint8_t bytes[16] = {0};
    fo_guest_low = bytes;
    assert(!find_texture(g, 0) && !find_mip(g, 0, NULL));
    assert(!d3d_texture_create(g, 1, 1, 1, 0, 21, 0));
    for (unsigned i = 0; i < MAX_TEXTURES; ++i) {
        handle = 0x10000 + i * 16;
        Texture *t = d3d_texture_create(g, 4096, 4096, MAX_MIPS, 0, 21, 0);
        assert(t == &g->textures[i]);
        args[0] = t->handle;
        args[2] = 4;
        for (unsigned m = 0; m < MAX_MIPS; ++m) {
            args[1] = m;
            handle = 0;
            assert(!texture(g, "GetSurfaceLevel"));
            handle = level_handle(i, m);
            assert(texture(g, "GetSurfaceLevel"));
            output = rd32(4);
            assert(output == handle);
            handle = 0;
            assert(texture(g, "GetSurfaceLevel") && rd32(4) == output);
            assert(release_surface(g, output, &t->mip[m], t));
            assert(release_surface(g, output, &t->mip[m], t));
        }
        assert(t->refs == 1);
    }
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = pass; i < MAX_TEXTURES; i += 2) {
            uint32_t id = 0x10000 + i * 16;
            Texture *t = find_texture(g, id);
            assert(t == &g->textures[i] && !find_mip(g, id, NULL));
            for (unsigned m = 0; m < MAX_MIPS; ++m) {
                Texture *owner = NULL;
                uint32_t h = level_handle(i, m);
                assert(!find_texture(g, h));
                assert(d3d_surface_lookup(g, h, &owner) == &t->mip[m] && owner == t);
            }
            assert(!d3d_texture_release(g, t) && !find_texture(g, id));
            for (unsigned m = 0; m < MAX_MIPS; ++m)
                assert(!d3d_surface_lookup(g, level_handle(i, m), NULL));
        }
    }
    for (unsigned i = 0; i < TEXTURE_BUCKETS; ++i)
        assert(!g->texture_heads[i]);
    handle = level_handle(32, 3);
    Texture *reused = d3d_texture_create(g, 1, 1, 1, 0, 21, 0);
    assert(reused && find_texture(g, handle) == reused && !find_mip(g, handle, NULL));
    assert(!d3d_texture_release(g, reused));
    free(g);
}
