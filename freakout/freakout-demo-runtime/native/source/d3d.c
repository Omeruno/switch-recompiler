#include "combiner.h"
#include "game.h"
#include "buffer_index.h"
#include "texture_index.h"
#include "gpu.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define S_OK 0
#define NOT_AVAILABLE 0x8876086au
#define INVALID_CALL 0x8876086cu
#define MODULE 0x2d390001u
#define IS(s) (!strcmp(name, (s)))

enum { LOCK_READONLY = 0x10, LOCK_NOOVERWRITE = 0x1000, LOCK_DISCARD = 0x2000 };

static void caps(uint32_t address, uint32_t adapter, uint32_t type)
{
    uint32_t data[76] = {
        [0] = type, [1] = adapter, [5] = 1, [7] = 0x10000,
        [22] = 4096, [23] = 4096, [24] = 256, [27] = 16, [36] = 8, [37] = 8, [38] = 8,
        [45] = 0xffff, [46] = 0xffff, [47] = 16, [48] = 256, [49] = 0xfffe0200, [50] = 256,
        [51] = 0xffff0200, [58] = 1, [60] = 1,
    };
    memcpy(guest_pointer(address), data, sizeof data);
}

static void reset_viewport(Game *g, const Surface *surface)
{
    const uint32_t viewport[6] = {0, 0, surface->width, surface->height, 0, 0x3f800000u};
    memcpy(g->viewport, viewport, sizeof viewport);
    g->scissor = (D3DRect){0, 0, surface->width, surface->height};
}

static bool root(Game *g, const char *name)
{
    static const unsigned adapter_sizes[][2] = {{FO_ADAPTER_WIDTH, FO_ADAPTER_HEIGHT}, {1280, 720}};
    if (arg(g, 0) != g->d3d)
        return false;
    uint32_t adapter = arg(g, 1), param = arg(g, 2);
    if (IS("AddRef"))
        return result(g, ++g->d3d_refs, 4);
    if (IS("Release") && g->d3d_refs)
        return result(g, --g->d3d_refs, 4);
    if (IS("GetAdapterCount"))
        return result(g, 1, 4);
    if (IS("GetAdapterIdentifier")) {
        uint8_t *info = guest_pointer(arg(g, 3));
        memset(info, 0, 1100);
        memcpy(info, "freakout-switch", sizeof "freakout-switch");
        memcpy(info + 512, "Nintendo Switch", sizeof "Nintendo Switch");
        memcpy(info + 1024, "DISPLAY1", sizeof "DISPLAY1");
        return result(g, adapter ? INVALID_CALL : S_OK, 16);
    }
    if (IS("GetDeviceCaps")) {
        caps(arg(g, 3), adapter, param);
        return result(g, adapter || param != 1 ? NOT_AVAILABLE : S_OK, 16);
    }
    unsigned mode_count = FO_STEAM_EDITION && FO_ADAPTER_WIDTH != 1280 ? 2 : 1;
    if (IS("GetAdapterModeCount"))
        return result(g, !adapter && (param == 21 || param == 22) ? mode_count : 0, 12);
    if (IS("EnumAdapterModes") || IS("GetAdapterDisplayMode")) {
        bool display = IS("GetAdapterDisplayMode");
        unsigned index = display ? 0 : arg(g, 3);
        uint32_t output = display ? param : arg(g, 4);
        if (adapter || !output || !game_bytes(g, output, 4 * sizeof(uint32_t)) ||
            (!display && ((param != 21 && param != 22) || index >= mode_count)))
            return result(g, INVALID_CALL, display ? 12 : 20);
        uint32_t mode[] = {adapter_sizes[index][0], adapter_sizes[index][1], FO_ADAPTER_REFRESH,
                           display ? FO_ADAPTER_FORMAT : param};
        memcpy(guest_pointer(output), mode, sizeof mode);
        return result(g, S_OK, display ? 12 : 20);
    }
    if (IS("CheckDeviceType") || IS("CheckDeviceFormat") || IS("CheckDepthStencilMatch") ||
        IS("CheckDeviceFormatConversion")) {
        unsigned pop = IS("CheckDeviceFormat") ? 28 : IS("CheckDeviceFormatConversion") ? 20 : 24;
        return result(g, adapter || param != 1 ? NOT_AVAILABLE : S_OK, pop);
    }
    if (IS("CheckDeviceMultiSampleType")) {
        bool available = arg(g, 5) == 0;
        if (arg(g, 6))
            wr32(arg(g, 6), available);
        return result(g, available ? S_OK : NOT_AVAILABLE, 28);
    }
    if (IS("CreateDevice") && !adapter && !g->device) {
        uint32_t *p = (uint32_t *)guest_pointer(arg(g, 5));
        g->device = make_interface(g, &d3d_device);
        g->backbuffer = make_interface(g, &d3d_surface);
        g->depth_buffer = p[9] ? make_interface(g, &d3d_surface) : 0;
        if (!g->device || !g->backbuffer || (p[9] && !g->depth_buffer))
            return false;
        g->device_refs = 1;
        g->back = (Surface){.format = p[2], .usage = 1, .width = p[0], .height = p[1], .refs = 1};
        g->depth = (Surface){.format = p[10], .usage = 2, .width = p[0], .height = p[1], .refs = 1};
        g->back.trace_id = ++g->next_resource;
        if (g->depth_buffer)
            g->depth.trace_id = ++g->next_resource;
        g->color_target = g->backbuffer;
        g->depth_target = g->depth_buffer;
        g->raster[7] = p[9] != 0;
        g->raster[14] = 1;
        g->raster[19] = g->raster[D3D_SRC_BLEND_ALPHA] = 2;
        g->raster[20] = g->raster[D3D_DST_BLEND_ALPHA] = 1;
        g->raster[22] = 3;
        g->raster[23] = 4;
        g->raster[25] = 8;
        g->raster[D3D_STENCIL_FAIL] = g->raster[D3D_STENCIL_ZFAIL] = g->raster[D3D_STENCIL_PASS] = 1;
        g->raster[D3D_STENCIL_FUNC] = 8;
        g->raster[D3D_CCW_STENCIL_FAIL] = g->raster[D3D_CCW_STENCIL_ZFAIL] = g->raster[D3D_CCW_STENCIL_PASS] = 1;
        g->raster[D3D_CCW_STENCIL_FUNC] = 8;
        g->raster[D3D_STENCIL_MASK] = g->raster[D3D_STENCIL_WRITE_MASK] = UINT32_MAX;
        g->raster[D3D_BLEND_OP] = g->raster[D3D_BLEND_OP_ALPHA] = 1;
        g->raster[D3D_BLEND_FACTOR] = UINT32_MAX;
        g->raster[D3D_COLOR_WRITE_ENABLE] = 15;
        g->raster[D3D_RS_TEXTURE_FACTOR] = UINT32_MAX;
        g->raster[D3D_LIGHTING] = g->raster[D3D_COLOR_VERTEX] = 1;
        g->raster[D3D_DIFFUSE_MATERIAL_SOURCE] = 1;
        for (unsigned i = 0; i < sizeof g->stages / sizeof *g->stages; ++i) {
            uint32_t *stage = g->stages[i];
            stage[D3D_STAGE_COLOR_OP] = i ? D3D_OP_DISABLE : D3D_OP_MODULATE;
            stage[D3D_STAGE_ALPHA_OP] = i ? D3D_OP_DISABLE : D3D_OP_SELECT1;
            stage[D3D_STAGE_COLOR_ARG1] = stage[D3D_STAGE_ALPHA_ARG1] = D3D_ARG_TEXTURE;
            stage[D3D_STAGE_COLOR_ARG2] = stage[D3D_STAGE_ALPHA_ARG2] = D3D_ARG_CURRENT;
            stage[D3D_STAGE_TEXCOORD] = i;
            stage[D3D_STAGE_RESULT] = D3D_ARG_CURRENT;
        }
        reset_viewport(g, &g->back);
        ++g->back.refs;
        if (g->depth_buffer)
            ++g->depth.refs;
        wr32(arg(g, 6), g->device);
        fprintf(g->log, "CreateDevice %ux%u format=%u\n", p[0], p[1], p[2]);
        return result(g, S_OK, 28);
    }
    return false;
}

