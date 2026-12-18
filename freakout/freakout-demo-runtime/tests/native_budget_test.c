// Exercise a synthetic 120-frame window. No game assets or GPU needed.
#include <assert.h>
#include "../native/source/budget.c"
int main(void)
{
    Game *g = calloc(1, sizeof *g);
    assert(g);
    g->log = tmpfile();
    assert(g->log);
    budget_begin(g);
    for (unsigned i = 1; i <= 120; ++i) {
        g->presents = i;
        g->render_ns += 500000;
        ++g->stats.vb;
        ++g->calls;
        g->trace_switches = 3;
        budget_end_frame(g, (121-i)*1000000, 0, 0, i & 1);
    }
    rewind(g->log);
    char text[2048] = {0};
    assert(fread(text,1,sizeof text-1,g->log));
    assert(strstr(text, "wall[120]=60.500/60.000/114.000/119.000/120.000"));
    assert(strstr(text, "render[120]=0.500/0.500/0.500/0.500/0.500"));
    assert(strstr(text, "posed=60 imports=120 scheduler=360"));
    assert(strstr(text, "lockVB=120") && !g->stats.vb && !window.series[WALL].count);
    fclose(g->log);
    free(g);
}
