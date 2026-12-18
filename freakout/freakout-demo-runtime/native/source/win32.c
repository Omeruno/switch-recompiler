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

enum { WM_DESTROY = 2, WM_NCDESTROY = 0x82, INVALID_HWND = 1400, NO_QUOTA = 1816 };

static GuestWindow *window(Game *g, uint32_t hwnd)
{
    uint32_t index = hwnd - 0x200;
    return index < g->window_count && g->windows[index].proc ? &g->windows[index] : NULL;
}

bool window_post(Game *g, FreakOutMessage msg)
{
    GuestWindow *w = window(g, msg.hwnd);
    GuestThread *caller = &g->threads[g->current_thread];
    if (msg.hwnd && !w) {
        caller->last_error = INVALID_HWND;
        return false;
    }
    GuestThread *target = w ? &g->threads[w->owner] : caller;
    if (!freakout_post_message(&target->messages, msg)) {
        caller->last_error = NO_QUOTA;
        return false;
    }
    return true;
}

static void enter_proc(Game *g, const WindowCall *frame, uint32_t id, uint32_t wp, uint32_t lp)
{
    uint32_t args[] = {WINDOW_RETURN, frame->hwnd, id, wp, lp};
    g->cpu.esp = frame->stack - sizeof args;
    memcpy(guest_pointer(g->cpu.esp), args, sizeof args);
    g->cpu.eip = frame->proc;
}

static bool invoke(Game *g, FreakOutMessage msg, unsigned pop, bool destroy)
{
    GuestThread *t = &g->threads[g->current_thread];
    GuestWindow *w = window(g, msg.hwnd);
    if (!w || (destroy && w->destroying)) {
        if (msg.hwnd || destroy)
            t->last_error = INVALID_HWND;
        return result(g, 0, pop);
    }
    if (w->owner != g->current_thread || t->depth >= sizeof t->callbacks / sizeof *t->callbacks ||
        g->cpu.esp < 20 || !game_bytes(g, g->cpu.esp - 20, 24))
        return false;
    WindowCall *frame = &t->callbacks[t->depth++];
    *frame = (WindowCall){.stack=g->cpu.esp, .ret=rd32(g->cpu.esp), .pop=pop,
                          .hwnd=msg.hwnd, .proc=w->proc, .stage=destroy ? WM_DESTROY : 0};
    if (destroy)
        w->destroying = true;
    enter_proc(g, frame, msg.message, msg.wparam, msg.lparam);
    return true;
}

bool window_return(Game *g)
{
    GuestThread *t = &g->threads[g->current_thread];
    if (!t->depth)
        return false;
    WindowCall *frame = &t->callbacks[t->depth - 1];
    if (frame->stage == WM_DESTROY) {
        frame->stage = WM_NCDESTROY;
        enter_proc(g, frame, WM_NCDESTROY, 0, 0);
        return true;
    }
    if (frame->stage == WM_NCDESTROY) {
        g->windows[frame->hwnd - 0x200] = (GuestWindow){0};
        g->cpu.eax = 1;
    }
    --t->depth;
    g->cpu.esp = frame->stack + 4 + frame->pop;
    g->cpu.eip = frame->ret;
    return true;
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
        if (g->window_count >= sizeof g->windows / sizeof *g->windows || !g->window_proc) {
            g->threads[g->current_thread].last_error = 1407;
            return result(g, 0, 48);
        }
        g->windows[g->window_count] = (GuestWindow){.proc=g->window_proc, .owner=g->current_thread};
        return result(g, 0x200 + g->window_count++, 48);
    }
    if (IS("ShowWindow") && window(g, a))
        return result(g, 0, 8);
    if ((IS("UpdateWindow") || IS("SetCapture")) && window(g, a))
        return result(g, IS("UpdateWindow"), 4);
    if (IS("ExitProcess")) {
        g->process_exited = true;
        g->exit_code = a;
        fprintf(g->log, "ExitProcess #%u code=%u\n", g->presents, a);
        return true;
    }
    if (IS("PostMessageA") || IS("SendMessageA")) {
        FreakOutMessage msg = {.hwnd=a, .message=arg(g, 1), .wparam=arg(g, 2),
                               .lparam=arg(g, 3), .time=(uint32_t)(performance_counter(g)/1000)};
        if (IS("SendMessageA"))
            return invoke(g, msg, 16, false);
        bool posted = window_post(g, msg);
        if (!posted || msg.message == WM_DESTROY)
            fprintf(g->log, "PostMessageA #%u hwnd=%x msg=%x posted=%u\n",
                    g->presents, a, msg.message, (unsigned)posted);
        return result(g, posted, 16);
    }
    if (IS("DestroyWindow"))
        return invoke(g, (FreakOutMessage){.hwnd=a, .message=WM_DESTROY}, 4, true);
    GuestThread *t = &g->threads[g->current_thread];
    if (IS("PostQuitMessage")) {
        // WM_QUIT is a pending thread condition, even if the FIFO is full.
        t->quit_pending = true;
        t->quit_code = a;
        fprintf(g->log, "PostQuitMessage #%u thread=%u code=%u\n", g->presents, g->current_thread, a);
        fflush(g->log);
        return result(g, 0, 4);
    }
    if (IS("PeekMessageA")) {
        FreakOutMessage message;
        uint8_t *out = a ? game_bytes(g, a, sizeof message) : NULL;
        if (!out) {
            t->last_error = 87;
            return result(g, 0, 20);
        }
        bool remove = arg(g, 4) & 1;
        bool present = freakout_peek_message(&t->messages, arg(g, 1), arg(g, 2), arg(g, 3),
                                             remove, &message);
        if (!present && t->quit_pending) {
            message = (FreakOutMessage){.message=FREAKOUT_WM_QUIT, .wparam=t->quit_code,
                                       .time=(uint32_t)(performance_counter(g)/1000)};
            present = true;
            if (remove)
                t->quit_pending = false;
        }
        if (present)
            memcpy(out, &message, sizeof message);
        else
            ++g->idle_polls;
        return result(g, present, 20);
    }
    if (IS("TranslateMessage"))
        return result(g, 0, 4);
    if (IS("DispatchMessageA")) {
        FreakOutMessage msg;
        const void *source = a ? game_bytes(g, a, sizeof msg) : NULL;
        if (!source)
            return false;
        memcpy(&msg, source, sizeof msg);
        return invoke(g, msg, 4, false);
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
