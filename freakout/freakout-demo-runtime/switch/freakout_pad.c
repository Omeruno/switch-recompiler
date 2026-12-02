#include "freakout_pad.h"
#include <string.h>

static int direction(uint16_t buttons, uint16_t negative, uint16_t positive)
{
    return !!(buttons & positive) - !!(buttons & negative);
}

unsigned fo_pad_pov(const FoXboxPad *pad)
{
    static const unsigned angles[3][3] = {
        {31500, 0, 4500}, {27000, UINT32_MAX, 9000}, {22500, 18000, 13500},
    };
    int x = direction(pad->buttons, FO_XBOX_LEFT, FO_XBOX_RIGHT);
    int y = direction(pad->buttons, FO_XBOX_UP, FO_XBOX_DOWN);
    return angles[y + 1][x + 1];
}

void fo_pad_keyboard(const FoXboxPad *pad, uint8_t keys[256])
{
    enum { DEAD_ZONE = 10000 };
    uint16_t directions = pad->buttons & (FO_XBOX_UP | FO_XBOX_DOWN | FO_XBOX_LEFT | FO_XBOX_RIGHT);
    if (!(directions & (FO_XBOX_LEFT | FO_XBOX_RIGHT))) {
        if (pad->lx < -DEAD_ZONE)
            directions |= FO_XBOX_LEFT;
        if (pad->lx > DEAD_ZONE)
            directions |= FO_XBOX_RIGHT;
    }
    if (!(directions & (FO_XBOX_UP | FO_XBOX_DOWN))) {
        if (pad->ly > DEAD_ZONE)
            directions |= FO_XBOX_UP;
        if (pad->ly < -DEAD_ZONE)
            directions |= FO_XBOX_DOWN;
    }
    int x = direction(directions, FO_XBOX_LEFT, FO_XBOX_RIGHT);
    int y = direction(directions, FO_XBOX_UP, FO_XBOX_DOWN);
    memset(keys, 0, 256);
    keys[FO_DIK_UP] = y < 0 ? 0x80 : 0;
    keys[FO_DIK_DOWN] = y > 0 ? 0x80 : 0;
    keys[FO_DIK_LEFT] = x < 0 ? 0x80 : 0;
    keys[FO_DIK_RIGHT] = x > 0 ? 0x80 : 0;
    keys[FO_DIK_RETURN] = pad->buttons & FO_XBOX_A ? 0x80 : 0;
    keys[FO_DIK_ESCAPE] = pad->buttons & (FO_XBOX_B | FO_XBOX_START) ? 0x80 : 0;
    keys[FO_DIK_SPACE] = (pad->buttons & FO_XBOX_X) || pad->right_trigger > 127 ? 0x80 : 0;
}
