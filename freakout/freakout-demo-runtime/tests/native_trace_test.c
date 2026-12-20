// Build with -DFO_STEAM_GPU_TEST=1 -ffunction-sections -Wl,--gc-sections.
// Synthetic time excludes nested calls, native imports and inactive threads.
#include <assert.h>
#include "../native/source/trace.c"
static uint64_t now;
uint64_t native_now_ns(void) { return now; }
int main(void)
{
    Snapshot a = {.frame=10, .mesh={.skin=1, .count=3}, .basis={{1,0,0},{0,1,0},{0,0,1}}};
    Snapshot b = a, c = a;
    b.frame++; c.frame += 2;
    b.basis[1][1] = b.basis[2][2] = cosf(.35f);
    b.basis[1][2] = sinf(.35f);
    b.basis[2][1] = -sinf(.35f);
    b.valid = rotation(&a, &b);
    c.valid = rotation(&b, &c);
    assert(b.valid && c.valid && fabsf(b.turn[0]-20.0535f)<.001f);
    assert(reversal(&b,&c) && !reversal(&b,&b));
    b.scaled=50; c.scaled=34; assert(step_pair(&b,&c)==0);
    c.scaled=70; assert(step_pair(&b,&c)==1);
    b.scaled=80; assert(step_pair(&b,&c)==3);
    c.scaled=40; assert(step_pair(&b,&c)==2);
    c.scaled=NAN; assert(step_pair(&b,&c)==4);
    c.frame++;
    assert(!rotation(&b,&c));
    c.frame--; c.mesh.skin++;
    assert(!rotation(&b,&c));
    c.mesh.skin--; c.basis[0][0] = -1;
    assert(!rotation(&b,&c));
    trace_resume(0);
    now = 5; fo_trace_call(0x401000, 100);
    now = 12; fo_trace_call(0x402000, 80);
    now = 20; fo_trace_return(80);
    now = 30; trace_pause(API_BASE, 72);
    trace_api(0, 100);
    now = 130; trace_resume(1);
    fo_trace_call(0x403000, 100);
    now = 150; trace_pause(API_BASE, 100);
    now = 200; trace_resume(0);
    now = 213; fo_trace_return(100);
    assert(profile.unknown == 5 && profile.api[0].ns == 100);
    assert(lookup(0x401000)->ns == 30 && lookup(0x402000)->ns == 8);
    assert(lookup(0x403000)->ns == 20);
    assert(!profile.threads[0].depth && !profile.threads[1].depth);
    assert(profile.threads[0].ns == 43 && profile.threads[1].ns == 20);
    assert(!profile.dropped && !profile.unwinds);
    return 0;
}
