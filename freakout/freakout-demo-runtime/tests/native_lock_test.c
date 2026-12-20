// Exercise Lock/Unlock through the real native D3D handler, with a guest stack.
#include <assert.h>
#include "../native/source/d3d.c"
uint8_t *fo_guest_low;
uint8_t *guest_pointer_high(uint32_t address) { (void)address; abort(); }

static uint32_t call(Game *g, const char *name, unsigned offset, unsigned bytes, unsigned out, unsigned flags)
{
    uint32_t stack[] = {0, 0x300, offset, bytes, out, flags};
    g->cpu.esp = 64;
    memcpy(g->low + 64, stack, sizeof stack);
    assert(buffer(g, name));
    return g->cpu.eax;
}
int main(void)
{
    Game *g = calloc(1, sizeof *g);
    assert(g);
    fo_guest_low = g->low = calloc(1, 4096);
    assert(g->low);
    Buffer *b = g->buffers;
    index_buffer(g, 0, (Buffer){.handle=0x300, .data=0x400, .refs=1, .kind=6, .bytes=128});
    assert(call(g,"Lock",4,0,512,LOCK_READONLY)==S_OK);
    assert(b->lock_size==124 && rd32(512)==0x404);
    assert(call(g,"Lock",0,1,512,0)==INVALID_CALL);
    assert(call(g,"Unlock",0,0,0,0)==S_OK && !b->revision);
    assert(call(g,"Lock",100,29,512,0)==INVALID_CALL);
    assert(call(g,"Lock",0,0,LOW_SIZE-1,0)==INVALID_CALL);
    assert(call(g,"Lock",0,0,512,LOCK_READONLY|LOCK_DISCARD)==INVALID_CALL);
    assert(call(g,"Lock",0,0,512,LOCK_DISCARD)==S_OK);
    assert(call(g,"Unlock",0,0,0,0)==S_OK && b->revision==1);
    b->kind=7;
    assert(call(g,"Lock",16,32,512,LOCK_NOOVERWRITE)==S_OK);
    assert(call(g,"Unlock",0,0,0,0)==S_OK && b->revision==2);
    assert(g->stats.written==160 && g->stats.vb==2 && g->stats.ib==1 &&
           g->stats.rejects==4 && g->stats.nooverwrite==1 && g->stats.discard==1);
    free(g->low);
    free(g);
}
