#ifndef DM_M4_TEXTURE_GPU_EXPOSURE_H
#define DM_M4_TEXTURE_GPU_EXPOSURE_H

#include <stdint.h>

// A nonzero process-wide generation changes across each submission that may
// write imported guest bytes. Zero disables compare elision while a writer is
// in flight or permanently after an uncertain submission. Not a Vulkan fence.
uint64_t dm_texture_gpu_epoch(void);

#endif