Surface *d3d_surface_lookup(Game *g, uint32_t handle, Texture **owner)
{
    if (!handle)
        return NULL;
    if (handle == g->backbuffer)
        return &g->back;
    if (handle == g->depth_buffer)
        return &g->depth;
    for (unsigned i = 0; i < MAX_SURFACES; ++i)
        if (g->surfaces[i].handle == handle)
            return &g->surfaces[i].image;
    return find_mip(g, handle, owner);
}

uint32_t d3d_texture_release(Game *g, Texture *t)
{
    uint32_t refs = --t->refs;
    if (!refs) {
        for (unsigned level = 0; level < t->levels; ++level) {
#ifdef __SWITCH__
            if (g->gpu && (t->mip[level].gpu_generation || (t->mip[level].usage & 1)))
                gpu_release_surface(g, &t->mip[level]);
#endif
            free(t->mip[level].decoded);
            free(t->mip[level].depth_samples);
            free(t->mip[level].stencil_samples);
            release(g, t->mip[level].data);
            if (t->surfaces[level]) {
                unindex_texture_part(g, t, level + 1, t->surfaces[level]);
                release(g, t->surfaces[level]);
            }
        }
        resource_retired(g, t->trace_id, t->handle, 1);
        unindex_texture_part(g, t, 0, t->handle);
        release(g, t->handle);
        *t = (Texture){0};
    }
    return refs;
}

