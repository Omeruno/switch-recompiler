#include "trace.h"
#include <string.h>
#include <math.h>

unsigned fo_trace_active;
#ifdef FO_STEAM_GPU_TEST
// Single host thread, cooperative guest threads. Each sampled frame starts
// with empty stacks: do not infer a caller for code already in progress.
typedef struct { uint64_t ns; uint32_t pc, calls; } Cost;
typedef struct { Cost *cost; uint32_t sp; } Level;
typedef struct { Level level[256]; unsigned depth; uint64_t ns; } Stack;
static struct {
    Stack threads[MAX_THREADS], *current;
    Cost functions[16384], api[MAX_IMPORTS];
    uint64_t start, unknown;
    unsigned dropped, unwinds, populated;
} profile;
static Cost *lookup(uint32_t pc)
{
    unsigned i = (pc * 2654435761u) >> 18;
    for (unsigned n = 0; n < 128; n++, i = (i + 1) & 16383) {
        Cost *c = &profile.functions[i];
        if (!c->pc) {
            c->pc = pc;
            ++profile.populated;
        }
        if (c->pc == pc)
            return c;
    }
    ++profile.dropped;
    return NULL;
}
static void charge(Stack *stack)
{
    uint64_t elapsed = native_now_ns() - profile.start;
    stack->ns += elapsed;
    Cost *c = stack->depth ? stack->level[stack->depth - 1].cost : NULL;
    if (c)
        c->ns += elapsed;
    else
        profile.unknown += elapsed;
}
void fo_trace_call(uint32_t pc, uint32_t sp)
{
    // Imports are timed by dispatch_import, not translated CALL/RET.
    if (pc < PE_BASE)
        return;
    Stack *stack = profile.current;
    charge(stack);
    while (stack->depth && stack->level[stack->depth - 1].sp <= sp) {
        --stack->depth;
        ++profile.unwinds;
    }
    if (stack->depth < 256) {
        Cost *c = lookup(pc);
        if (c)
            ++c->calls;
        stack->level[stack->depth++] = (Level){c, sp};
    } else {
        ++profile.dropped;
    }
    profile.start = native_now_ns();
}
void fo_trace_return(uint32_t sp)
{
    Stack *stack = profile.current;
    charge(stack);
    while (stack->depth && stack->level[stack->depth - 1].sp < sp) {
        --stack->depth;
        ++profile.unwinds;
    }
    if (stack->depth && stack->level[stack->depth - 1].sp == sp)
        --stack->depth;
    profile.start = native_now_ns();
}
void trace_resume(unsigned thread)
{
    profile.current = &profile.threads[thread];
    profile.start = native_now_ns();
}
void trace_pause(uint32_t pc, uint32_t sp)
{
    Stack *s = profile.current;
    charge(s);
    // Tail jump from a guest thunk to an import consumes its return address.
    if (pc >= API_BASE && pc < API_BASE + 16 * MAX_IMPORTS &&
        s->depth && s->level[s->depth - 1].sp == sp)
        --s->depth;
}
void trace_api(unsigned slot, uint64_t ns)
{
    Cost *c = &profile.api[slot];
    c->pc = slot;
    ++c->calls;
    c->ns += ns;
}
static void rank(Cost **top, unsigned n, Cost *c)
{
    if (!c->ns || (top[n-1] && top[n-1]->ns >= c->ns))
        return;
    unsigned i = n - 1;
    while (i && (!top[i-1] || top[i-1]->ns < c->ns)) {
        top[i] = top[i-1];
        --i;
    }
    top[i] = c;
}
static void report(Game *g, uint64_t frame_ns)
{
    Cost *top[24] = {0}, *api[10] = {0};
    uint64_t skin = 0, quaternion = 0, timer = 0;
    uint64_t attributed = 0, group[8] = {0}, sync = 0;
    for (unsigned i = 0; i < 16384; ++i) {
        Cost *c = profile.functions + i;
        attributed += c->ns;
        if (c->pc == FO_SKIN_DEFORM) skin = c->ns;
        if (c->pc == 0x524f60) quaternion = c->ns;
        if (c->pc == 0x574990) timer = c->ns;
        rank(top, 24, c);
    }
    for (unsigned i = 0; i < g->import_count; ++i) {
        Cost *c = profile.api + i;
        if (!c->calls)
            continue;
        rank(api, 10, c);
        unsigned id = g->import_handlers[i];
        if (id < 8)
            group[id] += c->ns;
        const char *name = g->imports[i].name;
        if (strstr(name, "Wait") || strstr(name, "CriticalSection") || !strcmp(name, "Sleep"))
            sync += c->ns;
    }
    fprintf(g->log, "Trace #%u wall=%.2f x86=%.2f self=%.2f unknown=%.2f imports=%.2f "
            "D3D=%.2f input=%.2f threads=%.2f Win32=%.2f CRT=%.2f media=%.2f files=%.2f "
            "syncAPI=%.2f ms functions=%u drops=%u unwinds=%u\n", g->presents, frame_ns/1e6,
            g->sampled_guest_ns/1e6, attributed/1e6, profile.unknown/1e6, g->sampled_import_ns/1e6,
            group[1]/1e6, group[2]/1e6, group[3]/1e6, group[4]/1e6, group[5]/1e6, group[6]/1e6,
            group[7]/1e6, sync/1e6, profile.populated, profile.dropped, profile.unwinds);
    fprintf(g->log, "Guest #%u self_us skin=%.1f matrixQuat=%.1f timer=%.1f active_us",
            g->presents, skin/1e3, quaternion/1e3, timer/1e3);
    for (unsigned i = 0; i < MAX_THREADS; ++i)
        if (profile.threads[i].ns)
            fprintf(g->log, " t%u=%.1f", i, profile.threads[i].ns/1e3);
    fputc('\n', g->log);
    fprintf(g->log, "HotX86 #%u pc:self_us:calls", g->presents);
    for (unsigned i = 0; i < 24 && top[i]; ++i)
        fprintf(g->log, " %08x:%.1f:%u", top[i]->pc, top[i]->ns/1e3, top[i]->calls);
    fprintf(g->log, "\nHotAPI #%u name:us:calls", g->presents);
    for (unsigned i = 0; i < 10 && api[i]; ++i) {
        const Import *imp = &g->imports[api[i]->pc];
        fprintf(g->log, " %s!%s:%.1f:%u", imp->dll, imp->name, api[i]->ns/1e3, api[i]->calls);
    }
    fputc('\n', g->log);
}

