#include "game.h"
#include "texture_index.h"
#include "trace.h"
#include "combiner.h"
#include "shader.h"
#include "gpu.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct { float position[4], uv[4], tint[4]; ShaderVaryings varying; } ClipVertex;
typedef struct { float x, y, z, inv_w, uv[4], tint[4]; ShaderVaryings varying; } Vertex;

struct RenderScratch {
    void *cache;
    unsigned rows;
#ifdef __SWITCH__
    GpuVertex *vertices;
    uint16_t *indices;
    unsigned vertex_capacity, index_capacity;
#endif
};

static void *grow(void *buffer, unsigned *capacity, unsigned count, size_t size)
{
    if (count <= *capacity)
        return buffer;
    unsigned next = *capacity ? *capacity : 64;
    while (next < count)
        next *= 2;
    void *larger = realloc(buffer, next * size);
    if (larger)
        *capacity = next;
    return larger;
}

void render_close(Game *g)
{
    struct RenderScratch *scratch = g->render_scratch;
    if (!scratch)
        return;
#ifdef __SWITCH__
    free(scratch->vertices);
    free(scratch->indices);
#endif
    free(scratch->cache);
    free(scratch);
    g->render_scratch = NULL;
}

#ifdef __SWITCH__
static void stage_vertex(GpuVertex *vertex, const ClipVertex *source, bool programmable)
{
    memcpy(vertex->position, source->position, sizeof vertex->position);
    if (programmable) {
        vertex->varying = source->varying;
        return;
    }
    vertex->varying = (ShaderVaryings){0};
    for (unsigned lane = 0; lane < 4; ++lane)
        vertex->varying.value[0][lane] = source->tint[lane] / 255.f;
    memcpy(&vertex->varying.value[2], source->uv, sizeof source->uv);
}
#endif

typedef struct {
    const Shader *vertex, *pixel;
    ShaderVec vertex_constants[256], pixel_constants[32];
    VertexAttribute attributes[16];
    const Surface *textures[16];
    const Game *game;
    unsigned fragments;
    bool software_skin;
} ShaderDraw;

typedef struct {
    FixedCombiner combiner;
    Surface *textures[FO_FIXED_STAGES];
    unsigned samplers;
    float ambient_light[3], ambient_material[3], emissive_material[3], diffuse_alpha;
    bool lit_without_normals, ambient_from_vertex, emissive_from_vertex, alpha_from_vertex;
} FixedDraw;

typedef struct {
    Surface *surface, *depth_surface;
    uint32_t *color;
    float *depth;
    uint8_t *stencil;
    unsigned width, height, depth_width, sample_step;
    bool alpha;
} DrawTarget;

static uint32_t rgba(uint32_t red, uint32_t green, uint32_t blue, uint32_t alpha)
{
    return red | green << 8 | blue << 16 | alpha << 24;
}

bool render_allocate(Game *g)
{
    if (g->pixels && g->depth_pixels)
        return true;
    if (!g->back.width || !g->back.height || g->back.width > 1920 || g->back.height > 1080)
        return false;
    unsigned step = g->raster_divisor ? g->raster_divisor : 1;
    g->frame_width = (g->back.width + step - 1) / step;
    g->frame_height = (g->back.height + step - 1) / step;
    size_t count = (size_t)g->back.width * g->back.height;
    g->pixels = calloc((size_t)g->frame_width * g->frame_height, sizeof *g->pixels);
    g->depth_pixels = malloc(count * sizeof *g->depth_pixels);
    if (!g->pixels || !g->depth_pixels)
        return false;
    for (size_t i = 0; i < count; ++i)
        g->depth_pixels[i] = 1.0f;
    return true;
}

bool render_stencil_allocate(Surface *surface)
{
    if (!surface->stencil_samples)
        surface->stencil_samples = calloc((size_t)surface->width * surface->height, 1);
    return surface->stencil_samples != NULL;
}

static bool draw_target(Game *g, DrawTarget *target, bool need_depth, bool need_stencil)
{
    Surface *color = d3d_surface_lookup(g, g->color_target, NULL);
    if (!color || (color->format != 21 && color->format != 22))
        return false;
    *target = (DrawTarget){.surface = color, .width = color->width, .height = color->height, .sample_step = 1,
                          .alpha = color->format == 21};
    if (color == &g->back) {
        if (!render_allocate(g))
            return false;
        target->color = g->pixels;
        target->width = g->frame_width;
        target->height = g->frame_height;
        if (g->raster_divisor)
            target->sample_step = g->raster_divisor;
    } else {
        if (!color->decoded)
            color->decoded = calloc((size_t)color->width * color->height, sizeof *color->decoded);
        if (!color->decoded)
            return false;
        target->color = color->decoded;
    }
    if (!need_depth && !need_stencil)
        return true;
    Surface *depth = d3d_surface_lookup(g, g->depth_target, NULL);
    if (!depth || depth->width < color->width || depth->height < color->height)
        return false;
    target->depth_surface = depth;
    target->depth_width = depth->width;
    if (need_stencil && (!d3d_stencil_mask(depth) || !render_stencil_allocate(depth)))
        return false;
    target->stencil = need_stencil ? depth->stencil_samples : NULL;
    if (depth == &g->depth) {
        if (!render_allocate(g))
            return false;
        target->depth = g->depth_pixels;
    } else {
        if (!depth->depth_samples) {
            size_t count = (size_t)depth->width * depth->height;
            depth->depth_samples = malloc(count * sizeof(float));
            if (!depth->depth_samples)
                return false;
            for (size_t i = 0; i < count; ++i)
                depth->depth_samples[i] = 1.f;
        }
        target->depth = depth->depth_samples;
    }
    return true;
}

static D3DRect intersect(D3DRect a, D3DRect b)
{
    return (D3DRect){
        a.left > b.left ? a.left : b.left,
        a.top > b.top ? a.top : b.top,
        a.right < b.right ? a.right : b.right,
        a.bottom < b.bottom ? a.bottom : b.bottom,
    };
}

static void clear_cpu(const DrawTarget *target, const D3DRect *rect, unsigned flags,
                      uint32_t color, float depth, uint8_t stencil)
{
    if (flags & D3D_CLEAR_COLOR) {
        unsigned step = target->sample_step;
        unsigned x0 = (rect->left + step - 1) / step, x1 = (rect->right + step - 1) / step;
        unsigned y0 = (rect->top + step - 1) / step, y1 = (rect->bottom + step - 1) / step;
        for (unsigned y = y0; y < y1; ++y)
            for (unsigned x = x0; x < x1; ++x)
                target->color[y * target->width + x] = color;
    }
    if (flags & D3D_CLEAR_DEPTH)
        for (int32_t y = rect->top; y < rect->bottom; ++y)
            for (int32_t x = rect->left; x < rect->right; ++x)
                target->depth[y * target->depth_width + x] = depth;
    if (flags & D3D_CLEAR_STENCIL)
        for (int32_t y = rect->top; y < rect->bottom; ++y)
            memset(target->stencil + y * target->depth_width + rect->left, stencil, rect->right - rect->left);
}

