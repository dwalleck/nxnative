#ifndef DM_WINDOWS_M4_DRAW_D16_H
#define DM_WINDOWS_M4_DRAW_D16_H

#include <stdint.h>

struct dm_m4_draw;

// Internal replay fixture observation; either counter can be omitted.
int m4_draw_d16_stats(const struct dm_m4_draw *d, uint64_t *seeds, uint64_t *hits);

#endif
