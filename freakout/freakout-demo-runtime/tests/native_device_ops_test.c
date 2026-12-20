// Isolated device vtable and command state checks, no EXE or game loop.
#include "game.h"
#include "command_state.h"
#include <assert.h>
#include <stdlib.h>

uint8_t *fo_guest_low;
uint8_t *guest_pointer_high(uint32_t address) { (void)address; abort(); }
uint64_t native_now_ns(void) { return 0; }

static unsigned method(Game *g, const char *name)
{
    uint32_t table = rd32(g->device);
    for (unsigned i = 0; i < d3d_device.count; ++i) {
        unsigned slot = (rd32(table + i * 4) - API_BASE) / 16;
        assert(slot < g->import_count);
        if (!strcmp(g->imports[slot].name, name))
            return g->device_ops[slot];
    }
    abort();
}

static void invoke(Game *g, const char *name, unsigned a, unsigned b, unsigned c, unsigned pop)
{
    uint32_t args[] = {0x401000, g->device, a, b, c, 0};
    g->cpu.esp = STACK;
    memcpy(g->low + STACK, args, sizeof args);
    unsigned op = method(g, name);
    assert(op && device_direct(g, op));
    assert(g->cpu.eip == args[0] && g->cpu.esp == STACK + 4 + pop);
}

int main(void)
{
    unsigned valid = 0, pair[2] = {0, 0}, saved[2];
    assert(command_changed(&valid, FO_PROGRAMS, saved, pair, sizeof pair));
    assert(!command_changed(&valid, FO_PROGRAMS, saved, pair, sizeof pair));
    pair[1] = 9;
    assert(command_changed(&valid, FO_PROGRAMS, saved, pair, sizeof pair));
    valid = 0;
    assert(command_changed(&valid, FO_PROGRAMS, saved, pair, sizeof pair));

    Game *g = calloc(1, sizeof *g);
    assert(g);
    fo_guest_low = g->low = calloc(1, LOW_SIZE);
    assert(g->low);
    g->resources.top = RESOURCE_HEAP_START;
    g->resources.limit = LOW_SIZE;
    g->device = make_interface(g, &d3d_device);
    assert(g->device && !method(g,"Clear") && !method(g,"Reset"));
    assert(method(g,"DrawPrimitive") != method(g,"DrawIndexedPrimitive"));
    invoke(g,"SetSamplerState",1,8,0xbf000000,16);
    invoke(g,"SetSamplerState",1,8,0xbf000000,16);
    invoke(g,"SetSamplerState",1,9,2,16);
    assert(g->stats.bias_sets == 2 && g->stats.bias_changes == 1 && g->stats.level_changes == 1);
    assert(g->samplers[1][8] == 0xbf000000 && g->samplers[1][9] == 2);
    invoke(g,"SetRenderState",D3D_STENCIL_FUNC,0,0,12);
    assert(g->cpu.eax == 0x8876086cu);
    invoke(g,"SetRenderState",D3D_STENCIL_FUNC,4,0,12);
    assert(!g->cpu.eax && g->raster[D3D_STENCIL_FUNC] == 4);
    invoke(g,"SetTextureStageState",2,4,7,16);
    assert(g->stages[2][4] == 7);
    invoke(g,"SetTexture",1,0xdead,0,12);
    assert(g->cpu.eax == 0x8876086cu && !g->texture_slots[1]);
    wr32(0x8000 + 4 * 3, 0x7fc00000);
    invoke(g,"SetTransform",2,0x8000,0,12);
    assert(g->stats.bad_transform[1] == 1 && g->stats.first_bad_lane == 3);
    assert(g->stats.first_bad_pc == 0x401000 && g->transforms[2][3] == 0x7fc00000);
    g->cpu.esp = STACK;
    wr32(STACK+4, 0);
    assert(!device_direct(g,method(g,"SetRenderState")) && g->cpu.esp == STACK);
    free(g->low);
    free(g);
}
