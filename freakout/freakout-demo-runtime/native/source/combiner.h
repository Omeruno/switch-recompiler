#ifndef FO_COMBINER_H
#define FO_COMBINER_H

#include <stdint.h>

enum {
    D3D_STAGE_COLOR_OP = 1, D3D_STAGE_COLOR_ARG1 = 2, D3D_STAGE_COLOR_ARG2 = 3,
    D3D_STAGE_ALPHA_OP = 4, D3D_STAGE_ALPHA_ARG1 = 5, D3D_STAGE_ALPHA_ARG2 = 6,
    D3D_STAGE_TEXCOORD = 11, D3D_STAGE_TRANSFORM = 24, D3D_STAGE_RESULT = 28,
    D3D_OP_DISABLE = 1, D3D_OP_SELECT1 = 2, D3D_OP_SELECT2 = 3, D3D_OP_MODULATE = 4,
    D3D_OP_MODULATE2X = 5, D3D_OP_MODULATE4X = 6, D3D_OP_ADD = 7,
    D3D_ARG_DIFFUSE = 0, D3D_ARG_CURRENT = 1, D3D_ARG_TEXTURE = 2, D3D_ARG_FACTOR = 3,
    D3D_ARG_SELECT_MASK = 15, D3D_ARG_COMPLEMENT = 16, D3D_ARG_ALPHA_REPLICATE = 32,
    D3D_RS_TEXTURE_FACTOR = 60,
    FO_FIXED_STAGES = 2,
};

typedef struct {
    uint32_t color, alpha, sample, padding;
} FixedStage;

typedef struct {
    FixedStage stages[FO_FIXED_STAGES];
    float factor[4];
} FixedCombiner;

unsigned fixed_combiner(FixedCombiner *out, const uint32_t stages[8][64],
                        const uint32_t textures[16], uint32_t factor);
uint32_t fixed_shade(const FixedCombiner *combiner, const float diffuse[4], const uint32_t texels[FO_FIXED_STAGES]);

#endif
