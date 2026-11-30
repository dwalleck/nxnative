#ifndef NEUTRAL_SCOPE_H
#define NEUTRAL_SCOPE_H
#include <stdint.h>
void neutral_add(unsigned slot, uint64_t elapsed);
void neutral_submit(void);
void neutral_compute(int enter);
void neutral_scanout(uint64_t stamp);
void neutral_cache_flush(uint64_t present, uint64_t stamp);
void neutral_present(int enter);
uint64_t m4_phase_ticks(void);
#endif
