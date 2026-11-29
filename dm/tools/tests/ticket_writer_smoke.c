// Offscreen writer smoke: links the same native writer object as the staged host.
#include "ticket_texture.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--disabled"))
        return dm_ticket_open() && !dm_ticket_enabled ? 0 : 1;
    if (!dm_ticket_open() || !dm_ticket_enabled) {
        fputs("expected a new DM_M4_TICKET_SIDECAR path\n", stderr);
        return 1;
    }
    dm_ticket_window_open();
    if (argc == 2 && !strcmp(argv[1], "--drop-one")) {
        struct dm_ticket_texture tile = {4096, 4096, 4096, 1, 1, 1, 124};
        for (unsigned i = 0; i < 16385; ++i, tile.address += 8192)
            dm_ticket_note(&tile, DM_TICKET_completed_copy, 0, 4096);
        dm_ticket_present();
        dm_ticket_present();
        return 0;
    }
    const struct dm_ticket_texture shadow = {301989888, 4096, 151257088, 17, 41, 1, 124};
    for (unsigned i = 0; i < 85; ++i) {
        dm_ticket_note(&shadow, DM_TICKET_witness_probe_clean, 0, shadow.span);
        dm_ticket_note(&shadow, DM_TICKET_fallback_second_unproven, 42, 0);
        dm_ticket_note(&shadow, DM_TICKET_completed_copy, 0, 301989888);
    }
    dm_ticket_present();
    dm_ticket_note(&shadow, DM_TICKET_completed_clean_reuse, 0, 301989888);
    dm_ticket_present();
    dm_ticket_present(); // Known empty, but only because its seal is present.
    dm_ticket_note(&shadow, DM_TICKET_completed_copy, 0, 301989888); // Not attached to any accepted present.
    return 0;
}
