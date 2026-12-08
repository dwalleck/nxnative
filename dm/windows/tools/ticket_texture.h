// Only the separately built Ticket diagnostic overlay links this observer.
#ifndef DM_TICKET_TEXTURE_H
#define DM_TICKET_TEXTURE_H
#include <stdint.h>

#define DM_TICKET_EVENTS(X) \
    X(exact_hit) X(fallback_exact_miss) X(snapshot_probe_clean) X(snapshot_probe_unproven) X(snapshot_probe_failed) \
    X(witness_probe_clean) X(witness_probe_unproven) X(witness_probe_failed) X(witness_probe_unavailable) \
    X(seed_ok) X(seed_failed) X(seed_unavailable) X(snapshot_budget) X(snapshot_oom) \
    X(second_pending) X(second_snapshot) X(second_backing_rejected) X(fallback_second_unproven) \
    X(completed_copy) X(completed_clean_reuse) X(completed_snapshot_reuse)
#define DM_TICKET_ENUM(name) DM_TICKET_##name,
enum dm_ticket_event { DM_TICKET_EVENTS(DM_TICKET_ENUM) DM_TICKET_event_count };
#undef DM_TICKET_ENUM

struct dm_ticket_texture {
    uint64_t allocation, address, span, generation;
    uint32_t id, kind, format;
};

// Open before replay threads start. Unset DM_M4_TICKET_SIDECAR is success (disabled).
// A requested path must be new. Failure to create it is an explicit startup error.
int dm_ticket_open(void);
extern int dm_ticket_enabled;
// The route has one native display. Any second display invalidates the remaining capture.
void dm_ticket_window_open(void);
void dm_ticket_present(void); // Only on WSI success; same ordinal as the captured PPMs.
void dm_ticket_note(const struct dm_ticket_texture *, enum dm_ticket_event, uint32_t second_id, uint64_t bytes);
#endif
