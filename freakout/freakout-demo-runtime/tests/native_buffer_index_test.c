#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include "../native/source/buffer_index.h"
int main(void)
{
    Game *g = calloc(1,sizeof *g);
    assert(g);
    // Compare handle probes for a deterministic 2,578-buffer working set
    // and the old direct-mapped cache after a full warmup pass.
    unsigned slots[1024] = {0};
    unsigned long before = 0, after = 0;
    for (unsigned i=0; i<MAX_BUFFERS; ++i) {
        assert(buffer_vacancy(g)==i);
        index_buffer(g, i, (Buffer){.handle=0x1000000+16*i,.refs=1});
    }
    assert(buffer_vacancy(g)==MAX_BUFFERS);
    for (int i=MAX_BUFFERS-1; i>=2578; --i)
        unindex_buffer(g, &g->buffers[i]);
    for (unsigned pass=0; pass<2; ++pass) {
        for (unsigned i=0; i<2578; ++i) {
            uint32_t h = 0x1000000+16*i;
            unsigned key = ((h>>4)^(h>>14))&1023;
            if (pass) {
                before += 1 + (slots[key]==i ? 0 : i+1);
                unsigned n = g->buffer_cache[buffer_cache_slot(h)];
                while (n && n != i+1) {
                    ++after;
                    n = g->buffers[n-1].next_slot;
                }
                assert(n==i+1);
                ++after;
            }
            slots[key]=i;
            assert(find_buffer(g,h)==g->buffers+i);
        }
    }
    printf("synthetic probes %lu -> %lu\n",before,after);
    for (unsigned i=0;i<2578;i+=2)
        unindex_buffer(g,&g->buffers[i]);
    for (unsigned i=0;i<2578;++i)
        assert(find_buffer(g,0x1000000+16*i)==((i&1) ? &g->buffers[i] : NULL));
    for (unsigned i=0;i<2578;i+=2) {
        unsigned slot = buffer_vacancy(g);
        uint32_t h = 0x1000000+16*i;
        index_buffer(g,slot,(Buffer){.handle=h,.refs=1,.revision=22});
        assert(find_buffer(g,h)->revision==22);
    }
    assert(!find_buffer(g,0) && !find_buffer(g,0x900000));
    // Force a three-element chain and unlink its middle, head and tail.
    uint32_t ids[3] = {0};
    unsigned hits = 0;
    for (uint32_t h=0x2000000;hits<3;h+=16) {
        if (buffer_cache_slot(h) != buffer_cache_slot(0x2000000))
            continue;
        ids[hits++] = h;
        index_buffer(g,buffer_vacancy(g),(Buffer){.handle=h,.refs=1});
    }
    unindex_buffer(g,find_buffer(g,ids[1]));
    assert(!find_buffer(g,ids[1]) && find_buffer(g,ids[0]) && find_buffer(g,ids[2]));
    unindex_buffer(g,find_buffer(g,ids[2]));
    unindex_buffer(g,find_buffer(g,ids[0]));
    assert(!find_buffer(g,ids[2]) && !find_buffer(g,ids[0]));
    free(g);
}