bool render_clear(Game *g, unsigned flags, uint32_t color, float depth, uint32_t stencil,
                  const uint8_t *rects, unsigned count)
{
    if (!flags)
        return true;
    DrawTarget target;
    if (!draw_target(g, &target, flags & D3D_CLEAR_DEPTH, flags & D3D_CLEAR_STENCIL))
        return false;

    const uint32_t *vp = g->viewport;
    unsigned left = vp[0] < target.surface->width ? vp[0] : target.surface->width;
    unsigned top = vp[1] < target.surface->height ? vp[1] : target.surface->height;
    unsigned width = target.surface->width - left;
    unsigned height = target.surface->height - top;
    D3DRect viewport = {left, top, left + (vp[2] < width ? vp[2] : width),
                                          top + (vp[3] < height ? vp[3] : height)};
    if (g->raster[D3D_SCISSOR_TEST])
        viewport = intersect(viewport, g->scissor);
    if (!target.alpha)
        color |= 0xff000000u;
    if (target.stencil)
        stencil &= d3d_stencil_mask(target.depth_surface);
    uint32_t cpu_color = rgba((color >> 16) & 255, (color >> 8) & 255, color & 255, color >> 24);
#ifdef __SWITCH__
    bool main_target = target.surface == &g->back && (!target.depth_surface || target.depth_surface == &g->depth);
    if (g->gpu_requested && !g->gpu && main_target && !gpu_start(g)) {
        g->gpu_requested = false;
        fputs("Live deko3d initialization failed, using CPU renderer\n", g->log);
    }
    if (g->gpu && ((target.stencil && target.depth_surface->format != D3D_DEPTH24_STENCIL8) ||
                   !gpu_set_target(g, target.surface, target.depth_surface)) &&
        !gpu_fallback(g, "unsupported render-target clear"))
        return false;
#endif

    bool has_color_write = false;
    for (unsigned i = 0; i < (count ? count : 1); ++i) {
        D3DRect rect = viewport;
        if (count) {
            D3DRect requested;
            memcpy(&requested, rects + (size_t)i * sizeof requested, sizeof requested);
            rect = intersect(viewport, requested);
        }
        if (rect.left >= rect.right || rect.top >= rect.bottom)
            continue;
        unsigned features = (count > 1 ? 1u : 0u) | (flags & D3D_CLEAR_STENCIL);
        if (rect.left || rect.top || rect.right != (int32_t)target.surface->width ||
            rect.bottom != (int32_t)target.surface->height)
            features |= 2;
        if (features & ~g->clear_features) {
            g->clear_features |= features;
            fprintf(g->log, "DX9 Clear at Present #%u from %08x: count=%u flags=%x region=%d,%d-%d,%d target=%ux%u\n",
                    g->presents, rd32(g->cpu.esp), count, flags, rect.left, rect.top, rect.right, rect.bottom,
                    target.surface->width, target.surface->height);
            fflush(g->log);
        }
#ifdef __SWITCH__
        if (g->gpu) {
            gpu_clear(g, &rect, flags, color, depth, stencil);
            continue;
        }
#endif
        clear_cpu(&target, &rect, flags, cpu_color, depth, stencil);
        has_color_write |= (flags & D3D_CLEAR_COLOR) != 0;
    }
    if (has_color_write && target.surface != &g->back)
        target.surface->gpu_generation = ++g->texture_generation;
    return true;
}

static uint32_t rgb565(unsigned value)
{
    unsigned red = (value >> 11) & 31, green = (value >> 5) & 63, blue = value & 31;
    return rgba((red << 3) | (red >> 2), (green << 2) | (green >> 4),
                (blue << 3) | (blue >> 2), 255);
}

static uint32_t mix_color(uint32_t a, uint32_t b, unsigned wa, unsigned wb)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        unsigned first = (a >> shift) & 255, second = (b >> shift) & 255;
        result |= ((wa * first + wb * second) / (wa + wb)) << shift;
    }
    return result;
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static void decode_block(const uint8_t *data, unsigned mode, uint32_t block[16])
{
    const uint8_t *rgb = data + (mode == 1 ? 0 : 8);
    unsigned first = get16(rgb), second = get16(rgb + 2);
    uint32_t palette[4] = {rgb565(first), rgb565(second)};
    if (mode != 1 || first > second) {
        palette[2] = mix_color(palette[0], palette[1], 2, 1);
        palette[3] = mix_color(palette[0], palette[1], 1, 2);
    } else {
        palette[2] = mix_color(palette[0], palette[1], 1, 1);
    }
    unsigned alpha[8] = {data[0], data[1]};
    uint64_t codes = 0;
    if (mode == 5) {
        unsigned steps = alpha[0] > alpha[1] ? 7 : 5;
        for (unsigned i = 1; i < steps; ++i)
            alpha[i + 1] = ((steps - i) * alpha[0] + i * alpha[1]) / steps;
        if (steps == 5)
            alpha[7] = 255;
        for (unsigned i = 0; i < 6; ++i)
            codes |= (uint64_t)data[2 + i] << (8 * i);
    }
    for (unsigned i = 0; i < 16; ++i) {
        uint32_t color = palette[(rgb[4 + i / 4] >> ((i % 4) * 2)) & 3];
        if (mode == 3)
            color = (color & 0xffffff) | (((data[i / 2] >> ((i & 1) * 4) & 15) * 17u) << 24);
        if (mode == 5)
            color = (color & 0xffffff) | alpha[(codes >> (3 * i)) & 7] << 24;
        block[i] = color;
    }
}

uint32_t *decode_texture(Game *g, const Surface *s)
{
    if (!s || !s->data || !s->width || !s->height)
        return NULL;
    unsigned mode = s->format == 0x31545844u ? 1 : s->format == 0x33545844u ? 3 :
                    s->format == 0x35545844u ? 5 : 0;
    if (!mode && s->format != 20 && s->format != 21 && s->format != 22 && s->format != 50)
        return NULL;
    uint32_t *pixels = malloc((size_t)s->width * s->height * sizeof *pixels);
    if (!pixels)
        return NULL;
    const uint8_t *data = game_bytes(g, s->data, surface_bytes(s));
    if (!data) {
        free(pixels);
        return NULL;
    }
    if (!mode) {
        unsigned pitch = surface_pitch(s), bytes = s->format == 50 ? 1 : s->format == 20 ? 3 : 4;
        for (unsigned y = 0; y < s->height; ++y) {
            const uint8_t *row = data + y * pitch;
            for (unsigned x = 0; x < s->width; ++x, row += bytes)
                pixels[y * s->width + x] = bytes == 1 ? rgba(row[0], row[0], row[0], 255) :
                    rgba(row[2], row[1], row[0], s->format == 21 ? row[3] : 255);
        }
        return pixels;
    }
    for (unsigned y = 0; y < s->height; y += 4) {
        for (unsigned x = 0; x < s->width; x += 4) {
            uint32_t block[16];
            decode_block(data, mode, block);
            data += mode == 1 ? 8 : 16;
            for (unsigned dy = 0; dy < 4 && y + dy < s->height; ++dy)
                for (unsigned dx = 0; dx < 4 && x + dx < s->width; ++dx)
                    pixels[(y + dy) * s->width + x + dx] = block[dy * 4 + dx];
        }
    }
    return pixels;
}