typedef struct {
    unsigned frame, skin, count;
    float xyz[9];
} LocalProbe;
static LocalProbe local;

void trace_local(Game *g, const uint8_t *vertices, unsigned count)
{
    if (!count || g->stride != 72)
        return;
    local = (LocalProbe){.frame = g->presents + 1, .skin = g->trace_skin, .count = count};
    for (unsigned i = 0; i < 3; ++i)
        memcpy(local.xyz + i * 3, vertices + (i * (count - 1) / 2) * g->stride, 12);
}

typedef struct {
    LocalProbe mesh;
    unsigned frame, poses, draws, mode;
    float world[3], dots[3], delta, scaled, wall;
    float basis[3][3], turn[3];
    bool neutral, valid, flip, neutral_start;
} Snapshot;
// Axis-angle in the previous local basis, degrees. Ignore scale/shear,
// reflections, gaps and changes of mesh. The observed root is a render
// transform and is not necessarily the rigid body used for contact solving.
static float dot3(const float *a, const float *b)
{
    return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

static bool rigid(const float axes[3][3])
{
    for (unsigned i = 0; i < 3; ++i) {
        float length = dot3(axes[i], axes[i]);
        float cross = dot3(axes[i], axes[(i + 1) % 3]);
        if (!(fabsf(length - 1.f) < .002f && fabsf(cross) < .002f))
            return false;
    }
    const float *a = axes[0], *b = axes[1], *c = axes[2];
    return a[0]*(b[1]*c[2] - b[2]*c[1]) + a[1]*(b[2]*c[0] - b[0]*c[2]) +
           a[2]*(b[0]*c[1] - b[1]*c[0]) > .99f;
}

static bool rotation(const Snapshot *p, Snapshot *s)
{
    if (!p->mesh.skin || p->frame + 1 != s->frame || p->mesh.skin != s->mesh.skin ||
        p->mesh.count != s->mesh.count || !rigid(p->basis) || !rigid(s->basis))
        return false;
    float trace = 0.f, skew[3];
    for (unsigned i = 0; i < 3; ++i) {
        unsigned j = (i + 1) % 3, k = (i + 2) % 3;
        trace += dot3(p->basis[i], s->basis[i]);
        skew[i] = dot3(p->basis[k], s->basis[j]) - dot3(p->basis[j], s->basis[k]);
    }
    float norm = sqrtf(dot3(skew, skew));
    if (norm < 1e-5f && trace < 1.f)
        return false; // ambiguous half turn
    float scale = norm > 1e-5f ? 57.29578f * atan2f(norm, trace - 1.f) / norm : 28.64789f;
    for (unsigned i = 0; i < 3; ++i)
        s->turn[i] = skew[i] * scale;
    return true;
}

static bool reversal(const Snapshot *p, const Snapshot *s)
{
    if (!p->valid || !s->valid)
        return false;
    float a = dot3(p->turn, p->turn), b = dot3(s->turn, s->turn);
    return a >= 100.f && b >= 100.f && dot3(p->turn, s->turn) < -.8f * sqrtf(a*b);
}

// A reversal is defined by two relative rotations (three poses).
// Classify both application time deltas, independently of render duration.
static unsigned step_pair(const Snapshot *p, const Snapshot *s)
{
    if (!p->valid || !s->valid || !isfinite(p->scaled) || !isfinite(s->scaled) ||
        p->scaled <= 0.f || s->scaled <= 0.f)
        return 4;
    return (p->scaled > 50.f ? 2u : 0u) | (s->scaled > 50.f ? 1u : 0u);
}

static void turns(Game *g, const Snapshot *prev, Snapshot *s)
{
    static unsigned valid, missing, flips, neutral, spikes, short_steps, short_flips;
    static float peak;
    static unsigned samples[4], reversed[4], neutral_reversed[4];
    s->valid = rotation(prev, s);
    s->flip = reversal(prev, s);
    unsigned bin = step_pair(prev, s);
    if (bin < 4) {
        ++samples[bin];
        reversed[bin] += s->flip;
        neutral_reversed[bin] += s->flip && s->neutral && prev->neutral && prev->neutral_start;
    }
    s->neutral_start = prev->neutral;
    if (s->valid) {
        ++valid;
        float angle = sqrtf(dot3(s->turn, s->turn));
        if (angle > peak)
            peak = angle;
        spikes += angle >= 15.f;
        flips += s->flip;
        neutral += s->flip && s->neutral && prev->neutral;
        if (s->scaled > 0 && s->scaled <= 50.f) {
            ++short_steps;
            short_flips += s->flip;
        }
    } else if (s->poses || prev->poses) {
        ++missing;
    }
    if (s->frame % 120)
        return;
    if (valid || missing)
        fprintf(g->log, "Turns #%u pairs=%u excluded=%u over15=%u peakDeg=%.2f reversals=%u "
                "neutral=%u scaledLE50=%u shortReversals=%u\n",
                s->frame, valid, missing, spikes, peak, flips, neutral, short_steps, short_flips);
    if (valid) {
        fprintf(g->log, "StepPairs #%u prev/current samples:reversals:neutral", s->frame);
        for (unsigned i = 0; i < 4; ++i) {
            fprintf(g->log, " %c%c=%u:%u:%u", i & 2 ? 'L' : 'S', i & 1 ? 'L' : 'S',
                    samples[i], reversed[i], neutral_reversed[i]);
            samples[i] = reversed[i] = neutral_reversed[i] = 0;
        }
        fputc('\n', g->log);
    }
    valid = missing = flips = neutral = spikes = short_steps = short_flips = 0;
    peak = 0;
}

static void motion(Game *g, uint64_t ns, unsigned posed)
{
    static Snapshot ring[4];
    static unsigned last;
    unsigned f = g->presents;
    Snapshot *s = &ring[f % 4], *prev = &ring[(f - 1) % 4];
    *s = (Snapshot){.frame = f, .poses = posed, .draws = g->presented_draws,
                    .mode = fo_trace_active, .wall = ns / 1e6, .scaled = NAN};
    if (posed && g->pose_frame == f) {
        memcpy(s->world, g->pose_position, sizeof s->world);
        memcpy(s->dots, g->pose_axis_cos, sizeof s->dots);
        memcpy(s->basis, g->pose_axes, sizeof s->basis);
        const FoXboxPad *pad = &g->pose_pad;
        s->neutral = !pad->buttons && pad->lx == 0 && pad->ly == 0 && pad->rx == 0 &&
                     pad->ry == 0 && !pad->left_trigger && !pad->right_trigger;
        s->delta = g->pose_guest_delta * 1000;
        uint32_t app = rd32(0x7016ac);
        if (app && app <= LOW_SIZE - 0x90)
            s->scaled = rdf32(app + 0x88) * 1000;
        if (local.frame == f)
            s->mesh = local;
    }
    turns(g, prev, s);
    bool changed = s->flip || (posed && (s->dots[0] < .965926f || s->dots[1] < .965926f || s->dots[2] < .965926f)) ||
                   (prev->poses && !posed);
    if (!(changed && f - last >= 30) && !(posed && f % 120 == 0))
        return;
    last = f;
    for (unsigned n = 4; n; --n) {
        Snapshot *a = &ring[(f + 1 - n) % 4];
        if (!a->frame)
            continue;
        LocalProbe *m = &a->mesh;
        fprintf(g->log, "Root #%u valid=%u turnDeg=%.2f,%.2f,%.2f reversal=%u neutral=%u\n",
                a->frame, (unsigned)a->valid, a->turn[0], a->turn[1], a->turn[2],
                (unsigned)a->flip, (unsigned)a->neutral);
        fprintf(g->log, "Motion #%u trace=%u wall=%.2f dt=%.2f scaled=%.2f draws=%u poses=%u "
                "world=%.3f,%.3f,%.3f dots=%.4f,%.4f,%.4f mesh=%08x/%u "
                "local=%.3f,%.3f,%.3f/%.3f,%.3f,%.3f/%.3f,%.3f,%.3f\n",
                a->frame, a->mode, a->wall, a->delta, a->scaled, a->draws, a->poses,
                a->world[0], a->world[1], a->world[2], a->dots[0], a->dots[1], a->dots[2],
                m->skin, m->count, m->xyz[0], m->xyz[1], m->xyz[2], m->xyz[3], m->xyz[4],
                m->xyz[5], m->xyz[6], m->xyz[7], m->xyz[8]);
    }
}

static void audit(Game *g)
{
    unsigned tex = 0, buf = 0, prog = 0, surf = 0, bad = 0, refs = 0;
    uint64_t bytes = 0;
    unsigned bound[16] = {0}, vb = 0, ib = 0, vs = 0, ps = 0, decl = 0;
    Surface *rt = d3d_surface_lookup(g, g->color_target, NULL);
    Surface *ds = d3d_surface_lookup(g, g->depth_target, NULL);
    for (unsigned i = 0; i < MAX_TEXTURES; ++i) {
        Texture *t = &g->textures[i];
        if (!t->handle)
            continue;
        ++tex;
        refs += t->refs;
        for (unsigned k = 0; k < t->levels; ++k)
            bytes += surface_bytes(&t->mip[k]);
        for (unsigned k = 0; k < 16; ++k)
            if (t->handle == g->texture_slots[k])
                bound[k] = t->trace_id;
    }
    for (unsigned i = 0; i < MAX_BUFFERS; ++i) {
        Buffer *b = &g->buffers[i];
        if (!b->handle)
            continue;
        ++buf;
        refs += b->refs;
        bytes += b->bytes;
        if (b->handle == g->stream) vb = b->trace_id;
        if (b->handle == g->indices) ib = b->trace_id;
    }
    for (unsigned i = 0; i < MAX_PROGRAMS; ++i) {
        Program *p = &g->programs[i];
        if (!p->handle)
            continue;
        ++prog;
        refs += p->refs;
        bytes += p->bytes;
        if (p->handle == g->vertex_shader) vs = p->trace_id;
        if (p->handle == g->pixel_shader) ps = p->trace_id;
        if (p->handle == g->declaration) decl = p->trace_id;
    }
    for (unsigned i = 0; i < MAX_SURFACES; ++i)
        surf += g->surfaces[i].handle != 0;
    for (unsigned i = 0; i < 16; ++i)
        bad += g->texture_slots[i] && !bound[i];
    bad += (g->stream && !vb) + (g->indices && !ib) + (g->vertex_shader && !vs) +
           (g->pixel_shader && !ps) + (g->declaration && !decl) +
           (g->color_target && !rt) + (g->depth_target && !ds);
    if (bad) {
        fprintf(g->log, "Retired before #%u frame:id:handle:kind", g->presents);
        for (unsigned j = 0; j < 32 && j < g->resource_frees; ++j) {
            unsigned i = (g->resource_frees - 1 - j) % 32;
            fprintf(g->log, " %u:%u:%08x:%u", g->retired[i].frame, g->retired[i].id,
                    g->retired[i].handle, g->retired[i].kind);
        }
        fputc('\n', g->log);
    }
    fprintf(g->log, "Resources #%u serial=%u tex/buf/prog/surf=%u/%u/%u/%u refsTBP=%u "
            "logicalTBP=%llu missing=%u rt=%u:%ux%u/%u ds=%u:%ux%u/%u vb/ib/vs/ps/decl=%u/%u/%u/%u/%u "
            "tex01=%u/%u vp=%u,%u,%u,%u scissor=%u:%d,%d,%d,%d blend=%u/%u/%u "
            "depth=%u/%u/%u stencil=%u mask=%x sampler0=%u/%u/%u/%u\n",
            g->presents, g->next_resource, tex, buf, prog, surf, refs, (unsigned long long)bytes, bad,
            rt ? rt->trace_id : 0, rt ? rt->width : 0, rt ? rt->height : 0, rt ? rt->format : 0,
            ds ? ds->trace_id : 0, ds ? ds->width : 0, ds ? ds->height : 0, ds ? ds->format : 0,
            vb, ib, vs, ps, decl, bound[0], bound[1], g->viewport[0], g->viewport[1],
            g->viewport[2], g->viewport[3], g->raster[D3D_SCISSOR_TEST], g->scissor.left, g->scissor.top,
            g->scissor.right, g->scissor.bottom, g->raster[27], g->raster[19], g->raster[20],
            g->raster[7], g->raster[14], g->raster[23], g->raster[52], g->raster[168],
            g->samplers[0][1], g->samplers[0][2], g->samplers[0][5], g->samplers[0][6]);
}

void trace_frame(Game *g, uint64_t frame_ns, unsigned posed)
{
    static unsigned prev_posed;
    motion(g, frame_ns, posed);
    if (g->sample_cpu || !(g->presents % 30))
        fprintf(g->log, "Work #%u trace=%u draws=%u states=%u alloc=%u/%u switches=%u blocked=%u "
                "setup_ms=%.3f wall_ms=%.2f\n", g->presents, fo_trace_active, g->presented_draws,
                g->state_changes, g->heap.allocations, g->resources.allocations, g->trace_switches,
                g->trace_waits, g->draw_setup_ns/1e6, frame_ns/1e6);
    if (fo_trace_active)
        report(g, frame_ns);
    if (!(g->presents % 120)) {
        // Count all imported calls, also those outside the detailed sample.
        unsigned adds = 0, drops = 0;
        fprintf(g->log, "API window #%u", g->presents);
        for (unsigned i = 0; i < g->import_count; ++i) {
            unsigned count = g->api_counts[i];
            if (!count)
                continue;
            const Import *api = &g->imports[i];
            if (!strcmp(api->name, "AddRef")) adds += count;
            if (!strcmp(api->name, "Release")) drops += count;
            if (count < 4 || !strncmp(api->name, "Get", 3) ||
                strstr(api->name, "StateBlock") || strstr(api->name, "Effect") ||
                strstr(api->name, "Acquire") || strstr(api->name, "Poll") ||
                strstr(api->name, "Reset") || strstr(api->name, "Cooperative") ||
                strstr(api->name, "Reverb") || strstr(api->name, "Wait") ||
                strstr(api->name, "CriticalSection") || strstr(api->name, "Time") ||
                strstr(api->name, "Performance") || strstr(api->name, "Sleep"))
                fprintf(g->log, " %s!%s=%u", api->dll, api->name, count);
            g->api_counts[i] = 0;
        }
        fprintf(g->log, "\nCOM #%u AddRef=%u Release=%u retired=%u\n",
                g->presents, adds, drops, g->resource_frees);
    }
    static unsigned last_transition;
    if (g->presents % 60 == 0 || (g->presents - last_transition >= 15 && !!prev_posed != !!posed)) {
        audit(g);
        last_transition = g->presents;
    }
    prev_posed = posed;
    g->state_changes = g->heap.allocations = g->resources.allocations = 0;
    g->trace_waits = g->trace_switches = 0;
    g->draw_setup_ns = 0;
    fo_trace_active = !g->skip_call_trace && g->presents % 120 == 119;
    if (fo_trace_active)
        memset(&profile, 0, sizeof profile);
}
#endif
