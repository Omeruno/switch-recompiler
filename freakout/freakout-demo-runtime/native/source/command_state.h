#ifndef FO_COMMAND_STATE_H
#define FO_COMMAND_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// The recording thread owns this state. No handles survive a command list.
// A new target or a clear also forces all subsequent bindings to be explicit.
enum {
    FO_PROGRAMS = 1u, FO_VIEWPORT = 2u, FO_RASTER = 4u, FO_DEPTH = 8u,
    FO_COLOR = 16u, FO_BLEND = 32u, FO_MASK = 64u, FO_LAYOUT = 128u
};

static inline bool command_changed(unsigned *valid, unsigned bit, void *saved,
                                   const void *value, size_t size)
{
    if ((*valid & bit) && !memcmp(saved, value, size))
        return false;
    memcpy(saved, value, size);
    *valid |= bit;
    return true;
}
#endif