static uint32_t release_surface(Game *g, uint32_t handle, Surface *surface, Texture *owner)
{
    uint32_t refs = --surface->refs;
    if (owner) {
        d3d_texture_release(g, owner);
    } else if (!refs && surface != &g->back && surface != &g->depth) {
        for (unsigned i = 0; i < MAX_SURFACES; ++i) {
            if (g->surfaces[i].handle == handle) {
#ifdef __SWITCH__
                if (g->gpu)
                    gpu_release_surface(g, surface);
#endif
                free(surface->decoded);
                free(surface->depth_samples);
                free(surface->stencil_samples);
                release(g, surface->data);
                resource_retired(g, surface->trace_id, handle, 2);
                release(g, handle);
                g->surfaces[i].handle = 0;
                *surface = (Surface){0};
                break;
            }
        }
    }
    return refs;
}

unsigned d3d_stencil_mask(const Surface *surface)
{
    switch (surface->format) {
    case 73: return 1;    // D15S1
    case 79: return 15;   // D24X4S4
    case D3D_DEPTH24_STENCIL8:
    case 83: return 255;  // D24FS8
    default: return 0;
    }
}

static bool create_surface(Game *g, bool depth)
{
    unsigned width = arg(g, 1), height = arg(g, 2), format = arg(g, 3);
    uint32_t output = arg(g, 7);
    bool format_valid = depth ? format >= 70 && format <= 83 : format == 21 || format == 22;
    if (!width || !height || width > 4096 || height > 4096 || !format_valid ||
        arg(g, 4) || arg(g, 5) || !output || !game_bytes(g, output, 4))
        return result(g, INVALID_CALL, 36);
    for (unsigned i = 0; i < MAX_SURFACES; ++i) {
        if (g->surfaces[i].handle)
            continue;
        uint32_t handle = make_interface(g, &d3d_surface);
        if (!handle)
            break;
        g->surfaces[i].handle = handle;
        g->surfaces[i].image = (Surface){.trace_id = ++g->next_resource, .format = format, .usage = depth ? 2 : 1,
                                         .width = width, .height = height, .refs = 1};
        wr32(output, handle);
        return result(g, S_OK, 36);
    }
    return result(g, 0x8007000eu, 36);
}

static bool set_target(Game *g, uint32_t handle, bool depth)
{
    uint32_t *binding = depth ? &g->depth_target : &g->color_target;
    Texture *new_owner = NULL, *old_owner = NULL;
    Surface *next = d3d_surface_lookup(g, handle, &new_owner);
    Surface *previous = d3d_surface_lookup(g, *binding, &old_owner);
    unsigned pop = depth ? 8 : 12;
    if ((!handle && !depth) || (handle && (!next || !(next->usage & (depth ? 2 : 1)))))
        return result(g, INVALID_CALL, pop);
    if (next)
        ++next->refs;
    if (new_owner)
        ++new_owner->refs;
    if (previous)
        release_surface(g, *binding, previous, old_owner);
    g->state_changes += *binding != handle;
    *binding = handle;
    if (!depth)
        reset_viewport(g, next);
    return result(g, S_OK, pop);
}

static bool get_target(Game *g, uint32_t handle, uint32_t output, unsigned pop)
{
    Texture *owner = NULL;
    Surface *target = d3d_surface_lookup(g, handle, &owner);
    if (!output || !game_bytes(g, output, 4))
        return result(g, INVALID_CALL, pop);
    wr32(output, handle);
    if (!target)
        return result(g, 0x88760866u, pop);
    ++target->refs;
    if (owner)
        ++owner->refs;
    return result(g, S_OK, pop);
}

static uint32_t block_bytes(uint32_t format)
{
    if (format == 0x31545844u)
        return 8;
    return (format & 0x00ffffffu) == 0x00545844u && (format >> 24) >= '2' && (format >> 24) <= '5' ? 16 : 0;
}

static uint32_t pixel_bytes(uint32_t format)
{
    static const uint8_t sizes[] = {3, 4, 4, 2, 2, 2, 2, 0, 1};
    if (format == 50)
        return 1;
    return format >= 20 && format <= 28 ? sizes[format - 20] : 0;
}

uint32_t surface_pitch(const Surface *s)
{
    uint32_t block = block_bytes(s->format);
    if (block)
        return ((s->width + 3) / 4) * block;
    return (s->width * pixel_bytes(s->format) + 3) & ~3u;
}

uint32_t surface_bytes(const Surface *s)
{
    uint32_t rows = block_bytes(s->format) ? (s->height + 3) / 4 : s->height;
    return rows * surface_pitch(s);
}

