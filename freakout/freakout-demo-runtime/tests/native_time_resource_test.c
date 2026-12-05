#include "game.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static uint64_t test_time_ns;

uint64_t native_now_ns(void)
{
    return test_time_ns;
}

static void check_heaps(Game *game)
{
    game->heap.top = HEAP_START;
    game->heap.limit = HEAP_START + 64;
    game->resources.top = RESOURCE_HEAP_START;
    game->resources.limit = RESOURCE_HEAP_START + 16;

    uint32_t first = allocate(game, 16);
    uint32_t resource = resource_allocate(game, 16);
    uint32_t borrowed = resource_allocate(game, 32);
    uint32_t last = allocate(game, 16);
    assert(first == HEAP_START && resource == RESOURCE_HEAP_START);
    assert(borrowed == first + 16 && last == borrowed + 32);
    assert(!guest_release(game, borrowed) && !reallocate(game, borrowed, 16));
    assert(!release(game, first));
    assert(!resource_allocate(game, 16));

    assert(release(game, borrowed));
    assert(allocate(game, 32) == borrowed);
    assert(guest_release(game, last));
    assert(guest_release(game, borrowed));
    assert(guest_release(game, first));
    assert(release(game, resource));
    assert(game->heap.top == HEAP_START && game->resources.top == RESOURCE_HEAP_START);
}

static void stack(Game *game, uint32_t first, uint32_t second)
{
    game->cpu.esp = 64;
    wr32(64, 0x401000);
    wr32(68, first);
    wr32(72, second);
}

static void check_clock(Game *game)
{
    const Import counter = {"KERNEL32.dll", "QueryPerformanceCounter"};
    const Import frequency = {"KERNEL32.dll", "QueryPerformanceFrequency"};
    const Import ticks = {"KERNEL32.dll", "GetTickCount"};
    stack(game, 128, 0);
    assert(win32_dispatch(game, &frequency) && game->cpu.eax == 1 && rd32(128) == 1000000);
    stack(game, 128, 0);
    assert(win32_dispatch(game, &counter) && rd32(128) == 1);
    game->presents = 137;
    stack(game, 128, 0);
    assert(win32_dispatch(game, &counter) && rd32(128) == 16668);

    game->realtime_guest_clock = true;
    game->guest_clock_start_ns = UINT64_C(5000000000);
    test_time_ns = game->guest_clock_start_ns + 377002001;
    stack(game, 128, 0);
    assert(win32_dispatch(game, &counter) && rd32(128) == 377002 && rd32(132) == 0);
    test_time_ns += 100000000;
    stack(game, 128, 0);
    assert(win32_dispatch(game, &counter) && rd32(128) == 477002);
    stack(game, 0, 0);
    assert(win32_dispatch(game, &ticks) && game->cpu.eax == 477);
}

static void check_transpose(Game *game)
{
    uint32_t matrix[16], expected[16];
    for (unsigned i = 0; i < 16; ++i)
        matrix[i] = 0x7f800000u + i;
    for (unsigned i = 0; i < 16; ++i)
        expected[i] = matrix[(i % 4) * 4 + i / 4];
    memcpy(game->low + 256, matrix, sizeof matrix);

    stack(game, 260, 256);
    assert(d3dx_math_dispatch(game, "D3DXMatrixTranspose"));
    assert(game->cpu.eax == 260 && game->cpu.eip == 0x401000 && game->cpu.esp == 76);
    assert(!memcmp(game->low + 260, expected, sizeof expected));
}

static void check_wide_case(Game *game)
{
    const Import uppercase = {"MSVCR71.dll", "towupper"};
    stack(game, 'z', 0);
    assert(crt_dispatch(game, &uppercase));
    assert(game->cpu.eax == 'Z' && game->cpu.esp == 68);
    stack(game, 0x00e9, 0);
    assert(crt_dispatch(game, &uppercase) && game->cpu.eax == 0x00e9);
    stack(game, 0xffff, 0);
    assert(crt_dispatch(game, &uppercase) && game->cpu.eax == 0xffff);
}

int main(void)
{
    Game *game = calloc(1, sizeof *game);
    assert(game);
    game->low = calloc(1, 512);
    game->log = tmpfile();
    assert(game->low && game->log);
    advance(game->low, NULL, &game->cpu);
    check_heaps(game);
    check_clock(game);
    check_transpose(game);
    check_wide_case(game);
    fclose(game->log);
    free(game->low);
    free(game);
    return 0;
}