static int coord(int value, int size, unsigned mode)
{
    if (mode == 3)
        return value < 0 ? 0 : value >= size ? size - 1 : value;
    if (mode != 2 && !(size & (size - 1)))
        return (unsigned)value & (unsigned)(size - 1);
    int period = size * (mode == 2 ? 2 : 1);
    int remainder = value % period;
    if (remainder < 0)
        remainder += period;
    return remainder < size ? remainder : period - remainder - 1;
}

static uint32_t filter_pair(uint32_t a, uint32_t b, unsigned weight)
{
    const uint32_t channels = 0x00ff00ff;
    unsigned inverse = 256 - weight;
    uint32_t red_blue = (a & channels) * inverse + (b & channels) * weight;
    uint32_t green_alpha = ((a >> 8) & channels) * inverse + ((b >> 8) & channels) * weight;
    return ((red_blue >> 8) & channels) | (green_alpha & ~channels);
}

static uint32_t sample(const Game *g, unsigned slot, const Surface *t, const uint32_t *image, float u, float v)
{
    const float x = u * t->width - 0.5f, y = v * t->height - 0.5f;
    const int ix = floorf(x), iy = floorf(y);
    unsigned u_mode = g->samplers[slot][1], v_mode = g->samplers[slot][2];
    unsigned ax = coord(ix, t->width, u_mode), bx = coord(ix + 1, t->width, u_mode);
    unsigned ay = coord(iy, t->height, v_mode) * t->width, by = coord(iy + 1, t->height, v_mode) * t->width;
    unsigned fx = (x - ix) * 256, fy = (y - iy) * 256;
    uint32_t top = filter_pair(image[ay + ax], image[ay + bx], fx);
    uint32_t bottom = filter_pair(image[by + ax], image[by + bx], fx);
    return filter_pair(top, bottom, fy);
}

static bool ensure_decoded_texture(Game *g, Surface *surface)
{
    if (!surface->decoded)
        surface->decoded = decode_texture(g, surface);
    return surface->decoded != NULL;
}

static Surface *texture_at(Game *g, unsigned slot)
{
    Texture *texture = find_texture(g, g->texture_slots[slot]);
    if (!texture)
        return NULL;
    Surface *surface = &texture->mip[0];
#ifdef __SWITCH__
    if (g->gpu && gpu_uses_compressed_texture(surface))
        return surface->data ? surface : NULL;
#endif
    return ensure_decoded_texture(g, surface) ? surface : NULL;
}

#ifdef __SWITCH__
static bool decode_draw_textures(Game *g, const FixedDraw *fixed, const ShaderDraw *draw)
{
    for (unsigned i = 0; i < FO_FIXED_STAGES; ++i)
        if (fixed->textures[i] && !ensure_decoded_texture(g, fixed->textures[i]))
            return false;
    for (unsigned i = 0; i < 16; ++i)
        if (draw->textures[i] && !texture_at(g, i))
            return false;
    return true;
}
#endif

static ShaderVec shade_sample(void *context, unsigned slot, ShaderVec uv)
{
    const ShaderDraw *draw = context;
    const Surface *surface = draw->textures[slot];
    if (!isfinite(uv[0]) || !isfinite(uv[1]))
        return (ShaderVec){0};
    for (unsigned i = 0; i < 2; ++i) {
        switch (draw->game->samplers[slot][1 + i]) {
        case 2: {
            float fraction = uv[i] * 0.5f - floorf(uv[i] * 0.5f);
            uv[i] = 1.f - fabsf(1.f - 2.f * fraction);
            break;
        }
        case 3: uv[i] = fminf(fmaxf(uv[i], 0.f), 1.f); break;
        default: uv[i] -= floorf(uv[i]); break;
        }
    }
    uint32_t rgba;
    if (draw->game->samplers[slot][5] == 1 && draw->game->samplers[slot][6] == 1) {
        unsigned x = fminf(uv[0] * surface->width, surface->width - 1);
        unsigned y = fminf(uv[1] * surface->height, surface->height - 1);
        rgba = surface->decoded[y * surface->width + x];
    } else {
        rgba = sample(draw->game, slot, surface, surface->decoded, uv[0], uv[1]);
    }
    return (ShaderVec){rgba & 255, rgba >> 8 & 255, rgba >> 16 & 255, rgba >> 24} * (1.f / 255.f);
}

static bool prepare_shaders(Game *g, ShaderDraw *draw)
{
    draw->game = g;
    draw->vertex = program_shader(g, g->vertex_shader, true);
    draw->pixel = program_shader(g, g->pixel_shader, false);
    if (!draw->vertex || !draw->pixel) {
        fprintf(g->log, "Unsupported shader bytecode: vertex=%08x pixel=%08x\n", g->vertex_shader, g->pixel_shader);
        return false;
    }
    shader_constants(draw->vertex, draw->vertex_constants, g->vertex_constants);
    shader_constants(draw->pixel, draw->pixel_constants, g->pixel_constants);
    draw->software_skin = skin_constants(g, draw->vertex_constants, g->vertex_shader);
    size_t bytes;
    const uint8_t *declaration = program_data(g, g->declaration, &bytes);
    if (!declaration || bytes < 16)
        return false;
    for (unsigned i = 0; i < 16; ++i) {
        unsigned binding = draw->vertex->inputs[i];
        if (!binding)
            continue;
        const uint8_t *element = declaration, *end = declaration + bytes - 8;
        while (element < end && (element[6] != (binding & 15) || element[7] != (binding >> 4 & 15)))
            element += 8;
        unsigned offset = get16(element + 2), type = element[4];
        unsigned length = type == 4 ? 4 : (type + 1) * 4;
        if (element == end || get16(element) || element[5] || type > 4 || offset + length > g->stride) {
            fprintf(g->log, "Unsupported vertex element v%u: stream=%u offset=%u type=%u semantic=%02x\n",
                    i, get16(element), offset, type, binding & 255);
            return false;
        }
        draw->attributes[i].present = true;
        draw->attributes[i].type = type;
        draw->attributes[i].offset = offset;
    }
    for (unsigned i = 0; i < 16; ++i) {
        if (!(draw->pixel->samplers & (1u << i)))
            continue;
        unsigned u = g->samplers[i][1], v = g->samplers[i][2];
        draw->textures[i] = texture_at(g, i);
        if (!draw->textures[i] || u > 3 || v > 3) {
            fprintf(g->log, "Unsupported shader sampler %u: texture=%08x address=%u,%u\n",
                    i, g->texture_slots[i], u, v);
            return false;
        }
    }
    return true;
}