static bool lock(Game *g, Surface *s, uint32_t output, uint32_t rectangle, uint32_t flags, unsigned pop)
{
    uint32_t size = surface_bytes(s), pitch = surface_pitch(s), offset = 0;
    if (!size || s->locked || !output || !game_bytes(g, output, 8) ||
        ((flags & LOCK_DISCARD) && (rectangle || (flags & LOCK_READONLY)))) {
        fprintf(g->log, "DX9 lock rejected: %ux%u format=%08x rectangle=%08x locked=%d\n",
                s->width, s->height, s->format, rectangle, s->locked);
        return result(g, INVALID_CALL, pop);
    }
    if (rectangle) {
        const uint8_t *source = game_bytes(g, rectangle, sizeof(D3DRect));
        if (!source)
            return result(g, INVALID_CALL, pop);
        D3DRect rect;
        memcpy(&rect, source, sizeof rect);
        if (rect.left < 0 || rect.top < 0 || rect.right <= rect.left || rect.bottom <= rect.top ||
            rect.right > (int32_t)s->width || rect.bottom > (int32_t)s->height)
            return result(g, INVALID_CALL, pop);
        uint32_t block = block_bytes(s->format);
        if (block) {
            if ((rect.left | rect.top) & 3 ||
                ((rect.right & 3) && rect.right != (int32_t)s->width) ||
                ((rect.bottom & 3) && rect.bottom != (int32_t)s->height))
                return result(g, INVALID_CALL, pop);
            offset = (rect.top / 4) * pitch + (rect.left / 4) * block;
        } else {
            offset = rect.top * pitch + rect.left * pixel_bytes(s->format);
        }
    }
    if (!s->data)
        s->data = resource_allocate(g, size);
    if (!s->data) {
        fprintf(g->log, "DX9 texture allocation failed: %u bytes, resource heap %u/%u bytes\n",
                size, g->resources.top - RESOURCE_HEAP_START, g->resources.limit - RESOURCE_HEAP_START);
        return result(g, INVALID_CALL, pop);
    }
    s->locked = true;
    s->read_only = (flags & LOCK_READONLY) != 0;
    wr32(output, pitch);
    wr32(output + 4, s->data + offset);
    return result(g, S_OK, pop);
}

static bool unlock(Game *g, Surface *s, unsigned level, unsigned pop)
{
    if (!s->locked)
        return result(g, INVALID_CALL, pop);
    s->locked = false;
    if (s->read_only) {
        s->read_only = false;
        return result(g, S_OK, pop);
    }
    free(s->decoded);
    s->decoded = NULL;
    s->gpu_generation = ++g->texture_generation;
    if (block_bytes(s->format)) {
        ++g->uploads;
#ifdef __SWITCH__
        if (g->presents >= 8)
            return result(g, S_OK, pop);
#endif
        unsigned size = surface_bytes(s);
        fprintf(g->log, "DXT%c mip=%u size=%u sha256=", (int)(s->format >> 24), level, size);
        log_hash(g->log, guest_pointer(s->data), size);
        fputc('\n', g->log);
    }
    return result(g, S_OK, pop);
}

static void describe(const Surface *s, uint32_t output)
{
    const uint32_t description[] = {s->format, 1, s->usage, s->pool, 0, 0, s->width, s->height};
    memcpy(guest_pointer(output), description, sizeof description);
}

static bool surface(Game *g, const char *name)
{
    Texture *parent = NULL;
    Surface *s = d3d_surface_lookup(g, arg(g, 0), &parent);
    if (!s)
        return false;
    if (IS("AddRef")) {
        if (parent)
            ++parent->refs;
        return result(g, ++s->refs, 4);
    }
    if (IS("Release") && s->refs) {
        return result(g, release_surface(g, arg(g, 0), s, parent), 4);
    }
    if (IS("GetDesc")) {
        describe(s, arg(g, 1));
        return result(g, S_OK, 8);
    }
    if (IS("LockRect"))
        return lock(g, s, arg(g, 1), arg(g, 2), arg(g, 3), 16);
    if (IS("UnlockRect"))
        return unlock(g, s, parent ? (unsigned)(s - parent->mip) : 0, 4);
    return false;
}

static bool texture(Game *g, const char *name)
{
    Texture *t = find_texture(g, arg(g, 0));
    if (!t)
        return false;
    if (IS("AddRef"))
        return result(g, ++t->refs, 4);
    if (IS("Release") && t->refs)
        return result(g, d3d_texture_release(g, t), 4);
    if (IS("GetType"))
        return result(g, 3, 4);
    if (IS("GetLevelCount"))
        return result(g, t->levels, 4);
    unsigned level = arg(g, 1);
    if (level >= t->levels)
        return false;
    Surface *s = &t->mip[level];
    if (IS("GetSurfaceLevel")) {
        uint32_t *handle = &t->surfaces[level];
        if (!*handle) {
            *handle = make_interface(g, &d3d_surface);
            if (!*handle)
                return false;
            index_texture_part(g, t, level + 1, *handle);
        }
        wr32(arg(g, 2), *handle);
        s->refs++;
        t->refs++;
        return result(g, S_OK, 12);
    }
    if (IS("GetLevelDesc")) {
        describe(s, arg(g, 2));
        return result(g, S_OK, 12);
    }
    if (IS("LockRect"))
        return lock(g, s, arg(g, 2), arg(g, 3), arg(g, 4), 20);
    if (IS("UnlockRect"))
        return unlock(g, s, level, 8);
    return false;
}

