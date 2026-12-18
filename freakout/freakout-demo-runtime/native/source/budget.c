#include "budget.h"
#ifdef FO_STEAM_GPU_TEST
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

enum { WINDOW = 120 };
enum { WALL, CPU_TIME, RENDER, AUDIO, PRESENT, GPU_WAIT, REPORT, CHANNELS };
typedef struct {
    uint64_t ns[WINDOW];
    unsigned count;
} Series;
static struct {
    Series series[CHANNELS];
    uint64_t cpu, render, last_report, high_memory, file_bytes;
    unsigned posed, calls, switches, blocked, reads;
} window;

static uint64_t thread_time(void)
{
#ifdef __SWITCH__
    u64 ticks;
    u32 id = hosversionAtLeast(13,0,0) ? InfoType_ThreadTickCount : InfoType_ThreadTickCountDeprecated;
    if (R_FAILED(svcGetInfo(&ticks, id, threadGetCurHandle(), TickCountInfo_Total)))
        return 0;
    return armTicksToNs(ticks);
#else
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t))
        return 0;
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
#endif
}

static void memory_sample(Game *g)
{
#ifdef __SWITCH__
    u64 used, total;
    if (R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) &&
        R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0))) {
        if (window.high_memory < used)
            window.high_memory = used;
        fprintf(g->log, "Process #%u bytes=%llu total=%llu sampledPeak=%llu\n",
                g->presents, (unsigned long long)used, (unsigned long long)total,
                (unsigned long long)window.high_memory);
    }
#else
    (void)g;
#endif
}

void budget_begin(Game *g)
{
    memset(&window, 0, sizeof window);
#ifdef __SWITCH__
    s32 core = -1, priority = -1;
    u64 allowed = 0, affinity = 0;
    Handle thread = threadGetCurHandle();
    Result ca = svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    Result cb = svcGetThreadCoreMask(&core, &affinity, thread);
    Result cc = svcGetThreadPriority(&priority, thread);
    fprintf(g->log, "Platform appletType=%d timerHz=%llu allowed=%llx affinity=%llx preferred=%d "
            "priority=%d rc=%x/%x/%x\n", (int)appletGetAppletType(), (unsigned long long)armGetSystemTickFreq(),
            (unsigned long long)allowed, (unsigned long long)affinity, (int)core,
            (int)priority, (unsigned)ca, (unsigned)cb, (unsigned)cc);
#endif
    memory_sample(g);
    window.cpu = thread_time();
    if (!window.cpu)
        fputs("Main thread CPU clock unavailable\n", g->log);
}

static int order(const void *pa, const void *pb)
{
    uint64_t a = *(const uint64_t *)pa, b = *(const uint64_t *)pb;
    return (a>b) - (a<b);
}

static void sample(unsigned id, uint64_t ns)
{
    Series *s = &window.series[id];
    if (s->count < WINDOW)
        s->ns[s->count++] = ns;
}

static void report(FILE *log, unsigned id, const char *name)
{
    Series *s = &window.series[id];
    unsigned n = s->count;
    if (!n)
        return;
    uint64_t total = 0;
    qsort(s->ns, n, sizeof *s->ns, order);
    for (unsigned i = 0; i < n; ++i)
        total += s->ns[i];
    fprintf(log, " %s[%u]=%.3f/%.3f/%.3f/%.3f/%.3f", name, n, total / (n*1e6),
            s->ns[(n*50-1)/100]/1e6, s->ns[(n*95-1)/100]/1e6, s->ns[(n*99-1)/100]/1e6,
            s->ns[n-1]/1e6);
    s->count = 0;
}

void budget_report_cost(uint64_t ns)
{
    window.last_report = ns;
}

void budget_end_frame(Game *g, uint64_t wall, uint64_t audio, uint64_t present, unsigned poses)
{
    uint64_t now = thread_time();
    sample(WALL, wall);
    if (window.cpu && now >= window.cpu)
        sample(CPU_TIME, now - window.cpu);
    window.cpu = now;
    sample(RENDER, g->render_ns - window.render);
    window.render = g->render_ns;
    sample(AUDIO, audio);
    sample(PRESENT, present);
    if (g->gpu)
        sample(GPU_WAIT, g->gpu_wait_ns);
    g->gpu_wait_ns = 0;
    sample(REPORT, window.last_report);
    window.posed += poses != 0;
    window.switches += g->trace_switches;
    window.blocked += g->trace_waits;
    if (g->presents % WINDOW)
        return;
    fprintf(g->log, "Budget #%u avg/p50/p95/p99/max_ms", g->presents);
    report(g->log, WALL, "wall");
    report(g->log, CPU_TIME, "mainCPU");
    report(g->log, RENDER, "render");
    report(g->log, AUDIO, "audio");
    report(g->log, PRESENT, "present");
    report(g->log, GPU_WAIT, "gpuWait");
    report(g->log, REPORT, "frameReport");
    fprintf(g->log, "\nInterval #%u posed=%u imports=%u scheduler=%u blocked=%u archive=%u bytes=%llu "
            "inputReads=%u buttonDown=%u up=%u heldReads=%u lockVB=%u lockIB=%u readOnly=%u "
            "discard=%u noOverwrite=%u rejected=%u writableBytes=%llu\n",
            g->presents, window.posed, g->calls - window.calls, window.switches, window.blocked,
            g->archive_reads - window.reads, (unsigned long long)(g->file_bytes - window.file_bytes),
            g->stats.reads, g->stats.down, g->stats.up, g->stats.held, g->stats.vb, g->stats.ib,
            g->stats.readonly, g->stats.discard, g->stats.nooverwrite, g->stats.rejects,
            (unsigned long long)g->stats.written);
    memory_sample(g);
    window.calls = g->calls;
    window.file_bytes = g->file_bytes;
    window.reads = g->archive_reads;
    window.posed = window.switches = window.blocked = 0;
    memset(&g->stats, 0, sizeof g->stats);
}
#endif
