#ifndef FO_BUFFER_INDEX_H
#define FO_BUFFER_INDEX_H
#include "game.h"

// Each live slot belongs to exactly one bucket. Detached slots share the
// same link field as a free list. Zero is null, slot IDs start at one.
_Static_assert(MAX_BUFFERS <= UINT16_MAX, "buffer slot width");
_Static_assert(BUFFER_CACHE_SIZE == 4096, "hash selects twelve high bits");

static unsigned buffer_cache_slot(uint32_t handle)
{
    return (handle * 2654435761u) >> 20;
}

static Buffer *find_buffer(Game *g, uint32_t handle)
{
    if (!handle)
        return NULL;
    uint16_t slot = g->buffer_cache[buffer_cache_slot(handle)];
    while (slot) {
        Buffer *b = &g->buffers[slot - 1];
        if (b->handle == handle)
            return b;
        slot = b->next_slot;
    }
    return NULL;
}

// Looking up a vacancy is non-mutating so allocation failures need no rollback.
static unsigned buffer_vacancy(const Game *g)
{
    return g->free_buffer ? (unsigned)g->free_buffer - 1 : g->buffer_top;
}

static void index_buffer(Game *g, unsigned i, Buffer value)
{
    if (g->free_buffer)
        g->free_buffer = g->buffers[i].next_slot;
    else
        ++g->buffer_top;
    uint16_t *head = &g->buffer_cache[buffer_cache_slot(value.handle)];
    value.next_slot = *head;
    g->buffers[i] = value;
    *head = i + 1;
}

static void unindex_buffer(Game *g, Buffer *b)
{
    uint16_t slot = (uint16_t)(b - g->buffers + 1);
    uint16_t *link = &g->buffer_cache[buffer_cache_slot(b->handle)];
    while (*link && *link != slot)
        link = &g->buffers[*link - 1].next_slot;
    if (*link != slot)
        __builtin_trap(); // an unindexed live buffer violates the ownership invariant
    *link = b->next_slot;
    *b = (Buffer){.next_slot = g->free_buffer};
    g->free_buffer = slot;
}
#endif