Texture *d3d_texture_create(Game *g, uint32_t width, uint32_t height, uint32_t levels,
                            uint32_t usage, uint32_t format, uint32_t pool)
{
    for (unsigned i = 0; i < MAX_TEXTURES; ++i) {
        Texture *t = &g->textures[i];
        if (t->handle)
            continue;
        t->handle = make_interface(g, &d3d_texture);
        if (!t->handle)
            return NULL;
        t->refs = 1;
        t->levels = levels;
        t->trace_id = ++g->next_resource;
        for (unsigned m = 0; m < levels; ++m) {
            t->mip[m] = (Surface){.trace_id = ++g->next_resource, .format = format, .usage = usage, .pool = pool,
                                  .width = width, .height = height, .refs = 1};
            if (width > 1)
                width >>= 1;
            if (height > 1)
                height >>= 1;
        }
        t->mip[0].mip_count = levels;
        index_texture_part(g, t, 0, t->handle);
        return t;
    }
    return NULL;
}

static bool create_texture(Game *g, uint32_t width, uint32_t height)
{
    uint32_t levels = arg(g, 3), output = arg(g, 7);
    if (!width || !height || width > 4096 || height > 4096 || !output || !game_bytes(g, output, 4))
        return result(g, INVALID_CALL, 36);
    uint32_t longest = width > height ? width : height;
    unsigned maximum = 32 - __builtin_clz(longest);
    if (!levels)
        levels = maximum;
    if (levels > maximum)
        return result(g, INVALID_CALL, 36);
    Texture *texture = d3d_texture_create(g, width, height, levels, arg(g, 4), arg(g, 5), arg(g, 6));
    wr32(output, texture ? texture->handle : 0);
    return result(g, texture ? S_OK : 0x8007000eu, 36);
}

static uint32_t drop_buffer(Game *g, Buffer *buffer)
{
    uint32_t refs = --buffer->refs;
    if (!refs) {
        release(g, buffer->data);
        resource_retired(g, buffer->trace_id, buffer->handle, buffer->kind);
        release(g, buffer->handle);
        unindex_buffer(g, buffer);
    }
    return refs;
}

static bool bind_buffer(Game *g, uint32_t *binding, uint32_t handle, uint32_t kind)
{
    if (*binding == handle)
        return true;
    Buffer *next = find_buffer(g, handle);
    if (handle && (!next || next->kind != kind))
        return false;
    Buffer *previous = find_buffer(g, *binding);
    if (next)
        ++next->refs;
    if (previous)
        drop_buffer(g, previous);
    ++g->state_changes;
    *binding = handle;
    return true;
}

static bool create_buffer(Game *g, bool vertex)
{
    uint32_t bytes = arg(g, 1), output = arg(g, 5);
    if (!bytes || !output)
        return result(g, INVALID_CALL, 28);
    unsigned i = buffer_vacancy(g);
    if (i < MAX_BUFFERS) {
        uint32_t data = resource_allocate(g, bytes);
        if (!data)
            return result(g, 0x8007000eu, 28);
        uint32_t handle = make_interface(g, vertex ? &d3d_vertex_buffer : &d3d_index_buffer);
        if (!handle) {
            release(g, data);
            return result(g, 0x8007000eu, 28);
        }
        Buffer value = {.trace_id = ++g->next_resource, .handle = handle, .refs = 1, .bytes = bytes, .data = data,
                      .usage = arg(g, 2), .format = arg(g, 3), .pool = arg(g, 4), .kind = vertex ? 6 : 7,
                      .revision = ++g->buffer_revision};
        index_buffer(g, i, value);
        wr32(output, handle);
        return result(g, S_OK, 28);
    }
    return result(g, 0x8007000eu, 28);
}

static bool buffer(Game *g, const char *name)
{
    Buffer *b = find_buffer(g, arg(g, 0));
    if (!b)
        return false;
    if (IS("AddRef"))
        return result(g, ++b->refs, 4);
    if (IS("Release") && b->refs)
        return result(g, drop_buffer(g, b), 4);
    if (IS("GetType"))
        return result(g, b->kind, 4);
    if (IS("GetDesc")) {
        uint32_t desc[] = {b->kind == 6 ? 100 : b->format, b->kind, b->usage, b->pool, b->bytes, b->format};
        memcpy(guest_pointer(arg(g, 1)), desc, (b->kind == 6 ? 6 : 5) * sizeof(uint32_t));
        return result(g, S_OK, 8);
    }
    if (IS("Lock")) {
        uint32_t offset = arg(g, 1), size = arg(g, 2), output = arg(g, 3);
        uint32_t flags = arg(g, 4);
        if (b->locked || !output || !game_bytes(g, output, 4) || offset > b->bytes ||
            size > b->bytes - offset ||
            ((flags & LOCK_DISCARD) && (flags & (LOCK_READONLY | LOCK_NOOVERWRITE)))) {
            ++g->stats.rejects;
            return result(g, INVALID_CALL, 20);
        }
        b->locked = true;
        b->lock_flags = flags;
        g->stats.vb += b->kind == 6;
        g->stats.ib += b->kind != 6;
        g->stats.readonly += !!(flags & LOCK_READONLY);
        g->stats.nooverwrite += !!(flags & LOCK_NOOVERWRITE);
        g->stats.discard += !!(flags & LOCK_DISCARD);
        b->lock_start = offset;
        b->lock_size = size ? size : b->bytes - offset;
        if (!(flags & LOCK_READONLY))
            g->stats.written += b->lock_size;
        wr32(output, b->data + offset);
        return result(g, S_OK, 20);
    }
    if (IS("Unlock")) {
        if (!b->locked)
            return result(g, INVALID_CALL, 4);
        b->locked = false;
        if (!(b->lock_flags & LOCK_READONLY))
            b->revision = ++g->buffer_revision;
        b->lock_flags = 0;
        return result(g, S_OK, 4);
    }
    return false;
}

