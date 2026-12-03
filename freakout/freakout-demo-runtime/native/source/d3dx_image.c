#include "game.h"
#include <string.h>

enum { DDS_HEADER_BYTES = 128, D3DPOOL_MANAGED = 1, D3DRTYPE_TEXTURE = 3, D3DXIFF_DDS = 4 };
#define INVALID_CALL 0x8876086cu
#define INVALID_DATA 0x88760b59u
#define OUT_OF_MEMORY 0x8007000eu

typedef struct {
    uint32_t width, height, depth, levels, format, resource, container;
} ImageInfo;

static uint32_t word(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool dds_info(const uint8_t *data, size_t size, ImageInfo *info)
{
    if (size < DDS_HEADER_BYTES || memcmp(data, "DDS ", 4) || word(data + 4) != 124 ||
        word(data + 76) != 32 || !(word(data + 80) & 4) || (word(data + 112) & 0x0020fe00))
        return false;
    uint32_t width = word(data + 16), height = word(data + 12), levels = word(data + 28);
    uint32_t format = word(data + 84);
    if (!width || !height || width > 4096 || height > 4096 ||
        (format != 0x31545844u && format != 0x33545844u && format != 0x35545844u))
        return false;
    uint32_t longest = width > height ? width : height;
    if (levels > (32u - __builtin_clz(longest)))
        return false;
    if (!levels)
        levels = 1;

    Surface level = {.width = width, .height = height, .format = format};
    size_t remaining = size - DDS_HEADER_BYTES;
    for (unsigned i = 0; i < levels; ++i) {
        size_t bytes = surface_bytes(&level);
        if (bytes > remaining)
            return false;
        remaining -= bytes;
        if (level.width > 1)
            level.width /= 2;
        if (level.height > 1)
            level.height /= 2;
    }
    *info = (ImageInfo){width, height, 1, levels, format, D3DRTYPE_TEXTURE, D3DXIFF_DDS};
    return true;
}

bool d3dx_image_dispatch(Game *g, const char *name)
{
    bool info_only = !strcmp(name, "D3DXGetImageInfoFromFileInMemory");
    if (!info_only && strcmp(name, "D3DXCreateTextureFromFileInMemory"))
        return false;
    unsigned pop = info_only ? 12 : 16;
    unsigned first = info_only ? 0 : 1;
    uint32_t source = arg(g, first), size = arg(g, first + 1), output = arg(g, first + 2);
    if (!output || !game_bytes(g, output, info_only ? sizeof(ImageInfo) : 4))
        return result(g, INVALID_CALL, pop);
    if (!info_only) {
        wr32(output, 0);
        if (!g->device || arg(g, 0) != g->device)
            return result(g, INVALID_CALL, pop);
    }
    ImageInfo info;
    const uint8_t *data = source && size ? game_bytes(g, source, size) : NULL;
    if (!data || !dds_info(data, size, &info))
        return result(g, info_only ? INVALID_CALL : INVALID_DATA, pop);
    if (info_only) {
        memcpy(guest_pointer(output), &info, sizeof info);
        return result(g, 0, pop);
    }

    Texture *texture = d3d_texture_create(g, info.width, info.height, info.levels, 0, info.format, D3DPOOL_MANAGED);
    if (!texture)
        return result(g, OUT_OF_MEMORY, pop);
    data += DDS_HEADER_BYTES;
    for (unsigned i = 0; i < info.levels; ++i) {
        Surface *level = &texture->mip[i];
        uint32_t bytes = surface_bytes(level);
        level->data = resource_allocate(g, bytes);
        if (!level->data) {
            d3d_texture_release(g, texture);
            return result(g, OUT_OF_MEMORY, pop);
        }
        memcpy(guest_pointer(level->data), data, bytes);
        level->gpu_generation = ++g->texture_generation;
        data += bytes;
    }
    g->uploads += info.levels;
    wr32(output, texture->handle);
    return result(g, 0, pop);
}
