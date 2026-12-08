// Per-present phase timing and byte counts; see m4_phase.h for why this exists,
// for the switches and for what DM_M4_TARGET_DIFF=0 does to the work.
#include "m4_phase.h"

#include <windows.h>
#include <stdio.h>

static int enabled;
static int target_diff = 1;
static uint64_t frequency;
static uint64_t ticks[M4_PHASE_SLOTS];
static uint64_t bytes[M4_BYTES_COUNTERS];
static uint64_t sample_images[M4_SAMPLE_IMAGE_EVENTS];
static struct {
    uint64_t seeds, hits, seed_bytes, compare_bytes, flag_bytes, payload_bytes;
} d16;
static uint64_t draws;
static uint64_t presents;
static double gpu_ms;

void m4_phase_init(void) {
    LARGE_INTEGER counter;
    if (QueryPerformanceFrequency(&counter)) frequency = (uint64_t)counter.QuadPart;
    char value[8];
    enabled = GetEnvironmentVariableA("DM_M4_PHASES", value, sizeof value) == 1 && value[0] == '1';
    if (GetEnvironmentVariableA("DM_M4_TARGET_DIFF", value, sizeof value) == 1 && value[0] == '0') target_diff = 0;
}

int m4_phase_on(void) { return enabled; }

int m4_phase_target_diff(void) { return target_diff; }

uint64_t m4_phase_ticks(void) {
    if (!enabled) return 0;
    LARGE_INTEGER counter;
    return QueryPerformanceCounter(&counter) ? (uint64_t)counter.QuadPart : 0;
}

static double milliseconds(uint64_t value) {
    return frequency ? 1000.0 * (double)value / (double)frequency : 0.0;
}

void m4_phase_add(int slot, uint64_t start) {
    if (!enabled || slot < 0 || slot >= M4_PHASE_SLOTS) return;
    ticks[slot] += m4_phase_ticks() - start;
}

void m4_phase_bytes(int counter, uint64_t value) {
    if (!enabled || counter < 0 || counter >= M4_BYTES_COUNTERS) return;
    bytes[counter] += value;
}

void m4_phase_draw(void) {
    if (enabled) ++draws;
}

void m4_phase_sample_image(enum m4_sample_image_event event) {
    if (enabled) ++sample_images[event];
}

void m4_phase_d16_readback(uint64_t plane, uint64_t flags, uint64_t payload) {
    if (!enabled) return;
    if (flags) {
        ++d16.hits;
        d16.compare_bytes += plane;
        d16.flag_bytes += flags;
        d16.payload_bytes += payload;
    } else {
        ++d16.seeds;
        d16.seed_bytes += plane;
    }
}

void m4_phase_gpu(double milliseconds) {
    if (enabled) gpu_ms += milliseconds;
}

void m4_phase_present(void) {
    if (!enabled) return;
    // A frame with no draw still gives the gap between two presents, which is
    // the number the caller compares against present.tsv.
    printf("[m4 phase] present=%llu draws=%llu draw=%.1fms prep=%.1fms record=%.1fms submit=%.1fms wait=%.1fms "
           "gpu=%.1fms readback=%.1fms diff=%.1fms "
           "writeback=%.1fms deswizzle=%.1fms readback_bytes=%llu diff_bytes=%llu writeback_bytes=%llu "
           "deswizzle_bytes=%llu target_diff=%d sample_image_allocated=%llu "
           "sample_image_replaced=%llu sample_image_replacement_avoided=%llu sample_depth_alias_shared=%llu "
           "sample_compared_bytes=%llu sample_reused_bytes=%llu writeback_skipped_bytes=%llu "
           "attachment_validation_skipped_bytes=%llu d16_seeds=%llu d16_hits=%llu "
           "d16_seed_bytes=%llu d16_compare_bytes=%llu d16_flag_bytes=%llu d16_payload_bytes=%llu\n",
           ++presents, draws, milliseconds(ticks[M4_PHASE_DRAW]), milliseconds(ticks[M4_PHASE_PREP]),
           milliseconds(ticks[M4_PHASE_RECORD]), milliseconds(ticks[M4_PHASE_SUBMIT]),
           milliseconds(ticks[M4_PHASE_WAIT]), gpu_ms,
           milliseconds(ticks[M4_PHASE_READBACK]), milliseconds(ticks[M4_PHASE_DIFF]),
           milliseconds(ticks[M4_PHASE_WRITEBACK]), milliseconds(ticks[M4_PHASE_DESWIZZLE]),
           bytes[M4_BYTES_READBACK], bytes[M4_BYTES_DIFF], bytes[M4_BYTES_WRITEBACK],
           bytes[M4_BYTES_DESWIZZLE], target_diff, sample_images[M4_SAMPLE_IMAGE_ALLOCATED],
           sample_images[M4_SAMPLE_IMAGE_REPLACED], sample_images[M4_SAMPLE_IMAGE_REPLACEMENT_AVOIDED],
           sample_images[M4_SAMPLE_DEPTH_ALIAS_SHARED], bytes[M4_BYTES_SAMPLE_COMPARED], bytes[M4_BYTES_SAMPLE_REUSED],
           bytes[M4_BYTES_WRITEBACK_SKIPPED], bytes[M4_BYTES_ATTACHMENT_VALIDATION_SKIPPED],
           d16.seeds, d16.hits, d16.seed_bytes, d16.compare_bytes, d16.flag_bytes, d16.payload_bytes);
    gpu_ms = 0;
    for (int i = 0; i < M4_PHASE_SLOTS; ++i) ticks[i] = 0;
    for (int i = 0; i < M4_BYTES_COUNTERS; ++i) bytes[i] = 0;
    for (int i = 0; i < M4_SAMPLE_IMAGE_EVENTS; ++i) sample_images[i] = 0;
    d16.seeds = d16.hits = d16.seed_bytes = d16.compare_bytes = d16.flag_bytes = d16.payload_bytes = 0;
    draws = 0;
}