static bool read_program_vertex(const ShaderDraw *draw, const uint8_t *source, ClipVertex *out)
{
    ShaderVec values[16] = {{0}}, position;
    uint8_t skinned[72];
    if (draw->software_skin) {
        memcpy(skinned, source, sizeof skinned);
        memset(skinned + 12, 0, 16);
        source = skinned;
    }
    for (unsigned i = 0; i < 16; ++i) {
        if (!draw->attributes[i].present)
            continue;
        const uint8_t *field = source + draw->attributes[i].offset;
        if (draw->attributes[i].type == 4)
            values[i] = (ShaderVec){field[2], field[1], field[0], field[3]} * (1.f / 255.f);
        else {
            values[i][3] = 1.f;
            memcpy(&values[i], field, 4 * (draw->attributes[i].type + 1));
        }
    }
    if (!shader_vertex(draw->vertex, draw->vertex_constants, values, &position, &out->varying))
        return false;
    memcpy(out->position, &position, sizeof position);
    return true;
}

static void transform(float vertex[4], const uint32_t *state)
{
    float matrix[16], result[4];
    memcpy(matrix, state, sizeof matrix);
    for (unsigned col = 0; col < 4; ++col)
        result[col] = vertex[0] * matrix[col] + vertex[1] * matrix[col + 4] +
                      vertex[2] * matrix[col + 8] + vertex[3] * matrix[col + 12];
    memcpy(vertex, result, sizeof result);
}

static void transform_normal(float normal[4], const uint32_t *state)
{
    float m[16];
    memcpy(m, state, sizeof m);
    const float adjugate[3][3] = {
        {m[5]*m[10]-m[6]*m[9], m[6]*m[8]-m[4]*m[10], m[4]*m[9]-m[5]*m[8]},
        {m[2]*m[9]-m[1]*m[10], m[0]*m[10]-m[2]*m[8], m[1]*m[8]-m[0]*m[9]},
        {m[1]*m[6]-m[2]*m[5], m[2]*m[4]-m[0]*m[6], m[0]*m[5]-m[1]*m[4]},
    };
    float determinant = m[0]*adjugate[0][0] + m[1]*adjugate[0][1] + m[2]*adjugate[0][2];
    if (fabsf(determinant) < 1e-12f)
        return;
    float transformed[3];
    for (unsigned i = 0; i < 3; ++i)
        transformed[i] = (normal[0]*adjugate[0][i] + normal[1]*adjugate[1][i] +
                          normal[2]*adjugate[2][i]) / determinant;
    memcpy(normal, transformed, sizeof transformed);
}

