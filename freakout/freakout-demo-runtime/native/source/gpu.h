#ifndef FREAKOUT_NATIVE_GPU_H
#define FREAKOUT_NATIVE_GPU_H

#include "game.h"
#include "shader.h"
#include "combiner.h"

typedef struct {
    uint16_t offset;
    uint8_t type;
    bool present;
} VertexAttribute;

#ifdef __SWITCH__
typedef struct {
    float position[4];
    ShaderVaryings varying;
} GpuVertex;

typedef struct {
    const void *vertices, *indices;
    uint64_t vertex_revision, index_revision;
    unsigned count, stride, index_count, index_size, primitive, minimum;
    const VertexAttribute *attributes;
    const FixedCombiner *combiner;
    const ShaderVec *vertex_constants;
    bool software_skin;
} GpuGeometry;

bool gpu_start(Game *game);
void gpu_close(Game *game);
bool gpu_set_target(Game *game, Surface *color, Surface *depth);
void gpu_release_surface(Game *game, const Surface *surface);
void gpu_clear(Game *game, const D3DRect *rect, unsigned flags, uint32_t color, float depth, uint8_t stencil);
bool gpu_present(Game *game);
unsigned gpu_output_width(const Game *game);
unsigned gpu_output_height(const Game *game);
bool gpu_fallback(Game *game, const char *reason);
bool gpu_uses_compressed_texture(const Surface *surface);
bool gpu_draw(Game *game, const GpuGeometry *geometry,
              const Surface *const textures[16], unsigned sampler_mask);
#endif

#endif
