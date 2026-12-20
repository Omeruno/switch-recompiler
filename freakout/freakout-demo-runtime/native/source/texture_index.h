#ifndef FO_TEXTURE_INDEX_H
#define FO_TEXTURE_INDEX_H
#include "game.h"

// Each texture owns one node for its handle and one per exposed mip.
// A node is a one-based slot in the flat link array. No allocation on bind.
enum { TEX_STRIDE = MAX_MIPS + 1 };
_Static_assert(MAX_TEXTURES * TEX_STRIDE <= UINT16_MAX, "texture index width");
_Static_assert(TEXTURE_BUCKETS == 2048, "hash selects eleven bits");

static inline uint16_t *texture_bucket(Game *g, uint32_t handle)
{
    return &g->texture_heads[(handle * 2654435761u) >> 21];
}

static inline void index_texture_part(Game *g, Texture *t, unsigned part, uint32_t handle)
{
    unsigned i = (unsigned)(t - g->textures) * TEX_STRIDE + part;
    uint16_t *head = texture_bucket(g, handle);
    g->texture_links[i] = *head;
    *head = i + 1;
}

static inline void unindex_texture_part(Game *g, Texture *t, unsigned part, uint32_t handle)
{
    unsigned i = (unsigned)(t - g->textures) * TEX_STRIDE + part;
    uint16_t *link = texture_bucket(g, handle);
    while (*link && *link != i + 1)
        link = &g->texture_links[*link - 1];
    if (*link) {
        *link = g->texture_links[i];
        g->texture_links[i] = 0;
    }
}

static inline Texture *find_texture(Game *g, uint32_t handle)
{
    if (!handle)
        return NULL;
    for (unsigned n = *texture_bucket(g, handle); n; n = g->texture_links[n - 1]) {
        unsigned i = n - 1;
        if (!(i % TEX_STRIDE) && g->textures[i / TEX_STRIDE].handle == handle)
            return &g->textures[i / TEX_STRIDE];
    }
    return NULL;
}

static inline Surface *find_mip(Game *g, uint32_t handle, Texture **owner)
{
    if (!handle)
        return NULL;
    for (unsigned n = *texture_bucket(g, handle); n; n = g->texture_links[n - 1]) {
        unsigned i = n - 1, part = i % TEX_STRIDE;
        Texture *t = &g->textures[i / TEX_STRIDE];
        if (part && t->surfaces[part - 1] == handle) {
            if (owner)
                *owner = t;
            return &t->mip[part - 1];
        }
    }
    return NULL;
}
#endif
