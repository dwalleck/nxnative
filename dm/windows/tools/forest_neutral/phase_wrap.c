#include "neutral.h"
#define m4_phase_present stock_present
#define m4_phase_add stock_add
#define m4_phase_gpu stock_gpu
#include "m4_phase.c"
#undef m4_phase_present
#undef m4_phase_add
#undef m4_phase_gpu
/* Replay and the present boundary are serialized by the stock submit_lock. */
static uint64_t slot_ticks[32], guest_submits, nested[2][M4_PHASE_SLOTS];
static uint64_t scanouts;
static double nested_gpu[2];
static __declspec(thread) unsigned in_compute, in_present;
void m4_phase_gpu(double ms) { stock_gpu(ms); if (in_compute) nested_gpu[0]+=ms; if (in_present) nested_gpu[1]+=ms; }
void neutral_compute(int enter) { if (enter) ++in_compute; else --in_compute; }
void neutral_present(int enter) { if (enter) ++in_present; else --in_present; }
void neutral_submit(void) { if (enabled) ++guest_submits; }
void neutral_add(unsigned slot, uint64_t elapsed) { if (enabled && slot < 32) slot_ticks[slot] += elapsed; }
void m4_phase_add(int slot, uint64_t start) {
    if (!enabled || slot < 0 || slot >= M4_PHASE_SLOTS) return;
    uint64_t elapsed = m4_phase_ticks() - start;
    ticks[slot] += elapsed;
    if (in_compute) nested[0][slot] += elapsed;
    if (in_present) nested[1][slot] += elapsed;
}
void m4_phase_present(void) { stock_present(); }
void neutral_scanout(uint64_t stamp) {
    if (!enabled) return;
    char line[1800]; int n=sprintf_s(line,sizeof line,"[neutral-split] present=%llu stock_next=%llu qpc=%llu frequency=%llu submissions=%llu compute_gpu_ms=%.3f present_gpu_ms=%.3f",++scanouts,presents+1,stamp,frequency,guest_submits,nested_gpu[0],nested_gpu[1]);
    neutral_cache_flush(scanouts,stamp);
    for (unsigned i=0;i<32;++i) n+=sprintf_s(line+n,sizeof(line)-(size_t)n," s%u=%llu",i,slot_ticks[i]);
    for (unsigned j=0;j<2;++j) for (unsigned i=0;i<M4_PHASE_SLOTS;++i) n+=sprintf_s(line+n,sizeof(line)-(size_t)n," %c%u=%llu",j?'p':'c',i,nested[j][i]);
    puts(line); guest_submits=0; memset(slot_ticks,0,sizeof slot_ticks); memset(nested,0,sizeof nested);
    nested_gpu[0]=nested_gpu[1]=0;
}