static float dot3(const float a[4], const float b[4])
{
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

static bool fixed_texcoord(const Game *g, unsigned stage, const uint8_t *source, unsigned offset,
                           const float camera[4], bool screen, float out[2])
{
    enum { PASSTHROUGH, CAMERA_NORMAL, CAMERA_POSITION, CAMERA_REFLECTION };
    unsigned input = g->stages[stage][D3D_STAGE_TEXCOORD] >> 16;
    float coord[4] = {0, 0, 1, 0};
    if (screen || input == PASSTHROUGH) {
        memcpy(coord, source + offset, 8);
    } else if (input == CAMERA_POSITION) {
        memcpy(coord, camera, sizeof coord);
    } else if ((input == CAMERA_NORMAL || input == CAMERA_REFLECTION) && (g->fvf & 0x10)) {
        memcpy(coord, source + 12, 12);
        transform_normal(coord, g->transforms[256]);
        transform_normal(coord, g->transforms[2]);
        float normal_length = sqrtf(dot3(coord, coord));
        if (normal_length > 0 && (input == CAMERA_REFLECTION || g->raster[143]))
            for (unsigned i = 0; i < 3; ++i)
                coord[i] /= normal_length;
        if (input == CAMERA_REFLECTION) {
            float distance = sqrtf(dot3(camera, camera));
            float projection = 2.f * dot3(camera, coord);
            if (distance > 0)
                for (unsigned i = 0; i < 3; ++i)
                    coord[i] = (camera[i] - projection * coord[i]) / distance;
        }
        coord[3] = 1.f;
    }
    if (g->stages[stage][D3D_STAGE_TRANSFORM] == 2)
        transform(coord, g->transforms[16 + stage]);
    memcpy(out, coord, 2 * sizeof(float));
    return isfinite(out[0]) && isfinite(out[1]) && fabsf(out[0]) < 4096 && fabsf(out[1]) < 4096;
}

static void prepare_lighting_without_normals(const Game *g, FixedDraw *draw)
{
    if (!g->raster[D3D_LIGHTING] || (g->fvf & 0x1e) != 2)
        return;

    enum { MATERIAL_COLOR1 = 1, LIGHT_DIRECTIONAL = 3 };
    const unsigned ambient = g->raster[D3D_AMBIENT];
    for (unsigned i = 0; i < 3; ++i)
        draw->ambient_light[i] = ((ambient >> (16 - 8 * i)) & 255) / 255.f;
    for (unsigned i = 0; i < sizeof g->lights / sizeof *g->lights && g->lights[i].defined; ++i) {
        if (!g->lights[i].enabled)
            continue;
        const uint32_t *light = g->lights[i].values;
        float local_ambient[3];
        memcpy(local_ambient, light + 9, sizeof local_ambient);
        if (light[0] != LIGHT_DIRECTIONAL) {
            // Local ambient light requires position-dependent attenuation.
            if (local_ambient[0] || local_ambient[1] || local_ambient[2])
                return;
            continue;
        }
        for (unsigned lane = 0; lane < 3; ++lane)
            draw->ambient_light[lane] += local_ambient[lane];
    }

    const bool color1 = (g->fvf & 0x40) && g->raster[D3D_COLOR_VERTEX];
    draw->ambient_from_vertex = color1 && g->raster[D3D_AMBIENT_MATERIAL_SOURCE] == MATERIAL_COLOR1;
    draw->emissive_from_vertex = color1 && g->raster[D3D_EMISSIVE_MATERIAL_SOURCE] == MATERIAL_COLOR1;
    draw->alpha_from_vertex = color1 && g->raster[D3D_DIFFUSE_MATERIAL_SOURCE] == MATERIAL_COLOR1;
    memcpy(draw->ambient_material, g->material + 4, sizeof draw->ambient_material);
    memcpy(draw->emissive_material, g->material + 12, sizeof draw->emissive_material);
    memcpy(&draw->diffuse_alpha, g->material + 3, sizeof draw->diffuse_alpha);
    draw->lit_without_normals = true;
}

static bool read_vertex(Game *g, const uint8_t *source, const FixedDraw *material, ClipVertex *out)
{
    float position[] = {0, 0, 0, 1};
    float camera[4] = {0};
    memcpy(position, source, 12);
    bool colored = (g->fvf & 0x40) != 0;
    bool screen = (g->fvf & 0x0e) == 4;
    unsigned offset = screen ? 16 : (g->fvf & 0x10) ? 24 : 12;
    uint32_t tint = UINT32_MAX;
    if (colored) {
        uint32_t argb;
        memcpy(&argb, source + offset, 4);
        tint = rgba(argb >> 16 & 255, argb >> 8 & 255, argb & 255, argb >> 24);
    }
    if (screen) {
        float reciprocal, near, far;
        memcpy(&reciprocal, source + 12, 4);
        memcpy(&near, &g->viewport[4], 4);
        memcpy(&far, &g->viewport[5], 4);
        if (!(reciprocal > 0) || !g->viewport[2] || !g->viewport[3] || !(far > near)) {
            ++g->stats.bad_rhw;
            return false;
        }
        position[3] = 1.f / reciprocal;
        position[0] = ((position[0] + 0.5f - g->viewport[0]) * 2.f / g->viewport[2] - 1.f) * position[3];
        position[1] = (1.f - (position[1] + 0.5f - g->viewport[1]) * 2.f / g->viewport[3]) * position[3];
        position[2] = (position[2] - near) / (far - near) * position[3];
    } else {
        transform(position, g->transforms[256]);
        transform(position, g->transforms[2]);
        memcpy(camera, position, sizeof camera);
        transform(position, g->transforms[3]);
    }
    for (unsigned i = 0; i < 4; ++i) {
        if (!isfinite(position[i])) {
            ++g->stats.bad_xyz;
            return false;
        }
        out->position[i] = position[i];
        out->tint[i] = (tint >> (i * 8)) & 255;
    }
    if (material->lit_without_normals) {
        // A missing normal contributes zero to diffuse and specular lighting.
        for (unsigned i = 0; i < 3; ++i) {
            float vertex_color = out->tint[i] / 255.f;
            float ambient = material->ambient_from_vertex ? vertex_color : material->ambient_material[i];
            float emissive = material->emissive_from_vertex ? vertex_color : material->emissive_material[i];
            out->tint[i] = fminf(1.f, fmaxf(0.f, emissive + ambient * material->ambient_light[i])) * 255.f;
        }
        if (!material->alpha_from_vertex)
            out->tint[3] = fminf(1.f, fmaxf(0.f, material->diffuse_alpha)) * 255.f;
    }
    for (unsigned stage = 0; stage < FO_FIXED_STAGES; ++stage)
        if ((material->samplers & (1u << stage)) &&
            !fixed_texcoord(g, stage, source, offset + (colored ? 4 : 0), camera, screen, &out->uv[2 * stage])) {
            ++g->stats.bad_uv;
            return false;
        }
    return true;
}

static unsigned blend_factor(unsigned code, unsigned src, unsigned dst, unsigned src_alpha,
                             unsigned dst_alpha, unsigned constant, bool alpha)
{
    switch (code) {
    case 1: return 0;
    case 2: return 255;
    case 3: return src;
    case 4: return 255 - src;
    case 5: return src_alpha;
    case 6: return 255 - src_alpha;
    case 7: return dst_alpha;
    case 8: return 255 - dst_alpha;
    case 9: return dst;
    case 10: return 255 - dst;
    case 11: return alpha ? 255 : src_alpha < 255 - dst_alpha ? src_alpha : 255 - dst_alpha;
    case 14: return constant;
    case 15: return 255 - constant;
    default: return 0;
    }
}

static uint32_t blend(const Game *g, uint32_t src, uint32_t dst)
{
    uint32_t packed = 0;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        unsigned a = src >> shift & 255, b = dst >> shift & 255;
        bool alpha = shift == 24;
        bool separate = alpha && g->raster[D3D_SEPARATE_ALPHA_BLEND];
        unsigned op = g->raster[separate ? D3D_BLEND_OP_ALPHA : D3D_BLEND_OP];
        unsigned constant_shift = shift == 0 ? 16 : shift == 16 ? 0 : shift;
        unsigned constant = g->raster[D3D_BLEND_FACTOR] >> constant_shift & 255;
        unsigned sa = blend_factor(g->raster[separate ? D3D_SRC_BLEND_ALPHA : 19],
                                   a, b, src >> 24, dst >> 24, constant, alpha);
        unsigned sb = blend_factor(g->raster[separate ? D3D_DST_BLEND_ALPHA : 20],
                                   a, b, src >> 24, dst >> 24, constant, alpha);
        int value;
        switch (op) {
        case 2: value = ((int)(a * sa) - (int)(b * sb)) / 255; break;
        case 3: value = ((int)(b * sb) - (int)(a * sa)) / 255; break;
        case 4: value = a < b ? a : b; break;
        case 5: value = a > b ? a : b; break;
        default: value = (a * sa + b * sb) / 255; break;
        }
        packed |= (uint32_t)(value > 255 ? 255 : value < 0 ? 0 : value) << shift;
    }
    return packed;
}

static Vertex viewport_vertex(const Game *g, const ClipVertex *input, float scale, bool programmable)
{
    const float *p = input->position;
    float inv = 1.0f / p[3], near, far;
    memcpy(&near, &g->viewport[4], sizeof near);
    memcpy(&far, &g->viewport[5], sizeof far);
    Vertex out = {.x = (g->viewport[0] + (p[0] * inv * 0.5f + 0.5f) * g->viewport[2]) * scale,
                  .y = (g->viewport[1] + (0.5f - p[1] * inv * 0.5f) * g->viewport[3]) * scale,
                  .z = near + p[2] * inv * (far - near), .inv_w = inv};
    memcpy(out.uv, input->uv, sizeof out.uv);
    memcpy(out.tint, input->tint, sizeof out.tint);
    if (programmable)
        out.varying = input->varying;
    return out;
}

static float plane_distance(const ClipVertex *vertex, unsigned plane)
{
    const float *p = vertex->position;
    switch (plane) {
    case 0: return p[3] - 0.000001f;
    case 1: return p[3] + p[0];
    case 2: return p[3] - p[0];
    case 3: return p[3] + p[1];
    case 4: return p[3] - p[1];
    case 5: return p[2];
    default: return p[3] - p[2];
    }
}

