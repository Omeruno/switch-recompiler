#include "game.h"
#include <string.h>
#include <strings.h>

enum { PROCESS_HEAP_HANDLE = 0xa00, HEAP_NO_SERIALIZE = 0x01, HEAP_ZERO_MEMORY = 0x08 };

static uint64_t performance_counter(const Game *g)
{
    if (g->realtime_guest_clock)
        return (native_now_ns() - g->guest_clock_start_ns) / 1000;
    return g->presents < 136 ? 1 : 1 + (uint64_t)(g->presents - 136) * 16667;
}

bool win32_dispatch(Game *g, const Import *call)
{
    const char *name = call->name;
    #define IS(s) (!strcmp(name, (s)))
    uint32_t a = arg(g, 0);
    if (IS("InterlockedExchange") || IS("InterlockedIncrement") || IS("InterlockedDecrement")) {
        uint32_t previous = rd32(a);
        uint32_t next = IS("InterlockedExchange") ? arg(g, 1) : previous + (IS("InterlockedIncrement") ? 1 : -1);
        wr32(a, next);
        return result(g, IS("InterlockedExchange") ? previous : next, IS("InterlockedExchange") ? 8 : 4);
    }
    if (IS("GetModuleHandleA") && !a)
        return result(g, PE_BASE, 4);
    if (IS("GetCurrentProcessId"))
        return result(g, 1, 0);
    if (IS("GetProcessHeap"))
        return result(g, PROCESS_HEAP_HANDLE, 0);
    if (IS("HeapAlloc")) {
        uint32_t flags = arg(g, 1), size = arg(g, 2);
        if (a != PROCESS_HEAP_HANDLE || (flags & ~(HEAP_NO_SERIALIZE | HEAP_ZERO_MEMORY)))
            return result(g, 0, 12);
        uint32_t memory = allocate(g, size);
        if (memory && size && (flags & HEAP_ZERO_MEMORY))
            memset(guest_pointer(memory), 0, size);
        return result(g, memory, 12);
    }
    if (IS("HeapFree")) {
        uint32_t memory = arg(g, 2);
        bool valid = a == PROCESS_HEAP_HANDLE && !(arg(g, 1) & ~HEAP_NO_SERIALIZE) &&
                     guest_release(g, memory);
        if (!valid)
            g->threads[g->current_thread].last_error = 87;
        return result(g, valid, 12);
    }
    if (IS("GetTickCount")) {
        uint32_t millis = !g->realtime_guest_clock && g->presents < 136 ? 1 : performance_counter(g) / 1000;
        return result(g, millis, 0);
    }
    if (IS("GetSystemTimeAsFileTime") || IS("QueryPerformanceCounter") || IS("QueryPerformanceFrequency")) {
        if (!a || !game_bytes(g, a, sizeof(uint64_t)))
            return result(g, 0, 4);
        wr64(a, IS("QueryPerformanceFrequency") ? 1000000 : IS("QueryPerformanceCounter") ? performance_counter(g) : 1);
        return result(g, 1, 4);
    }
    if (IS("GetSystemTime") || IS("GetLocalTime")) {
        static const uint16_t time[] = {2007, 1, 4, 11, 12, 0, 0, 0};
        memcpy(guest_pointer(a), time, sizeof time);
        return result(g, 0, 4);
    }
    if (IS("GetStartupInfoA")) {
        memset(guest_pointer(a), 0, 68);
        wr32(a, 68);
        return result(g, 0, 4);
    }
    if (IS("GetVersionExA")) {
        uint32_t size = rd32(a);
        if (size != 148 && size != 156)
            return result(g, 0, 4);
        memset(guest_pointer(a + 4), 0, size - 4);
        wr32(a + 4, 5);
        wr32(a + 8, 1);
        wr32(a + 12, 2600);
        wr32(a + 16, 2);
        return result(g, 1, 4);
    }
    if (IS("ShowCursor")) {
        g->cursor_count += a ? 1 : -1;
        return result(g, g->cursor_count, 4);
    }
    if (IS("LoadIconA") || IS("LoadCursorA") || IS("GetStockObject"))
        return result(g, IS("LoadIconA") ? 0x101 : 0x102, IS("GetStockObject") ? 4 : 8);
    if (IS("RegisterClassA")) {
        g->window_proc = rd32(a + 4);
        return result(g, 1, 4);
    }
    if (IS("AdjustWindowRect"))
        return result(g, 1, 12);
    if (IS("CreateWindowExA")) {
        if (!g->window_count)
            fprintf(g->log, "CreateWindowExA %s %ux%u\n", guest_pointer(arg(g, 2)), arg(g, 6), arg(g, 7));
        return result(g, 0x200 + g->window_count++, 48);
    }
    if (IS("ShowWindow") && a >= 0x200 && a - 0x200 < g->window_count)
        return result(g, 0, 8);
    if ((IS("UpdateWindow") || IS("SetCapture")) && a >= 0x200 && a - 0x200 < g->window_count)
        return result(g, IS("UpdateWindow"), 4);
    if (IS("PeekMessageA")) {
        FreakOutMessage message;
        bool present = freakout_peek_message(&g->messages, arg(g, 1), arg(g, 2), arg(g, 3),
                                            arg(g, 4) & 1, &message);
        if (present)
            memcpy(guest_pointer(a), &message, sizeof message);
        else
            ++g->idle_polls;
        return result(g, present, 20);
    }
    if (IS("TranslateMessage"))
        return result(g, 0, 4);
    if (IS("DispatchMessageA")) {
        uint32_t hwnd = rd32(a);
        if (!g->window_proc || hwnd < 0x200 || hwnd - 0x200 >= g->window_count)
            return result(g, 0, 4);
        if (g->window_depth == sizeof g->window_callbacks / sizeof *g->window_callbacks)
            return false;
        unsigned depth = g->window_depth++;
        uint32_t stack = g->cpu.esp;
        g->window_callbacks[depth].stack = stack;
        g->window_callbacks[depth].ret = rd32(stack);
        wr32(stack - 20, WINDOW_RETURN);
        memcpy(guest_pointer(stack - 16), guest_pointer(a), 16);
        g->cpu.esp = stack - 20;
        g->cpu.eip = g->window_proc;
        return true;
    }
    if (IS("DefWindowProcA"))
        return result(g, 0, 16);
    if (IS("GetKeyboardState")) {
        memcpy(guest_pointer(a), g->virtual_keys, sizeof g->virtual_keys);
        return result(g, 1, 4);
    }
    if (IS("GetAsyncKeyState") || IS("GetKeyState"))
        return result(g, a < 256 && g->virtual_keys[a] ? 0x8000 : 0, 4);
    return false;
    #undef IS
}