// Only methods resolved on IDirect3DDevice9 take this path.
enum {
    OP_NONE,
    OP_SetRenderState,
    OP_SetTextureStageState,
    OP_SetSamplerState,
    OP_SetTexture,
    OP_SetTransform,
    OP_SetFVF,
    OP_SetStreamSource,
    OP_SetIndices,
    OP_DrawIndexedPrimitive,
    OP_DrawPrimitive,
    OP_TestCooperativeLevel,
};

uint8_t device_operation(const char *name)
{
    if (IS("SetRenderState")) return OP_SetRenderState;
    if (IS("SetTextureStageState")) return OP_SetTextureStageState;
    if (IS("SetSamplerState")) return OP_SetSamplerState;
    if (IS("SetTexture")) return OP_SetTexture;
    if (IS("SetTransform")) return OP_SetTransform;
    if (IS("SetFVF")) return OP_SetFVF;
    if (IS("SetStreamSource")) return OP_SetStreamSource;
    if (IS("SetIndices")) return OP_SetIndices;
    if (IS("DrawIndexedPrimitive")) return OP_DrawIndexedPrimitive;
    if (IS("DrawPrimitive")) return OP_DrawPrimitive;
    if (IS("TestCooperativeLevel")) return OP_TestCooperativeLevel;
    return OP_NONE;
}

bool device_direct(Game *g, uint8_t op)
{
    if (!g->device || arg(g, 0) != g->device)
        return false;
    if (op == OP_TestCooperativeLevel)
        return result(g, S_OK, 4);
    uint32_t a = arg(g, 1), b = arg(g, 2);
    if ((op == OP_SetRenderState) && a < 256) {
        if (((a >= D3D_STENCIL_FAIL && a <= D3D_STENCIL_FUNC) ||
             (a >= D3D_CCW_STENCIL_FAIL && a <= D3D_CCW_STENCIL_FUNC)) && (b < 1 || b > 8))
            return result(g, INVALID_CALL, 12);
        g->state_changes += g->raster[a] != b;
        g->raster[a] = b;
        return result(g, S_OK, 12);
    }
    if ((op == OP_SetSamplerState) && a < 16 && b < 16) {
        uint32_t value = arg(g, 3);
        bool changed = g->samplers[a][b] != value;
        ++g->stats.sampler_sets;
        if (b == 8) { // D3DSAMP_MIPMAPLODBIAS, preserve the raw float bits
            ++g->stats.bias_sets;
            g->stats.bias_changes += changed;
        } else if (b == 9) {
            ++g->stats.level_sets;
            g->stats.level_changes += changed;
        }
        g->state_changes += changed;
        g->samplers[a][b] = value;
        return result(g, S_OK, 16);
    }
    if ((op == OP_SetTextureStageState) && a < 8 && b < 64) {
        uint32_t value = arg(g, 3);
        g->state_changes += g->stages[a][b] != value;
        g->stages[a][b] = value;
        return result(g, S_OK, 16);
    }
    if ((op == OP_SetTransform) && a < 257) {
        memcpy(g->transforms[a], guest_pointer(b), 64);
#ifdef FO_STEAM_GPU_TEST
        if (a == 256 || a == 2 || a == 3) {
            for (unsigned k = 0; k < 16; ++k) {
                uint32_t bits = g->transforms[a][k];
                if ((bits & 0x7f800000u) != 0x7f800000u)
                    continue;
                ++g->stats.bad_transform[a == 256 ? 0 : a - 1];
                if (!g->stats.first_bad_frame) {
                    g->stats.first_bad_frame = g->presents + 1;
                    g->stats.first_bad_pc = rd32(g->cpu.esp);
                    g->stats.first_bad_matrix = a;
                    g->stats.first_bad_lane = k;
                    g->stats.first_bad_word = bits;
                }
                break;
            }
        }
#endif
        return result(g, S_OK, 12);
    }
    if ((op == OP_SetTexture) && a < 16) {
        Texture *next = find_texture(g, b);
        if (b && !next)
            return result(g, INVALID_CALL, 12);
        if (g->texture_slots[a] == b)
            return result(g, S_OK, 12);
        Texture *previous = find_texture(g, g->texture_slots[a]);
        if (next)
            ++next->refs;
        if (previous)
            d3d_texture_release(g, previous);
        ++g->state_changes;
        g->texture_slots[a] = b;
        return result(g, S_OK, 12);
    }
    if ((op == OP_SetStreamSource) && a == 0 && bind_buffer(g, &g->stream, b, 6)) {
        g->stream_offset = arg(g, 3);
        g->stride = arg(g, 4);
        return result(g, S_OK, 20);
    }
    if ((op == OP_SetFVF)) {
        program_clear_declaration(g);
        g->fvf = a;
        return result(g, S_OK, 8);
    }
    if ((op == OP_SetIndices) && bind_buffer(g, &g->indices, a, 7)) {
        return result(g, S_OK, 8);
    }
    if (((op == OP_DrawIndexedPrimitive) || (op == OP_DrawPrimitive)) && g->scene) {
        bool indexed = (op == OP_DrawIndexedPrimitive);
        Buffer *vb = find_buffer(g, g->stream), *ib = indexed ? find_buffer(g, g->indices) : NULL;
        uint64_t start = native_now_ns();
        bool rendered = vb && (!indexed || ib) && render_geometry(g, vb, ib);
        g->render_ns += native_now_ns() - start;
        if (!rendered) {
            fprintf(g->log, "DX9 draw rejected: type=%u vertices=%u triangles=%u FVF=%x stride=%u "
                    "texture=%08x vertexShader=%08x pixelShader=%08x depth=%u/%u blend=%u/%u/%u "
                    "colorMask=%x stencil=%u\n",
                    a, indexed ? arg(g, 4) : 0, arg(g, indexed ? 6 : 3), g->fvf, g->stride,
                    g->texture_slots[0], g->vertex_shader, g->pixel_shader,
                    g->raster[7], g->raster[23], g->raster[27], g->raster[19], g->raster[20],
                    g->raster[D3D_COLOR_WRITE_ENABLE], g->raster[D3D_STENCIL_ENABLE]);
            return false;
        }
        ++g->draws;
        ++g->frame_draws;
        return result(g, S_OK, indexed ? 28 : 16);
    }
    return false;
}

