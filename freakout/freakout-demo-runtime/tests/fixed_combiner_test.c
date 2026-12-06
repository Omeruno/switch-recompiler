#include "combiner.h"
#include <assert.h>

int main(void)
{
    uint32_t stages[8][64] = {
        { [D3D_STAGE_COLOR_OP] = D3D_OP_SELECT1, [D3D_STAGE_COLOR_ARG1] = D3D_ARG_TEXTURE,
          [D3D_STAGE_ALPHA_OP] = D3D_OP_SELECT2, [D3D_STAGE_ALPHA_ARG2] = D3D_ARG_DIFFUSE },
        { [D3D_STAGE_COLOR_OP] = D3D_OP_MODULATE, [D3D_STAGE_COLOR_ARG1] = D3D_ARG_CURRENT,
          [D3D_STAGE_COLOR_ARG2] = D3D_ARG_TEXTURE,
          [D3D_STAGE_ALPHA_OP] = D3D_OP_SELECT1, [D3D_STAGE_ALPHA_ARG1] = D3D_ARG_CURRENT },
    };
    uint32_t textures[16] = {1, 2};
    const uint32_t texels[FO_FIXED_STAGES] = {0x2040a0c0u, 0x0080ff55u};
    const float tint[4] = {0.25f, 0.5f, 0.75f, 0.5f};
    FixedCombiner combiner;

    // The alpha-only selection must not also multiply RGB by the vertex tint.
    assert(fixed_combiner(&combiner, stages, textures, UINT32_MAX) == 3);
    assert(fixed_shade(&combiner, tint, texels) == 0x8020a040u);
    textures[1] = 0;
    assert(fixed_combiner(&combiner, stages, textures, UINT32_MAX) == 1);
    assert(fixed_shade(&combiner, tint, texels) == 0x8040a0c0u);

    stages[0][D3D_STAGE_COLOR_ARG1] = D3D_ARG_TEXTURE | D3D_ARG_ALPHA_REPLICATE | D3D_ARG_COMPLEMENT;
    assert(fixed_combiner(&combiner, stages, textures, UINT32_MAX) == 1);
    assert(fixed_shade(&combiner, tint, texels) == 0x80dfdfdfu);
    stages[0][D3D_STAGE_COLOR_OP] = D3D_OP_DISABLE;
    textures[1] = 2;
    assert(fixed_combiner(&combiner, stages, textures, UINT32_MAX) == 0);
    assert(fixed_shade(&combiner, tint, texels) == 0x80bf8040u);
}