static ClipVertex interpolate(const ClipVertex *a, const ClipVertex *b, float weight, bool programmable)
{
    ClipVertex out = {0};
    for (unsigned i = 0; i < 4; ++i) {
        out.position[i] = a->position[i] + (b->position[i] - a->position[i]) * weight;
        out.tint[i] = a->tint[i] + (b->tint[i] - a->tint[i]) * weight;
        out.uv[i] = a->uv[i] + (b->uv[i] - a->uv[i]) * weight;
    }
    if (programmable)
        for (unsigned i = 0; i < SHADER_VARYINGS; ++i)
            out.varying.value[i] = a->varying.value[i] + (b->varying.value[i] - a->varying.value[i]) * weight;
    return out;
}

static void triangle(Game *g, const DrawTarget *target, const FixedDraw *fixed, ShaderDraw *shader, Vertex a, Vertex b, Vertex c);

static void clip_triangle(Game *g, const DrawTarget *target, const FixedDraw *fixed, ShaderDraw *shader, const ClipVertex input[3])
{
    enum { PLANES = 7, MAX_POLYGON = 3 + PLANES };
    ClipVertex records[2][MAX_POLYGON];
    memcpy(records[0], input, 3 * sizeof *input);
    unsigned count = 3;
    for (unsigned plane = 0; plane < PLANES && count >= 3; ++plane) {
        ClipVertex *vertices = records[plane & 1], *next = records[(plane + 1) & 1];
        unsigned used = 0;
        const ClipVertex *previous = &vertices[count - 1];
        float previous_distance = plane_distance(previous, plane);
        for (unsigned i = 0; i < count; ++i) {
            const ClipVertex *current = &vertices[i];
            float distance = plane_distance(current, plane);
            if ((distance < 0) != (previous_distance < 0) && distance && previous_distance)
                next[used++] = interpolate(previous, current, previous_distance / (previous_distance - distance), shader != NULL);
            if (distance >= 0)
                next[used++] = *current;
            previous = current;
            previous_distance = distance;
        }
        count = used;
    }
    if (count < 3)
        return;
    const ClipVertex *vertices = records[PLANES & 1];
    float scale = 1.f / target->sample_step;
    Vertex first = viewport_vertex(g, &vertices[0], scale, shader != NULL);
    Vertex previous = viewport_vertex(g, &vertices[1], scale, shader != NULL);
    for (unsigned i = 2; i < count; ++i) {
        Vertex current = viewport_vertex(g, &vertices[i], scale, shader != NULL);
        triangle(g, target, fixed, shader, first, previous, current);
        previous = current;
    }
}

static bool depth_pass(unsigned function, float incoming, float stored)
{
    switch (function) {
    case 1: return false;
    case 2: return incoming < stored;
    case 3: return incoming == stored;
    case 4: return incoming <= stored + 0.0000001f;
    case 5: return incoming > stored;
    case 6: return incoming != stored;
    case 7: return incoming >= stored;
    default: return true;
    }
}

static unsigned stencil_op(unsigned operation, unsigned old, unsigned reference, unsigned bits)
{
    switch (operation) {
    case 2: return 0;
    case 3: return reference;
    case 4: return old < bits ? old + 1 : bits;
    case 5: return old ? old - 1 : 0;
    case 6: return old ^ bits;
    case 7: return (old + 1) & bits;
    case 8: return (old - 1) & bits;
    default: return old;
    }
}

static void triangle(Game *g, const DrawTarget *target, const FixedDraw *fixed, ShaderDraw *shader, Vertex a, Vertex b, Vertex c)
{
    float bx = b.x - a.x, by = b.y - a.y, cx = c.x - a.x, cy = c.y - a.y;
    float area = bx * cy - by * cx;
    if (!isfinite(area) || area == 0 || (g->raster[22] == 2 && area > 0) || (g->raster[22] == 3 && area < 0))
        return;
    bool depth_enabled = g->raster[7] && target->depth;
    unsigned stencil_bits = target->stencil ? d3d_stencil_mask(target->depth_surface) : 0;
    unsigned stencil_ref = g->raster[D3D_STENCIL_REF] & stencil_bits;
    unsigned stencil_read = g->raster[D3D_STENCIL_MASK] & stencil_bits;
    unsigned stencil_write = g->raster[D3D_STENCIL_WRITE_MASK] & stencil_bits;
    unsigned stencil_state = g->raster[D3D_TWO_SIDED_STENCIL] && area < 0 ?
                             D3D_CCW_STENCIL_FAIL : D3D_STENCIL_FAIL;
    uint32_t color_mask = 0;
    for (unsigned channel = 0; channel < 4; ++channel)
        if (g->raster[D3D_COLOR_WRITE_ENABLE] & (1u << channel))
            color_mask |= 255u << (channel * 8);
    float inverse = 1.0f / area;
    int x0 = fmaxf(0, fminf(target->width, floorf(fminf(a.x, fminf(b.x, c.x)))));
    int x1 = fmaxf(0, fminf(target->width, ceilf(fmaxf(a.x, fmaxf(b.x, c.x)))));
    int y0 = fmaxf(0, fminf(target->height, floorf(fminf(a.y, fminf(b.y, c.y)))));
    int y1 = fmaxf(0, fminf(target->height, ceilf(fmaxf(a.y, fmaxf(b.y, c.y)))));
    if (g->raster[D3D_SCISSOR_TEST]) {
        unsigned step = target->sample_step;
        D3DRect bounds = {x0, y0, x1, y1};
        D3DRect scissor = {(g->scissor.left + step - 1) / step, (g->scissor.top + step - 1) / step,
                           (g->scissor.right + step - 1) / step, (g->scissor.bottom + step - 1) / step};
        bounds = intersect(bounds, scissor);
        x0 = bounds.left;
        y0 = bounds.top;
        x1 = bounds.right;
        y1 = bounds.bottom;
    }
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            float dx = x + 0.5f - a.x, dy = y + 0.5f - a.y;
            float wb = (cy * dx - cx * dy) * inverse, wc = (bx * dy - by * dx) * inverse;
            float wa = 1.0f - wb - wc;
            if (wa < 0 || wb < 0 || wc < 0)
                continue;
            float z = a.z * wa + b.z * wb + c.z * wc;
            unsigned pixel = y * target->width + x;
            unsigned depth_index = (y * target->depth_width + x) * target->sample_step;
            if (z < 0 || z > 1.000001f)
                continue;
            bool z_pass = !depth_enabled || depth_pass(g->raster[23], z, target->depth[depth_index]);
            if (!z_pass && !stencil_bits)
                continue;
            wa *= a.inv_w;
            wb *= b.inv_w;
            wc *= c.inv_w;
            float weight = 1.0f / (wa + wb + wc);
            uint32_t value;
            if (shader) {
                ShaderVaryings varyings;
                for (unsigned i = 0; i < SHADER_VARYINGS; ++i)
                    varyings.value[i] = (a.varying.value[i] * wa + b.varying.value[i] * wb + c.varying.value[i] * wc) * weight;
                ShaderVec color = shader_pixel(shader->pixel, shader->pixel_constants, &varyings, shade_sample, shader);
                value = rgba(fminf(fmaxf(color[0], 0.f), 1.f) * 255.f,
                             fminf(fmaxf(color[1], 0.f), 1.f) * 255.f,
                             fminf(fmaxf(color[2], 0.f), 1.f) * 255.f,
                             fminf(fmaxf(color[3], 0.f), 1.f) * 255.f);
            } else {
                uint32_t texels[FO_FIXED_STAGES] = {0};
                for (unsigned i = 0; i < FO_FIXED_STAGES; ++i) {
                    const Surface *surface = fixed->textures[i];
                    if (!surface)
                        continue;
                    unsigned u = 2 * i, v = u + 1;
                    texels[i] = sample(g, i, surface, surface->decoded,
                                       (a.uv[u] * wa + b.uv[u] * wb + c.uv[u] * wc) * weight,
                                       (a.uv[v] * wa + b.uv[v] * wb + c.uv[v] * wc) * weight);
                }
                float diffuse[4];
                for (unsigned i = 0; i < 4; ++i)
                    diffuse[i] = (a.tint[i] * wa + b.tint[i] * wb + c.tint[i] * wc) * (weight / 255.f);
                value = fixed_shade(&fixed->combiner, diffuse, texels);
            }
            if (g->raster[15]) {
                unsigned alpha = value >> 24, reference = g->raster[24] & 255;
                unsigned equality = g->raster[25];
                if (equality == 1 || (equality == 2 && alpha >= reference) ||
                    (equality == 3 && alpha != reference) || (equality == 4 && alpha > reference) ||
                    (equality == 5 && alpha <= reference) || (equality == 6 && alpha == reference) ||
                    (equality == 7 && alpha < reference))
                    continue;
            }
            if (stencil_bits) {
                uint8_t *stencil_pixel = target->stencil + depth_index;
                unsigned before = *stencil_pixel;
                bool stencil_pass = depth_pass(g->raster[stencil_state + 3], stencil_ref & stencil_read,
                                               before & stencil_read);
                unsigned op = g->raster[stencil_state + (stencil_pass ? (z_pass ? 2 : 1) : 0)];
                unsigned after = stencil_op(op, before, stencil_ref, stencil_bits);
                *stencil_pixel = (before & ~stencil_write) | (after & stencil_write);
                if (!stencil_pass || !z_pass)
                    continue;
            }
            if (g->raster[27])
                value = blend(g, value, target->color[pixel]);
            if (color_mask) {
                value = (value & color_mask) | (target->color[pixel] & ~color_mask);
                target->color[pixel] = target->alpha ? value : value | 0xff000000u;
            }
            if (shader)
                ++shader->fragments;
            if (depth_enabled && g->raster[14])
                target->depth[depth_index] = z;
        }
    }
}

