#include "ticket_texture.h"
#include "ticket_identity.h" // Generated from the pinned source and the overlay implementation.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <stdio.h>
#include <sys/stat.h>

// Only the diagnostic executable contains these counters. Replay and presents
// use the display lock, but different replay contexts can run concurrently.
int dm_ticket_enabled;
static SRWLOCK lock = SRWLOCK_INIT;
static FILE *output;
static uint64_t last_present, dropped;
static int window_seen, ambiguous;
#define DM_TICKET_NAME(name) #name,
static const char *const names[] = { DM_TICKET_EVENTS(DM_TICKET_NAME) };
#undef DM_TICKET_NAME

enum { GROUPS = 16384 };
struct group {
    struct dm_ticket_texture key;
    uint32_t second_id;
    enum dm_ticket_event event;
    uint64_t count, bytes;
};
static struct group groups[GROUPS];
static unsigned used[GROUPS], group_count;

int dm_ticket_open(void)
{
    wchar_t path[32768];
    const DWORD length = GetEnvironmentVariableW(L"DM_M4_TICKET_SIDECAR", path, ARRAYSIZE(path));
    if (!length) return 1;
    if (length >= ARRAYSIZE(path)) return 0;
    int fd;
    if (_wsopen_s(&fd, path, _O_NOINHERIT | _O_BINARY | _O_CREAT | _O_EXCL | _O_WRONLY,
                  _SH_DENYWR, _S_IREAD | _S_IWRITE)) return 0;
    output = _wfdopen(fd, L"wb");
    if (!output) { _close(fd); return 0; }
    if (fputs("TICKET_TEXTURE\t1\t" DM_TICKET_IDENTITY "\n", output) < 0 || fflush(output)) {
        fclose(output);
        output = NULL;
        return 0;
    }
    dm_ticket_enabled = 1;
    return 1;
}

void dm_ticket_window_open(void)
{
    if (!dm_ticket_enabled) return;
    AcquireSRWLockExclusive(&lock);
    if (window_seen) ambiguous = 1;
    window_seen = 1;
    ReleaseSRWLockExclusive(&lock);
}

static uint64_t mix(uint64_t h, uint64_t n)
{
    return (h ^ (n ^ (n >> 32))) * UINT64_C(0x100000001b3);
}

void dm_ticket_note(const struct dm_ticket_texture *key, enum dm_ticket_event event,
                    uint32_t second_id, uint64_t bytes)
{
    AcquireSRWLockExclusive(&lock);
    if (!output || ambiguous) goto done;
    uint64_t h = mix(key->address >> 12, key->address & 4095u);
    h = mix(mix(mix(mix(h, key->span), key->generation), key->id), key->allocation);
    h = mix(mix(mix(mix(h, key->kind), key->format), second_id), (unsigned)event);
    unsigned i = (unsigned)(h >> 32) & (GROUPS - 1);
    for (unsigned probes = 0; probes < GROUPS; ++probes, i = (i + 1) & (GROUPS - 1)) {
        struct group *row = groups + i;
        if (!row->count) {
            *row = (struct group){*key, second_id, event, 1, bytes};
            used[group_count++] = i;
            goto done;
        }
        const struct dm_ticket_texture *k = &row->key;
        if (k->address != key->address || k->span != key->span || k->generation != key->generation ||
            k->id != key->id || k->allocation != key->allocation || k->kind != key->kind || k->format != key->format ||
            row->second_id != second_id || row->event != event) continue;
        if (row->count == UINT64_MAX || bytes > UINT64_MAX - row->bytes) break;
        ++row->count;
        row->bytes += bytes;
        goto done;
    }
    if (dropped != UINT64_MAX) ++dropped;
done:
    ReleaseSRWLockExclusive(&lock);
}

void dm_ticket_present(void)
{
    if (!dm_ticket_enabled) return;
    AcquireSRWLockExclusive(&lock);
    if (!output) goto done;
    const uint64_t present = ++last_present;
    uint64_t digest = UINT64_C(0xcbf29ce484222325);
    int ok = 1;
    for (unsigned i = 0; i < group_count; ++i) {
        struct group *row = groups + used[i];
        const struct dm_ticket_texture *key = &row->key;
        char buf[256];
        const int len = snprintf(buf, sizeof buf, "R\t%llu\t%llu\t%llu\t%llu\t%llu\t%u\t%u\t%u\t%u\t%s\t%llu\t%llu\n",
                                 present, key->allocation, key->address, key->span, key->generation, key->id,
                                 key->kind, key->format, row->second_id, names[row->event], row->count, row->bytes);
        row->count = 0;
        if (len < 0 || (size_t)len >= sizeof buf || fwrite(buf, 1, (size_t)len, output) != (size_t)len) {
            ok = 0;
            break;
        }
        for (int j = 0; j < len; ++j) digest = mix(digest, (unsigned char)buf[j]);
    }
    // Seal and flush each accepted present. The route supervisor may stop the
    // process without an orderly C exit; unpresented work must not be counted.
    if (!ok || fprintf(output, "P\t%llu\t%u\t%llu\t%u\t%016llx\n", present, group_count, dropped,
                       (unsigned)(ambiguous || !window_seen), digest) < 0 || fflush(output)) {
        fclose(output);
        output = NULL; // A missing or partial seal is never treated as a zero.
    }
    group_count = 0;
    dropped = 0;
done:
    ReleaseSRWLockExclusive(&lock);
}