static bool device(Game *g, const char *name)
{
    if (arg(g, 0) != g->device || !g->device)
        return false;
    uint32_t a = arg(g, 1), b = arg(g, 2);
    if (IS("AddRef"))
        return result(g, ++g->device_refs, 4);
    if (IS("Release") && g->device_refs)
        return result(g, --g->device_refs, 4);
    uint8_t op = device_operation(name);
    if (op)
        return device_direct(g, op);
    if (IS("GetDeviceCaps")) {
        caps(a, 0, 1);
        return result(g, S_OK, 8);
    }
    if (IS("CreateDepthStencilSurface") || IS("CreateRenderTarget"))
        return create_surface(g, IS("CreateDepthStencilSurface"));
    if (IS("GetRenderTarget"))
        return !a ? get_target(g, g->color_target, b, 12) : result(g, INVALID_CALL, 12);
    if (IS("GetDepthStencilSurface"))
        return get_target(g, g->depth_target, a, 8);
    if (IS("SetRenderTarget"))
        return !a ? set_target(g, b, false) : result(g, INVALID_CALL, 12);
    if (IS("SetDepthStencilSurface"))
        return set_target(g, a, true);
    if (IS("CreateVertexBuffer") || IS("CreateIndexBuffer"))
        return create_buffer(g, IS("CreateVertexBuffer"));
    if (IS("BeginScene") || IS("EndScene")) {
        if (g->scene == IS("BeginScene"))
            return result(g, INVALID_CALL, 4);
        g->scene = IS("BeginScene");
        return result(g, S_OK, 4);
    }
    if (IS("SetMaterial")) {
        memcpy(g->material, guest_pointer(a), sizeof g->material);
        return result(g, S_OK, 8);
    }
    if (IS("SetLight") || IS("LightEnable")) {
        size_t slot = 0, length = sizeof g->lights / sizeof *g->lights;
        while (slot < length && g->lights[slot].defined && g->lights[slot].index != a)
            ++slot;
        const void *data = IS("SetLight") && b ? game_bytes(g, b, sizeof g->lights[0].values) : NULL;
        if (slot == length || (IS("SetLight") && !data))
            return result(g, INVALID_CALL, 12);
        g->lights[slot].index = a;
        g->lights[slot].defined = true;
        if (data)
            memcpy(g->lights[slot].values, data, sizeof g->lights[slot].values);
        else
            g->lights[slot].enabled = b != 0;
        return result(g, S_OK, 12);
    }
    if (IS("CreateTexture"))
        return create_texture(g, a, b);
    if (IS("SetViewport")) {
        memcpy(g->viewport, guest_pointer(a), sizeof g->viewport);
        return result(g, S_OK, 8);
    }
    if (IS("GetViewport")) {
        uint8_t *out = a ? game_bytes(g, a, sizeof g->viewport) : NULL;
        if (!out)
            return result(g, INVALID_CALL, 8);
        memcpy(out, g->viewport, sizeof g->viewport);
        return result(g, S_OK, 8);
    }
    if (IS("SetScissorRect") || IS("GetScissorRect")) {
        uint8_t *rectangle = a ? game_bytes(g, a, sizeof(D3DRect)) : NULL;
        if (!rectangle)
            return result(g, INVALID_CALL, 8);
        if (IS("GetScissorRect")) {
            memcpy(rectangle, &g->scissor, sizeof g->scissor);
        } else {
            const Surface *target = d3d_surface_lookup(g, g->color_target, NULL);
            D3DRect rect;
            memcpy(&rect, rectangle, sizeof rect);
            if (!target || rect.left < 0 || rect.top < 0 || rect.right < rect.left ||
                rect.bottom < rect.top || rect.right > (int32_t)target->width || rect.bottom > (int32_t)target->height)
                return result(g, INVALID_CALL, 8);
            g->scissor = rect;
        }
        return result(g, S_OK, 8);
    }
    if (IS("Clear")) {
        unsigned flags = arg(g, 3);
        uint32_t color = arg(g, 4), stencil = arg(g, 6);
        float depth = rdf32(g->cpu.esp + 24);
        const uint8_t *rects = b && a <= LOW_SIZE / sizeof(D3DRect) ?
                               game_bytes(g, b, (size_t)a * sizeof(D3DRect)) : NULL;
        Surface *depth_surface = d3d_surface_lookup(g, g->depth_target, NULL);
        const char *rejected = NULL;
        if ((!a && b) || (a && !rects) || (flags & ~7u))
            rejected = "invalid rectangles or flags";
        else if ((flags & (D3D_CLEAR_DEPTH | D3D_CLEAR_STENCIL)) && !depth_surface)
            rejected = "depth-stencil surface is unbound";
        else if ((flags & D3D_CLEAR_DEPTH) && !(depth >= 0.f && depth <= 1.f))
            rejected = "depth outside [0,1]";
        else if ((flags & D3D_CLEAR_STENCIL) && !d3d_stencil_mask(depth_surface))
            rejected = "bound depth format has no stencil";
        if (rejected) {
            fprintf(g->log, "DX9 Clear at Present #%u from %08x rejected: %s (count=%u flags=%x)\n",
                    g->presents, rd32(g->cpu.esp), rejected, a, flags);
            return result(g, INVALID_CALL, 28);
        }

        uint64_t start = native_now_ns();
        bool cleared = render_clear(g, flags, color, depth, stencil, rects, a);
        g->render_ns += native_now_ns() - start;
        if (!cleared) {
            fprintf(g->log, "DX9 Clear at Present #%u from %08x failed: count=%u flags=%x color=%08x depth=%08x format=%u\n",
                    g->presents, rd32(g->cpu.esp), a, flags, g->color_target, g->depth_target,
                    depth_surface ? depth_surface->format : 0);
            g->stop = "DX9 could not clear the active surface";
            return false;
        }
        if (flags & D3D_CLEAR_COLOR)
            g->clear = color;
        ++g->clears;
        return result(g, S_OK, 28);
    }
    if (IS("Present") && !a && !b && !arg(g, 3) && !arg(g, 4)) {
        ++g->presents;
        g->presented_draws = g->frame_draws;
        g->frame_draws = 0;
        if (g->presents <= 7 || !(g->presents % 60))
            fprintf(g->log, "Present #%u, Clear calls %u, ARGB %08x\n", g->presents, g->clears, g->clear);
        return result(g, S_OK, 20);
    }
    return false;
}

