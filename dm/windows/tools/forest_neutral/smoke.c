#define wmain original_smoke
#include "m4_shader_smoke.c"
#undef wmain
#include "m4_phase.h"
/* Standalone Vulkan callers have no guest registration table or staged guest workspace. */
int ledger_identity(uint64_t generation,unsigned tid,uint64_t *tex,uint64_t *reg,uint64_t *pool){(void)generation;(void)tid;(void)tex;(void)reg;(void)pool;return 0;}
const struct dm_m4_draw_sample_upload *ledger_eager_key(const struct dm_m4_draw_sampled_image *src){(void)src;return NULL;}
int wmain(int argc,wchar_t **argv){m4_phase_init();int r=original_smoke(argc,argv);m4_phase_present();return r;}
