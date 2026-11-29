#include "m4_texture_gpu_exposure.h"

// Lives in the single draw translation unit, not in a device or replay
// context: two contexts may hold imports of the same guest bytes.
static SRWLOCK gpu_epoch_lock = SRWLOCK_INIT;
static uint64_t gpu_epoch = 1;
static uint64_t gpu_active_writers;

uint64_t dm_texture_gpu_epoch(void)
{
    AcquireSRWLockShared(&gpu_epoch_lock);
    const uint64_t epoch = gpu_active_writers ? 0 : gpu_epoch;
    ReleaseSRWLockShared(&gpu_epoch_lock);
    return epoch;
}

static void texture_gpu_write_begin(void)
{
    AcquireSRWLockExclusive(&gpu_epoch_lock);
    if (gpu_epoch == UINT64_MAX) {
        gpu_epoch = 0; // No generation may be reused.
    } else if (gpu_epoch) {
        ++gpu_epoch;
        ++gpu_active_writers;
    }
    ReleaseSRWLockExclusive(&gpu_epoch_lock);
}

static void texture_gpu_write_end(int completed)
{
    AcquireSRWLockExclusive(&gpu_epoch_lock);
    if (gpu_epoch) {
        --gpu_active_writers;
        // Do not re-enable elision on any outcome that leaves GPU writes
        // uncertain, even if this draw context is later destroyed.
        if (!completed) gpu_epoch = 0;
    }
    ReleaseSRWLockExclusive(&gpu_epoch_lock);
}