static bool supported_blend(unsigned source, unsigned dest, unsigned op)
{
    return ((source >= 1 && source <= 11) || source == 14 || source == 15) &&
           ((dest >= 1 && dest <= 11) || dest == 14 || dest == 15) && op >= 1 && op <= 5;
}

bool render_geometry(Game *g, const Buffer *vb, const Buffer *ib)
{
    uint64_t setup = g->sample_cpu ? native_now_ns() : 0;
    unsigned type = arg(g, 1), n = arg(g, ib ? 6 : 3);
    if (type < 4 || type > 6 || !n || n > 65536)
        return false;
    unsigned index_count = type == 4 ? 3 * n : n + 2;
    unsigned minimum = ib ? arg(g, 3) : 0, count = ib ? arg(g, 4) : index_count;
    unsigned first = ib ? arg(g, 5) : 0;
    int64_t base = ib ? (int32_t)arg(g, 2) + (int64_t)minimum : (int64_t)arg(g, 2);
    bool screen = (g->fvf & 0x0e) == 4;
    unsigned stride = 20 + (screen ? 4 : (g->fvf & 0x10) ? 12 : 0) + ((g->fvf & 0x40) ? 4 : 0);
    bool fixed = (g->fvf & ~0x50) == 0x102 || ((g->fvf & ~0x40) == 0x104);
    bool programmable = g->vertex_shader || g->pixel_shader;
    if (!g->stride ||
        (!programmable && (!fixed || g->stride != stride)) ||
        (ib && ib->format != 101 && ib->format != 102) || !count || count > 65536 || base < 0 ||
        (g->raster[7] && (g->raster[23] < 1 || g->raster[23] > 8)) ||
        (g->raster[27] && (!supported_blend(g->raster[19], g->raster[20], g->raster[D3D_BLEND_OP]) ||
                           (g->raster[D3D_SEPARATE_ALPHA_BLEND] &&
                            !supported_blend(g->raster[D3D_SRC_BLEND_ALPHA], g->raster[D3D_DST_BLEND_ALPHA],
                                             g->raster[D3D_BLEND_OP_ALPHA])))))
        return false;
    uint64_t start = g->stream_offset + base * g->stride, end = start + (uint64_t)count * g->stride;
    unsigned index_size = !ib ? 0 : ib->format == 102 ? 4 : 2;
    if (end > vb->bytes || (ib && ((uint64_t)first + index_count) * index_size > ib->bytes))
        return false;
    DrawTarget target;
    if (!draw_target(g, &target, g->raster[7], g->raster[D3D_STENCIL_ENABLE]))
        return false;
    ShaderDraw shaders = {0};
    FixedDraw material = {0};
    if (programmable) {
        if (!prepare_shaders(g, &shaders))
            return false;
    } else {
        prepare_lighting_without_normals(g, &material);
        material.samplers = fixed_combiner(&material.combiner, g->stages, g->texture_slots,
                                          g->raster[D3D_RS_TEXTURE_FACTOR]);
        for (unsigned i = 0; i < FO_FIXED_STAGES; ++i) {
            if (!(material.samplers & (1u << i)))
                continue;
            material.textures[i] = texture_at(g, i);
            if (!material.textures[i])
                return false;
        }
    }

    const uint8_t *indices = ib ? game_bytes(g, ib->data + first * index_size, index_count * index_size) : NULL;
    const uint8_t *vertices = game_bytes(g, vb->data + (uint32_t)start, count * g->stride);
    if (!vertices || (ib && !indices))
        return false;
    if (setup)
        g->draw_setup_ns += native_now_ns() - setup;
#ifdef FO_STEAM_GPU_TEST
    if (shaders.software_skin && g->software_skin_updates == 1)
        trace_local(g, vertices, count);
#endif
#ifdef __SWITCH__
    if (g->presents < 8)
#endif
    {
        fprintf(g->log, "Draw #%u type=%u vertices=%u triangles=%u vb=", g->draws + 1, type, count, n);
        log_hash(g->log, vertices, count * g->stride);
        if (ib) {
            fputs(" ib=", g->log);
            log_hash(g->log, indices, index_count * index_size);
        }
        fputc('\n', g->log);
    }

    bool valid = true;
#ifdef __SWITCH__
    if (g->gpu && ((target.stencil && target.depth_surface->format != D3D_DEPTH24_STENCIL8) ||
                   !gpu_set_target(g, target.surface, target.depth_surface)))
        valid = gpu_fallback(g, "unsupported draw target or stencil state");
    if (valid && g->gpu && g->gpu_vertex_programs && programmable && g->vertex_shader && g->pixel_shader) {
        const GpuGeometry geometry = {
            .vertices = vertices, .indices = indices, .count = count, .stride = g->stride,
            .index_count = index_count, .index_size = index_size, .primitive = type, .minimum = minimum,
            .vertex_revision = vb->locked ? 0 : vb->revision,
            .index_revision = ib && !ib->locked ? ib->revision : 0,
            .attributes = shaders.attributes, .vertex_constants = shaders.vertex_constants,
            .software_skin = shaders.software_skin,
        };
        if (gpu_draw(g, &geometry, shaders.textures, shaders.pixel->samplers)) {
            ++g->program_draws;
            return true;
        }
    }
#endif
    if (!g->render_scratch)
        g->render_scratch = calloc(1, sizeof *g->render_scratch);
    struct RenderScratch *scratch = g->render_scratch;
    ClipVertex *cache = scratch ? grow(scratch->cache, &scratch->rows, count,
                                      sizeof *cache + sizeof(uint32_t)) : NULL;
    uint32_t *row_map = NULL;
    if (cache) {
        scratch->cache = cache;
        row_map = (uint32_t *)(cache + scratch->rows);
        memset(row_map, 0, count * sizeof *row_map);
    }
#ifdef __SWITCH__
    unsigned gpu_count = 0, draw_count = 0;
    bool staged = false;
    if (valid && g->gpu) {
        if (row_map) {
            GpuVertex *gpu_vertices = grow(scratch->vertices, &scratch->vertex_capacity, count, sizeof *gpu_vertices);
            uint16_t *gpu_indices = grow(scratch->indices, &scratch->index_capacity, n * 3, sizeof *gpu_indices);
            if (gpu_vertices)
                scratch->vertices = gpu_vertices;
            if (gpu_indices)
                scratch->indices = gpu_indices;
            staged = gpu_vertices && gpu_indices;
        }
        if (!staged)
            valid = gpu_fallback(g, "indexed staging allocation failed");
    }
    if (valid && !g->gpu)
        valid = decode_draw_textures(g, &material, &shaders);
#endif
    for (unsigned i = 0; valid && i < n; ++i) {
        unsigned offset = type == 4 ? i * 3 : i;
        unsigned j = type == 5 ? i & 1 : 0;
        unsigned position[] = {type == 6 ? 0 : offset + j, offset + (1 ^ j), offset + 2};
        ClipVertex v[3] = {0};
        bool visible = true;
#ifdef __SWITCH__
        uint16_t triangle_indices[3];
#endif
        for (unsigned k = 0; k < 3; ++k) {
            uint32_t id = position[k];
            if (ib) {
                const uint8_t *index = indices + position[k] * index_size;
                id = get16(index);
                if (index_size == 4)
                    id |= (uint32_t)get16(index + 2) << 16;
            }
            if (id < minimum || id - minimum >= count) {
                valid = false;
                break;
            }
            unsigned row = id - minimum;
            unsigned entry = row_map ? row_map[row] : 0;
            if (!entry) {
                const uint8_t *vertex = vertices + row * g->stride;
                ClipVertex *output = row_map ? &cache[row] : &v[k];
                *output = (ClipVertex){0};
                bool decoded = programmable ? read_program_vertex(&shaders, vertex, output) :
                    read_vertex(g, vertex, &material, output);
                entry = decoded ? 2 : 1;
#ifdef __SWITCH__
                if (decoded && staged) {
                    entry += gpu_count;
                    stage_vertex(&scratch->vertices[gpu_count++], output, programmable);
                }
#endif
                if (row_map)
                    row_map[row] = entry;
            }
            if (entry == 1)
                visible = false;
#ifdef __SWITCH__
            else if (staged)
                triangle_indices[k] = entry - 2;
#endif
            else if (row_map)
                v[k] = cache[row];
        }
        if (!valid)
            break;
        if (!visible)
            continue;
#ifdef __SWITCH__
        if (staged) {
            memcpy(scratch->indices + draw_count, triangle_indices, sizeof triangle_indices);
            draw_count += 3;
            continue;
        }
#endif
        clip_triangle(g, &target, &material, programmable ? &shaders : NULL, v);
    }
#ifdef __SWITCH__
    if (valid && staged && !draw_count)
        ++g->stats.no_triangles;
    if (valid && staged && draw_count) {
        const Surface *fixed_textures[16] = {material.textures[0], material.textures[1]};
        const GpuGeometry geometry = {
            .vertices = scratch->vertices, .indices = scratch->indices, .count = gpu_count,
            .stride = sizeof *scratch->vertices, .index_count = draw_count, .index_size = sizeof *scratch->indices,
            .primitive = 4, .combiner = &material.combiner,
        };
        if (!gpu_draw(g, &geometry,
                      programmable ? shaders.textures : fixed_textures,
                      programmable ? shaders.pixel->samplers : material.samplers)) {
            valid = gpu_fallback(g, "unsupported shader or GPU upload limit") &&
                    decode_draw_textures(g, &material, &shaders);
            for (unsigned i = 0; valid && i < draw_count; i += 3) {
                ClipVertex triangle[3] = {0};
                for (unsigned k = 0; k < 3; ++k) {
                    const GpuVertex *source = &scratch->vertices[scratch->indices[i + k]];
                    memcpy(triangle[k].position, source->position, sizeof triangle[k].position);
                    triangle[k].varying = source->varying;
                    memcpy(triangle[k].uv, &source->varying.value[2], sizeof triangle[k].uv);
                    for (unsigned lane = 0; lane < 4; ++lane)
                        triangle[k].tint[lane] = source->varying.value[0][lane] * 255.f;
                }
                clip_triangle(g, &target, &material, programmable ? &shaders : NULL, triangle);
            }
        }
    }
#endif
    if (!valid)
        return false;
    if (!g->gpu && target.surface != &g->back)
        target.surface->gpu_generation = ++g->texture_generation;
    if (programmable) {
        ++g->program_draws;
        if (g->program_draws <= 8)
            fprintf(g->log, "Shader draw at Present #%u: %u shaded fragments\n", g->presents, shaders.fragments);
    }
    return true;
}
