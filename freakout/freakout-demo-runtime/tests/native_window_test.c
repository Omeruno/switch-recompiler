// Isolated Win32 message delivery and x86 callback stack, no game assets.
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../native/source/game.h"

uint8_t *fo_guest_low;
uint8_t *guest_pointer_high(uint32_t address) { (void)address; abort(); }
uint64_t native_now_ns(void) { return 1000000; }

static unsigned call(Game *g, const char *name, unsigned a, unsigned b,
                     unsigned c, unsigned d, unsigned e)
{
    uint32_t stack[] = {0x57b3e8, a,b,c,d,e};
    g->cpu.esp = 2048;
    memcpy(g->low+2048,stack,sizeof stack);
    assert(win32_dispatch(g, &(Import){"USER32.dll",name}));
    return g->cpu.eax;
}

int main(void)
{
    Game *g = calloc(1,sizeof *g);
    assert(g);
    fo_guest_low = g->low = calloc(1,4096);
    g->log = tmpfile();
    assert(g->low && g->log);
    g->windows[0] = (GuestWindow){.proc=0x57b400, .owner=0};
    g->window_count = 1;
    g->current_thread = 1;
    assert(call(g,"PostMessageA",0x200,2,3,4,0));
    assert(g->cpu.esp==2068 && g->cpu.eip==0x57b3e8);
    assert(!call(g,"PeekMessageA",128,0,0,0,1));
    g->current_thread = 0;
    assert(call(g,"PeekMessageA",128,0,0,0,0));
    assert(call(g,"PeekMessageA",128,0,0,0,1));
    assert(!call(g,"PeekMessageA",128,0,0,0,1));
    call(g,"DispatchMessageA",128,0,0,0,0);
    assert(g->cpu.eip==0x57b400 && rd32(2028)==WINDOW_RETURN);
    assert(rd32(2032)==0x200 && rd32(2036)==2 && rd32(2040)==3 && rd32(2044)==4);
    g->cpu.eax=99;
    assert(window_return(g) && g->cpu.esp==2056 && g->cpu.eax==99);
    assert(g->windows[0].proc);
    call(g,"DestroyWindow",0x200,0,0,0,0);
    assert(rd32(2036)==2 && window_return(g) && rd32(2036)==0x82);
    assert(window_return(g) && g->cpu.eax==1 && g->cpu.esp==2056);
    assert(!call(g,"PostMessageA",0x200,2,0,0,0) && g->threads[0].last_error==1400);
    for (unsigned i=0; i<FREAKOUT_MESSAGE_CAPACITY; ++i)
        assert(call(g,"PostMessageA",0,0x400,i,0,0));
    assert(!call(g,"PostMessageA",0,0x400,0,0,0) && g->threads[0].last_error==1816);
    call(g,"PostQuitMessage",7,0,0,0,0);
    assert(call(g,"PeekMessageA",128,0,1,1,0) && rd32(132)==18 && rd32(136)==7);
    assert(call(g,"PeekMessageA",128,0,1,1,1) && !g->threads[0].quit_pending);
    call(g,"ExitProcess",0,0,0,0,0);
    assert(g->process_exited && !g->exit_code);
    fclose(g->log);
    free(g->low);
    free(g);
}
