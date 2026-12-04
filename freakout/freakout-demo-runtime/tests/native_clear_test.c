#include "game.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#define INVALID_CALL 0x8876086cu

uint64_t native_now_ns(void)
{
    return 0;
}

static uint32_t clear(Game *game, unsigned count, uint32_t rectangles, unsigned flags,
                      uint32_t color, uint32_t depth, uint32_t stencil)
{
    const Import call = {"IDirect3DDevice9", "Clear"};
    const uint32_t stack[] = {0x005c4c41, game->device, count, rectangles, flags, color, depth, stencil};
    memcpy(guest_pointer(STACK), stack, sizeof stack);
    game->cpu.esp = STACK;
    assert(d3d_dispatch(game, &call));
    assert(game->cpu.esp == STACK + sizeof stack && game->cpu.eip == stack[0]);
    return game->cpu.eax;
}

static bool in_regions(unsigned x, unsigned y)
{
    return (x >= 1 && x < 4 && y >= 1 && y < 4) || (x >= 5 && x < 7 && y >= 3 && y < 5);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    Game *game = calloc(1, sizeof *game);
    assert(game && game_init(game, argv[1], stdout));
    game->cpu.eip = API_BASE;
    assert(advance(game->low, game->runtime, &game->cpu) == API_BASE);
    game->device = 1;
    game->color_target = game->backbuffer = 2;
    game->depth_target = game->depth_buffer = 3;
    game->back = (Surface){.format = 22, .width = 8, .height = 6};
    game->depth = (Surface){.format = D3D_DEPTH24_STENCIL8, .width = 8, .height = 6};
    game->raster_divisor = 2;
    const uint32_t full[] = {0, 0, 8, 6, 0, 0x3f800000u};
    memcpy(game->viewport, full, sizeof full);
    assert(!clear(game, 0, 0, 7, 0xff102030, 0x3f800000u, 3));

    const uint32_t partial[] = {1, 1, 6, 4, 0, 0x3f800000u};
    memcpy(game->viewport, partial, sizeof partial);
    const D3DRect rectangles[] = {{-2, 0, 4, 4}, {5, 3, 10, 9}, {4, 3, 4, 5}};
    uint32_t address = allocate(game, sizeof rectangles);
    assert(address);
    memcpy(guest_pointer(address), rectangles, sizeof rectangles);
    assert(!clear(game, 3, address, 7, 0x005a4020u, 0x3f000000u, 0x1a5));
    for (unsigned y = 0; y < 6; ++y)
        for (unsigned x = 0; x < 8; ++x) {
            assert(game->depth_pixels[y * 8 + x] == (in_regions(x, y) ? 0.5f : 1.f));
            assert(game->depth.stencil_samples[y * 8 + x] == (in_regions(x, y) ? 0xa5 : 3));
        }
    for (unsigned y = 0; y < 3; ++y)
        for (unsigned x = 0; x < 4; ++x)
            assert(game->pixels[y * 4 + x] == (in_regions(x * 2, y * 2) ? 0xff20405au : 0xff302010u));

    assert(!clear(game, 0, 0, D3D_CLEAR_STENCIL, 0, 0, 7));
    assert(game->depth.stencil_samples[9] == 7 && game->depth.stencil_samples[0] == 3);
    assert(game->depth_pixels[9] == 0.5f && game->pixels[5] == 0xff20405au);
    assert(clear(game, 1, 0, D3D_CLEAR_COLOR, 0, 0, 0) == INVALID_CALL);
    assert(clear(game, 0, address, D3D_CLEAR_COLOR, 0, 0, 0) == INVALID_CALL);
    assert(clear(game, UINT32_MAX, address, D3D_CLEAR_COLOR, 0, 0, 0) == INVALID_CALL);
    assert(clear(game, 0, 0, D3D_CLEAR_DEPTH, 0, 0x7fc00000u, 0) == INVALID_CALL);
    game->depth.format = 77;
    assert(clear(game, 0, 0, D3D_CLEAR_STENCIL, 0, 0, 0) == INVALID_CALL);
    game->depth_target = 0;
    assert(clear(game, 0, 0, D3D_CLEAR_DEPTH, 0, 0, 0) == INVALID_CALL);
    assert(game->clears == 3 && !game->stop);

    game->surfaces[0].handle = 4;
    game->surfaces[0].image = (Surface){.format = 21, .width = 6, .height = 4};
    game->color_target = 4;
    game->depth_target = 3;
    game->depth.format = D3D_DEPTH24_STENCIL8;
    const uint32_t offscreen[] = {0, 0, 6, 4, 0, 0x3f800000u};
    memcpy(game->viewport, offscreen, sizeof offscreen);
    const D3DRect region = {2, 1, 6, 3};
    memcpy(guest_pointer(address), &region, sizeof region);
    assert(!clear(game, 1, address, D3D_CLEAR_COLOR | D3D_CLEAR_DEPTH, 0x44885533u, 0x3e800000u, 0));
    const Surface *surface = &game->surfaces[0].image;
    assert(surface->decoded[0] == 0 && surface->decoded[1 * 6 + 2] == 0x44335588u);
    assert(game->depth_pixels[1 * 8 + 2] == 0.25f && game->depth_pixels[0] == 1.f);
    assert(game->depth.stencil_samples[1 * 8 + 2] == 7);

    const D3DRect scissor = {3, 0, 5, 2};
    memcpy(guest_pointer(address), &scissor, sizeof scissor);
    const Import set_scissor = {"IDirect3DDevice9", "SetScissorRect"};
    const uint32_t stack[] = {PE_BASE, game->device, address};
    memcpy(guest_pointer(STACK), stack, sizeof stack);
    game->cpu.esp = STACK;
    assert(d3d_dispatch(game, &set_scissor) && game->cpu.eax == 0);
    game->raster[D3D_SCISSOR_TEST] = 1;
    assert(!clear(game, 0, 0, D3D_CLEAR_COLOR, 0xfff0f0f0u, 0, 0));
    assert(surface->decoded[3] == 0xfff0f0f0u && surface->decoded[2] == 0);
    assert(surface->decoded[1 * 6 + 2] == 0x44335588u);
    assert(surface->decoded[2 * 6 + 3] == 0x44335588u);

    game_close(game);
    free(game);
}
