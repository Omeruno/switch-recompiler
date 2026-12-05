#include "game.h"
#include <string.h>

enum {
    DDS_HEADER_BYTES = 128, TGA_HEADER_BYTES = 18, D3DPOOL_MANAGED = 1, D3DRTYPE_TEXTURE = 3,
    D3DFMT_R8G8B8 = 20, D3DFMT_A8R8G8B8 = 21, D3DFMT_L8 = 50, D3DXIFF_TGA = 2, D3DXIFF_DDS = 4,
};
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

static bool tga_info(const uint8_t *data, size_t size, ImageInfo *info)
{
    if (size < TGA_HEADER_BYTES || data[1] || size - TGA_HEADER_BYTES < data[0])
        return false;
    unsigned type = data[2], bits = data[16], format = 0;
    if (type == 2 || type == 10)
        format = bits == 24 ? D3DFMT_R8G8B8 : bits == 32 ? D3DFMT_A8R8G8B8 : 0;
    else if ((type == 3 || type == 11) && bits == 8)
        format = D3DFMT_L8;
    unsigned width = data[12] | data[13] << 8, height = data[14] | data[15] << 8;
    if (!format || !width || !height || width > 4096 || height > 4096)
        return false;
    *info = (ImageInfo){width, height, 1, 1, format, D3DRTYPE_TEXTURE, D3DXIFF_TGA};
    return true;
}

static bool tga_pixels(const uint8_t *data, size_t size, const ImageInfo *info, uint8_t *out, unsigned pitch)
{
    unsigned bytes = data[16] / 8;
    bool rle = (data[2] & 8) != 0, top = (data[17] & 32) != 0, right = (data[17] & 16) != 0;
    const uint8_t *pixel = data + TGA_HEADER_BYTES + data[0], *end = data + size;
    unsigned left = info->width * info->height, written = 0;
    while (left) {
        unsigned count = left;
        bool run = false;
        if (rle) {
            if (pixel == end)
                return false;
            unsigned packet = *pixel++;
            count = (packet & 127) + 1;
            run = (packet & 128) != 0;
        }
        unsigned consumed = (run ? 1 : count) * bytes;
        if (count > left || consumed > (size_t)(end - pixel))
            return false;
        for (unsigned i = 0; out && i < count; ++i) {
            unsigned x = written % info->width, y = written / info->width;
            x = right ? info->width - x - 1 : x;
            y = top ? y : info->height - y - 1;
            memcpy(out + y * pitch + x * bytes, pixel + (run ? 0 : i * bytes), bytes);
            ++written;
        }
        left -= count;
        pixel += consumed;
    }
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
    if (!data || (!dds_info(data, size, &info) &&
                  (!tga_info(data, size, &info) || !tga_pixels(data, size, &info, NULL, 0))))
        return result(g, info_only ? INVALID_CALL : INVALID_DATA, pop);
    if (info_only) {
        memcpy(guest_pointer(output), &info, sizeof info);
        return result(g, 0, pop);
    }

    Texture *texture = d3d_texture_create(g, info.width, info.height, info.levels, 0, info.format, D3DPOOL_MANAGED);
    if (!texture)
        return result(g, OUT_OF_MEMORY, pop);
    const uint8_t *payload = info.container == D3DXIFF_DDS ? data + DDS_HEADER_BYTES : NULL;
    for (unsigned i = 0; i < info.levels; ++i) {
        Surface *level = &texture->mip[i];
        uint32_t bytes = surface_bytes(level);
        level->data = resource_allocate(g, bytes);
        if (!level->data) {
            d3d_texture_release(g, texture);
            return result(g, OUT_OF_MEMORY, pop);
        }
        uint8_t *pixels = guest_pointer(level->data);
        if (payload) {
            memcpy(pixels, payload, bytes);
            payload += bytes;
        } else {
            memset(pixels, 0, bytes);
            if (!tga_pixels(data, size, &info, pixels, surface_pitch(level))) {
                d3d_texture_release(g, texture);
                return result(g, INVALID_DATA, pop);
            }
        }
        level->gpu_generation = ++g->texture_generation;
    }
    g->uploads += info.levels;
    wr32(output, texture->handle);
    return result(g, 0, pop);
}
