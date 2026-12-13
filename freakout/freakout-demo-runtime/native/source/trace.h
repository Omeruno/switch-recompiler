#ifndef FO_TRACE_H
#define FO_TRACE_H
#include "game.h"

extern unsigned fo_trace_active;
void fo_trace_call(uint32_t address, uint32_t sp);
void fo_trace_return(uint32_t sp);
void trace_resume(unsigned thread);
void trace_pause(uint32_t address, uint32_t sp);
void trace_api(unsigned slot, uint64_t ns);
void trace_frame(Game *g, uint64_t frame_ns, unsigned posed);
void trace_local(Game *g, const uint8_t *vertices, unsigned count);
#endif
