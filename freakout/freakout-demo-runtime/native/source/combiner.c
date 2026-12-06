#include "combiner.h"
#include <stdbool.h>
#include <string.h>

_Static_assert(sizeof(FixedStage) == 16 && sizeof(FixedCombiner) == 48, "std140 combiner layout");

static bool samples_texture(unsigned op, unsigned first, unsigned second)
{
    return op > D3D_OP_DISABLE &&
           ((op != D3D_OP_SELECT2 && (first & D3D_ARG_SELECT_MASK) == D3D_ARG_TEXTURE) ||
            (op != D3D_OP_SELECT1 && (second & D3D_ARG_SELECT_MASK) == D3D_ARG_TEXTURE));
}

// Packed identically for the scalar CPU path and the std140 GPU uniform.
static uint32_t operation(unsigned op, unsigned first, unsigned second)
{
    return op | (first & 63) << 8 | (second & 63) << 16;
}

unsigned fixed_combiner(FixedCombiner *out, const uint32_t stages[8][64],
                        const uint32_t textures[16], uint32_t factor)
{
    memset(out, 0, sizeof *out);
    out->factor[0] = (factor >> 16 & 255) * (1.f / 255.f);
    out->factor[1] = (factor >> 8 & 255) * (1.f / 255.f);
    out->factor[2] = (factor & 255) * (1.f / 255.f);
    out->factor[3] = (factor >> 24) * (1.f / 255.f);
    unsigned mask = 0;
    for (unsigned i = 0; i < FO_FIXED_STAGES; ++i) {
        const uint32_t *s = stages[i];
        unsigned color = s[D3D_STAGE_COLOR_OP], alpha = s[D3D_STAGE_ALPHA_OP];
        if (color <= D3D_OP_DISABLE)
            break;
        unsigned c1 = s[D3D_STAGE_COLOR_ARG1], c2 = s[D3D_STAGE_COLOR_ARG2];
        unsigned a1 = s[D3D_STAGE_ALPHA_ARG1], a2 = s[D3D_STAGE_ALPHA_ARG2];
        bool sample = samples_texture(color, c1, c2) || samples_texture(alpha, a1, a2);
        // D3D terminates a stage that needs a texture when its binding is NULL.
        if (sample && !textures[i])
            break;
        out->stages[i] = (FixedStage){operation(color, c1, c2), operation(alpha, a1, a2), sample, 0};
        mask |= (unsigned)sample << i;
    }
    return mask;
}

static float argument(unsigned mode, unsigned lane, const float diffuse[4], const float current[4],
                      const float texel[4], const float factor[4])
{
    const float *sources[] = {diffuse, current, texel, factor};
    unsigned select = mode & D3D_ARG_SELECT_MASK;
    float value = select < sizeof sources / sizeof *sources ?
                  sources[select][mode & D3D_ARG_ALPHA_REPLICATE ? 3 : lane] : current[lane];
    return mode & D3D_ARG_COMPLEMENT ? 1.f - value : value;
}

static float combine(unsigned op, float first, float second, float current)
{
    switch (op) {
    case D3D_OP_SELECT1: return first;
    case D3D_OP_SELECT2: return second;
    case D3D_OP_MODULATE: return first * second;
    case D3D_OP_MODULATE2X: return 2.f * first * second;
    case D3D_OP_MODULATE4X: return 4.f * first * second;
    case D3D_OP_ADD: return first + second;
    default: return current;
    }
}

uint32_t fixed_shade(const FixedCombiner *combiner, const float diffuse[4], const uint32_t texels[FO_FIXED_STAGES])
{
    float current[4];
    memcpy(current, diffuse, sizeof current);
    for (unsigned i = 0; i < FO_FIXED_STAGES && combiner->stages[i].color; ++i) {
        const FixedStage *stage = &combiner->stages[i];
        float texel[4], next[4];
        for (unsigned lane = 0; lane < 4; ++lane)
            texel[lane] = (texels[i] >> (8 * lane) & 255) * (1.f / 255.f);
        for (unsigned lane = 0; lane < 4; ++lane) {
            unsigned op = lane == 3 ? stage->alpha : stage->color;
            float a = argument(op >> 8, lane, diffuse, current, texel, combiner->factor);
            float b = argument(op >> 16, lane, diffuse, current, texel, combiner->factor);
            float value = combine(op & 255, a, b, current[lane]);
            next[lane] = value > 1.f ? 1.f : value < 0.f ? 0.f : value;
        }
        memcpy(current, next, sizeof current);
    }
    uint32_t color = 0;
    for (unsigned lane = 0; lane < 4; ++lane)
        color |= (uint32_t)(current[lane] * 255.f + 0.5f) << (lane * 8);
    return color;
}
