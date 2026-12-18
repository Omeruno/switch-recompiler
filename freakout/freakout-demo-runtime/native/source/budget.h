#ifndef FO_BUDGET_H
#define FO_BUDGET_H
#include "game.h"

void budget_begin(Game *g);
void budget_end_frame(Game *g, uint64_t wall, uint64_t audio, uint64_t present, unsigned poses);
void budget_report_cost(uint64_t ns);
#endif