bool d3d_dispatch(Game *g, const Import *call)
{
    const char *name = call->name;
    if (program_dispatch(g, call))
        return true;
    if (IS("LoadLibraryA") && !strcasecmp((const char *)guest_pointer(arg(g, 0)), "d3d9.dll"))
        return result(g, MODULE, 4);
    if (IS("GetProcAddress") && arg(g, 0) == MODULE) {
        uint32_t function = arg(g, 1);
        bool match = function > 0xffff && !strcmp((const char *)guest_pointer(function), "Direct3DCreate9");
        return result(g, match ? add_import(g, "d3d9.dll", "Direct3DCreate9") : 0, 8);
    }
    if (IS("Direct3DCreate9")) {
        if (arg(g, 0) != 32)
            return result(g, 0, 4);
        if (!g->d3d)
            g->d3d = make_interface(g, &d3d_root);
        if (g->d3d)
            g->d3d_refs++;
        return result(g, g->d3d, 4);
    }
    if (!strcmp(call->dll, d3d_root.dll))
        return root(g, name);
    if (!strcmp(call->dll, d3d_device.dll))
        return device(g, name);
    if (!strcmp(call->dll, d3d_surface.dll))
        return surface(g, name);
    if (!strcmp(call->dll, d3d_vertex_buffer.dll) || !strcmp(call->dll, d3d_index_buffer.dll))
        return buffer(g, name);
    if (!strcmp(call->dll, d3d_texture.dll))
        return texture(g, name);
    return false;
}
