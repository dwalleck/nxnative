/* Slot-03 diagnostic only. No address, registration metadata, or guest bytes leave this TU. */
#include "../../gfx/nvn/include/nvn.h"

extern const struct dm_m4_draw_sample_upload *ledger_eager_key(const struct dm_m4_draw_sampled_image *src);
extern int ledger_identity(uint64_t table_generation, unsigned tid, uint64_t *texture,
                           uint64_t *registration, uint64_t *storage_pool);
static int sample_layout_equal(const struct dm_m4_draw_sample_layout *, const struct dm_m4_draw_sample_layout *);
static int components_equal(VkComponentMapping, VkComponentMapping);
struct draw_block { uint32_t width, height, bytes; };
static VkResult sampled_block(const struct dm_m4_draw *, VkFormat, struct draw_block *,
                              VkImageAspectFlags *, const char **);
static uint32_t image_layer_count(uint32_t, VkBool32);
static uint32_t mip_size(uint32_t, uint32_t);

// Native is the stock graphics key plus independently verified object lifetimes.
enum { CA_NATIVE, CA_LOGICAL, CA_BACKING, CA_LOGICAL_GEN, CA_TEXTURE };
enum { CP_NO_OBSERVER_PATH, CP_GRAPHICS, CP_COMPUTE, CP_COUNT };
enum {
    CL_TRIM_IMAGE = 1u << 0, CL_TRIM_SLOTS = 1u << 1,
    CL_REKEY_IMAGE = 1u << 2, CL_REKEY_SNAPSHOT = 1u << 3, CL_REKEY_SLOTS = 1u << 4,
    CL_REKEY_SNAPSHOTLESS_CAP = 1u << 5, CL_OTHER = 1u << 6,
    CC_DIFFERENT_REGISTRATION = 1u << 7, CC_EXACT_DIRTY = 1u << 8, CC_ALIAS_DIRTY = 1u << 9,
    CC_EAGER = 1u << 10, CC_UNKEYED = 1u << 11, CC_COLD = 1u << 12,
    CC_EXACT_LIVE = 1u << 13, CC_UNKNOWN = 1u << 14, CC_GENERATION_LIVE = 1u << 15,
    CC_OBSERVER_UNRESOLVED = 1u << 16, CC_GENERATION_PREVIOUS = 1u << 17,
};
enum { CS_NONE, CS_RETAINED, CS_IMAGE_CAP, CS_TOTAL_CAP, CS_ALLOC_FAILED };
#define CACHE_PATH_COUNTERS(X) \
    X(api_success) X(requests) X(checked) X(eager) X(unkeyed) X(identity_unresolved) \
    X(active) X(active_alias) X(retained_verified) X(upload_only) X(created_request) \
    X(active_alias_pending) X(active_alias_verified) X(upload_only_exact_dirty) X(upload_only_alias_dirty) \
    X(exact_dirty) X(alias_dirty) X(snapshotless_refresh) X(unkeyed_request_bytes) X(unresolved_request_bytes) \
    X(uploads_staged) X(vk_create) X(vk_alloc) X(vk_bytes) X(vk_view) X(create_failed_request) \
    X(stock_allocated) X(stock_replaced) X(stock_replacement_avoided) \
    X(exact_loss_last_use_2) X(exact_loss_last_use_4) X(exact_loss_last_use_2_bytes) X(exact_loss_last_use_4_bytes)
#define CACHE_POOL_COUNTERS(X) \
    X(image_begin) X(image_peak) X(image_end) X(snapshot_begin) X(snapshot_peak) X(snapshot_end) \
    X(slots_peak) X(slots_end) X(active_peak) X(trim) X(trim_bytes) X(trim_image) X(trim_slots) \
    X(rekey) X(rekey_image) X(rekey_snapshot) X(rekey_slots) X(rekey_snapshotless_cap) X(rekey_other) \
    X(snapshot_image_cap) X(snapshot_total_cap) X(snapshot_alloc_failed) X(charge_conflict)
#define CACHE_ENUM(x) C_##x,
enum { CACHE_PATH_COUNTERS(CACHE_ENUM) CACHE_PATH_COUNTER_COUNT };
enum { CACHE_POOL_COUNTERS(CACHE_ENUM) CACHE_POOL_COUNTER_COUNT };
#undef CACHE_ENUM

struct cache_key {
    struct draw_sample_key native;
    uint64_t texture, registration, table;
    uint32_t mode, width, height, depth, levels, layers;
    VkFormat format;
    VkBool32 cube;
    VkComponentMapping components;
};
struct cache_entry {
    struct cache_key key;
    uint64_t hash, seen, bytes;
    uint32_t live;
    unsigned loss;
    int created;
    uint32_t format_member; // Index in this epoch's backing-only list.
};
struct cache_used { uint64_t count, bytes; };
struct cache_physical { uint64_t creates, allocations, bytes; };
struct cache_cause {
    unsigned path, mask;
    struct cache_physical physical;
};
struct cache_format_member {
    uint64_t actual;
    uint32_t id;
    unsigned conflicting;
};
struct cache_ledger {
    struct cache_ledger *next;
    uint64_t id;
    unsigned path;
    int detached;
    struct cache_entry *entries;
    uint32_t count, capacity, *buckets, bucket_capacity;
    struct cache_cause *causes;
    uint32_t cause_count, cause_capacity;
    struct cache_format_member *format_members;
    uint32_t format_count, format_capacity;
    struct cache_used hot[CACHE_IDENTITIES][4];
    uint64_t by_path[CP_COUNT][CACHE_PATH_COUNTER_COUNT];
    uint64_t pool[CACHE_POOL_COUNTER_COUNT];
};
struct cache_request {
    uint32_t ids[CACHE_IDENTITIES];
    unsigned facts;
    int eager, metadata, snapshotless_refresh;
};

static FILE *cache_file, *cache_format_file;
static SRWLOCK cache_list_lock = SRWLOCK_INIT;
static struct cache_ledger *cache_contexts;
static uint64_t cache_next_context, cache_epoch = 1;
static int cache_initialized;
// Whole-run exact histories, no sampling or silent saturation. Fail the diagnostic explicitly
// on exhaustion rather than silently relabel known losses cold or emit inexact distinct counts.
static size_t cache_host_bytes;
#define CACHE_HOST_LIMIT ((size_t)384u * 1024u * 1024u)
enum { CACHE_KEY_LIMIT = 1u << 20, CACHE_CAUSE_LIMIT = CP_COUNT * (1u << 18) };

static _Noreturn void cache_fatal(const char *why)
{
    fprintf(stderr, "[neutral-cache-invalid] %s\n", why);
    if (cache_file) {
        fprintf(cache_file, "invalid\t%s\n", why);
        fflush(cache_file);
    }
    if (cache_format_file) {
        fprintf(cache_format_file, "invalid\t%s\n", why);
        fflush(cache_format_file);
    }
    abort();
}

static void *cache_resize(void *old, size_t old_size, size_t size)
{
    if (size > CACHE_HOST_LIMIT - (cache_host_bytes - old_size)) cache_fatal("host ledger byte limit");
    if (!size) {
        free(old);
        cache_host_bytes -= old_size;
        return NULL;
    }
    void *next = realloc(old, size);
    if (!next) cache_fatal("host ledger allocation");
    cache_host_bytes = cache_host_bytes - old_size + size;
    return next;
}

#include "m4_cache_formats.inc"

static void cache_counters(const char *type, uint64_t present, uint64_t id, unsigned path,
                           const uint64_t *values, unsigned count)
{
    fprintf(cache_file, "%s\t%llu\t%llu\t%u", type, present, id, path);
    for (unsigned i = 0; i < count; ++i) fprintf(cache_file, "\t%llu", values[i]);
    fputc('\n', cache_file);
}

static void cache_flush_locked(uint64_t present, uint64_t stamp)
{
    fprintf(cache_file, "present\t%llu\t%llu\n", present, stamp);
    fprintf(cache_format_file, "present\t%llu\t%llu\n", present, stamp);
    struct cache_ledger **link = &cache_contexts;
    unsigned contexts = 0;
    while (*link) {
        struct cache_ledger *c = *link;
        ++contexts;
        cache_counters("pool", present, c->id, (unsigned)c->detached, c->pool, CACHE_POOL_COUNTER_COUNT);
        for (unsigned p = 0; p < CP_COUNT; ++p) {
            const uint64_t *s = c->by_path[p];
            if (s[C_api_success] || s[C_vk_create] || s[C_uploads_staged] || s[C_stock_replacement_avoided])
                cache_counters("path", present, c->id, p, s, CACHE_PATH_COUNTER_COUNT);
        }
        for (uint32_t i = 0; i < c->cause_count; ++i) {
            const struct cache_cause *cause = &c->causes[i];
            fprintf(cache_file, "cause\t%llu\t%llu\t%u\t%u\t%llu\t%llu\t%llu\n",
                    present, c->id, cause->path, cause->mask, cause->physical.creates,
                    cause->physical.allocations, cause->physical.bytes);
        }
        cache_format_flush(c, present);
        for (unsigned a = 0; a < CACHE_IDENTITIES; ++a) {
            if (a == CA_LOGICAL_GEN) continue;
            struct cache_used sum = {0};
            for (unsigned age = 0; age < 4; ++age) {
                if (age < cache_epoch) {
                    const struct cache_used *h = &c->hot[a][(cache_epoch - age) & 3u];
                    sum.count += h->count;
                    sum.bytes += h->bytes;
                }
                if (age == 2) continue;
                fprintf(cache_file, "hot\t%llu\t%llu\t%u\t%u\t%llu\t%llu\n",
                        present, c->id, a, age + 1u, sum.count, sum.bytes);
            }
            c->hot[a][(cache_epoch + 1u) & 3u] = (struct cache_used){0};
        }
        if (c->detached) {
            *link = c->next;
            cache_resize(c->entries, c->capacity * sizeof *c->entries, 0);
            cache_resize(c->buckets, c->bucket_capacity * sizeof *c->buckets, 0);
            cache_resize(c->causes, c->cause_capacity * sizeof *c->causes, 0);
            cache_resize(c->format_members, c->format_capacity * sizeof *c->format_members, 0);
            cache_resize(c, sizeof *c, 0);
        } else {
            link = &c->next;
            const uint64_t images = c->pool[C_image_end], snapshots = c->pool[C_snapshot_end];
            const uint64_t slots = c->pool[C_slots_end];
            memset(c->pool, 0, sizeof c->pool);
            c->pool[C_image_begin] = c->pool[C_image_peak] = c->pool[C_image_end] = images;
            c->pool[C_snapshot_begin] = c->pool[C_snapshot_peak] = c->pool[C_snapshot_end] = snapshots;
            c->pool[C_slots_peak] = c->pool[C_slots_end] = slots;
            memset(c->by_path, 0, sizeof c->by_path);
            c->cause_count = 0;
        }
    }
    fprintf(cache_file, "end\t%llu\t%u\n", present, contexts);
    fprintf(cache_format_file, "end\t%llu\t%u\n", present, contexts);
    if (ferror(cache_file) || fflush(cache_file)) cache_fatal("sidecar write");
    if (ferror(cache_format_file) || fflush(cache_format_file)) cache_fatal("format sidecar write");
    ++cache_epoch;
}

static void cache_initialize(void);

// Replay and neutral_scanout share stock submit_lock. This lock protects the roster
// and file headers against context construction/destruction outside the route boundary.
void neutral_cache_flush(uint64_t present, uint64_t stamp)
{
    AcquireSRWLockExclusive(&cache_list_lock);
    cache_initialize();
    if (cache_file) cache_flush_locked(present, stamp);
    ReleaseSRWLockExclusive(&cache_list_lock);
}

static void cache_close(void)
{
    neutral_cache_flush(0, 0); // A clean-exit tail, not a real present.
}

static void cache_initialize(void)
{
    if (!cache_initialized) {
        cache_initialized = 1;
        const DWORD n = GetEnvironmentVariableW(L"DM_CAPTURE_DIR", NULL, 0);
        if (n) {
            static const wchar_t suffix[] = L"\\neutral-cache.tsv";
            static const wchar_t format_suffix[] = L"\\neutral-cache-formats.tsv";
            const size_t suffix_count = sizeof format_suffix / sizeof format_suffix[0];
            wchar_t *path = malloc(((size_t)n + suffix_count) * sizeof *path);
            if (!path) cache_fatal("capture path allocation");
            if (GetEnvironmentVariableW(L"DM_CAPTURE_DIR", path, n) != n - 1u)
                cache_fatal("capture directory changed");
            memcpy(path + n - 1u, suffix, sizeof suffix);
            if (_wfopen_s(&cache_file, path, L"wb")) cache_fatal("open neutral-cache.tsv in DM_CAPTURE_DIR");
            memcpy(path + n - 1u, format_suffix, sizeof format_suffix);
            if (_wfopen_s(&cache_format_file, path, L"wb")) cache_fatal("open neutral-cache-formats.tsv in DM_CAPTURE_DIR");
            free(path);
            fputs("neutral-cache\t1\npath-fields", cache_file);
#define CACHE_FIELD(x) fputs("\t" #x, cache_file);
            CACHE_PATH_COUNTERS(CACHE_FIELD)
            fputs("\npool-fields", cache_file);
            CACHE_POOL_COUNTERS(CACHE_FIELD)
#undef CACHE_FIELD
            fputc('\n', cache_file);
            cache_format_header();
            if (fflush(cache_file) || fflush(cache_format_file) || atexit(cache_close))
                cache_fatal("initialize cache sidecars");
        }
    }
}

static void cache_attach(struct dm_m4_draw *d)
{
    AcquireSRWLockExclusive(&cache_list_lock);
    cache_initialize();
    if (cache_file) {
        struct cache_ledger *c = cache_resize(NULL, 0, sizeof *c);
        *c = (struct cache_ledger){.next = cache_contexts, .id = ++cache_next_context};
        cache_contexts = d->cache = c;
    }
    ReleaseSRWLockExclusive(&cache_list_lock);
}

static void cache_detach(struct dm_m4_draw *d)
{
    if (!d->cache) return;
    AcquireSRWLockExclusive(&cache_list_lock);
    d->cache->pool[C_image_end] = d->cache->pool[C_snapshot_end] = d->cache->pool[C_slots_end] = 0;
    d->cache->detached = 1;
    d->cache = NULL;
    ReleaseSRWLockExclusive(&cache_list_lock);
}

static uint64_t cache_mix(uint64_t x)
{
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static uint64_t cache_hash(const struct cache_key *k)
{
    const struct draw_sample_key *n = &k->native;
    const nvn_texdesc *s = &n->layout.desc;
    uint64_t h = cache_mix(n->generation ^ n->address ^ ((uint64_t)n->id << 32));
    h ^= cache_mix(k->texture + (k->registration << 1) + (k->table << 2) + k->mode);
    h ^= cache_mix(n->layer_bytes + (n->layer_stride << 1) + ((uint64_t)n->kind << 32));
    h ^= cache_mix(((uint64_t)k->width << 32) | k->height);
    h ^= cache_mix(((uint64_t)k->depth << 32) | k->levels | ((uint64_t)k->layers << 8) | ((uint64_t)k->cube << 31));
    h ^= cache_mix((uint64_t)k->format << 16 | (uint64_t)k->components.r << 12 | (uint64_t)k->components.g << 8 |
                   (uint64_t)k->components.b << 4 | (uint64_t)k->components.a);
    h ^= cache_mix(n->layout.offset + (n->layout.pitch << 1) + ((uint64_t)n->layout.base_level << 24) +
                   ((uint64_t)n->layout.base_layer << 32) + (uint64_t)n->layout.format);
    h ^= cache_mix(((uint64_t)s->width << 32) | (uint32_t)s->height);
    h ^= cache_mix(((uint64_t)s->depth << 32) | (uint32_t)s->format);
    return cache_mix(h);
}

static int cache_key_equal(const struct cache_key *a, const struct cache_key *b)
{
    const struct draw_sample_key *x = &a->native, *y = &b->native;
    return a->mode == b->mode && a->texture == b->texture && a->registration == b->registration &&
           a->table == b->table && x->address == y->address && x->generation == y->generation &&
           x->id == y->id && x->kind == y->kind && x->shadow_writer == y->shadow_writer &&
           x->layer_bytes == y->layer_bytes && x->layer_stride == y->layer_stride &&
           sample_layout_equal(&x->layout, &y->layout) && a->width == b->width && a->height == b->height &&
           a->depth == b->depth && a->levels == b->levels && a->layers == b->layers && a->cube == b->cube &&
           a->format == b->format && components_equal(a->components, b->components);
}

static uint32_t cache_bucket(const struct cache_ledger *c, uint64_t hash)
{
    return (uint32_t)hash & (c->bucket_capacity - 1u);
}

static uint32_t cache_id(struct cache_ledger *c, const struct cache_key *key)
{
    const uint64_t hash = cache_hash(key);
    uint32_t at = 0;
    if (c->bucket_capacity) {
        const uint32_t mask = c->bucket_capacity - 1u;
        for (at = cache_bucket(c, hash); c->buckets[at]; at = (at + 1u) & mask) {
            const struct cache_entry *e = &c->entries[c->buckets[at] - 1u];
            if (e->hash == hash && cache_key_equal(&e->key, key)) return c->buckets[at];
        }
    }
    if (c->count == CACHE_KEY_LIMIT) cache_fatal("distinct identity limit");
    if (c->count == c->capacity) {
        const uint32_t capacity = c->capacity ? c->capacity * 2u : 1024u;
        c->entries = cache_resize(c->entries, c->capacity * sizeof *c->entries, capacity * sizeof *c->entries);
        c->capacity = capacity;
    }
    if (c->count >= c->bucket_capacity / 2u) {
        const uint32_t capacity = c->bucket_capacity ? c->bucket_capacity * 2u : 2048u;
        c->buckets = cache_resize(c->buckets, c->bucket_capacity * sizeof *c->buckets, capacity * sizeof *c->buckets);
        c->bucket_capacity = capacity;
        memset(c->buckets, 0, capacity * sizeof *c->buckets);
        const uint32_t mask = capacity - 1u;
        for (uint32_t i = 0; i < c->count; ++i) {
            uint32_t slot = cache_bucket(c, c->entries[i].hash);
            while (c->buckets[slot]) slot = (slot + 1u) & mask;
            c->buckets[slot] = i + 1u;
        }
        at = cache_bucket(c, hash);
        while (c->buckets[at]) at = (at + 1u) & mask;
    }
    c->entries[c->count] = (struct cache_entry){.key = *key, .hash = hash};
    c->buckets[at] = ++c->count;
    return c->count;
}

static void cache_prepare(struct dm_m4_draw *d, const struct dm_m4_draw_sampled_image *src,
                          const struct draw_sample_key *native, struct cache_request *q)
{
    struct cache_ledger *c = d->cache;
    if (!c) return;
    q->eager = !native->generation;
    const struct dm_m4_draw_sample_upload *u = q->eager ? ledger_eager_key(src) : src->upload;
    if (!u || !u->pool_generation || !u->id || !u->encoded || !u->layer_bytes ||
        u->layer_stride < u->layer_bytes) return;
    q->metadata = 1;
    struct cache_key k = {.native = *native, .width = src->width, .height = src->height, .depth = src->depth,
        .levels = src->level_count, .layers = src->array_layers, .format = src->format, .cube = src->cube,
        .components = src->components, .mode = CA_NATIVE};
    // A coarse descriptor generation alone does not prove storage lifetime.
    uint64_t texture = 0, registration = 0, storage = 0;
    if (!ledger_identity(u->pool_generation, u->id, &texture, &registration, &storage) ||
        !texture || !registration || !storage) return;
    if (!q->eager) {
        k.texture = texture;
        k.registration = registration;
        k.table = storage;
        q->ids[CA_NATIVE] = cache_id(c, &k);
        k.texture = k.registration = k.table = 0;
    }
    k.native = (struct draw_sample_key){.address = (uintptr_t)u->encoded, .generation = storage,
        .layer_bytes = u->layer_bytes, .layer_stride = u->layer_stride, .layout = u->layout};
    k.mode = CA_BACKING;
    q->ids[CA_BACKING] = cache_id(c, &k);
    k.texture = texture;
    k.registration = registration;
    k.mode = CA_LOGICAL;
    q->ids[CA_LOGICAL] = cache_id(c, &k);
    k.mode = CA_LOGICAL_GEN;
    k.table = u->pool_generation;
    q->ids[CA_LOGICAL_GEN] = cache_id(c, &k);
    k = (struct cache_key){.texture = texture, .mode = CA_TEXTURE};
    q->ids[CA_TEXTURE] = cache_id(c, &k);
}

static uint32_t cache_live(const struct cache_ledger *c, uint32_t id)
{
    return id ? c->entries[id - 1u].live : 0u;
}

static uint64_t cache_seen(const struct cache_ledger *c, uint32_t id)
{
    return id ? c->entries[id - 1u].seen : 0;
}

static unsigned cache_cause_mask(struct dm_m4_draw *d, const struct cache_request *q)
{
    struct cache_ledger *c = d->cache;
    unsigned mask = q->facts & (CC_EXACT_DIRTY | CC_ALIAS_DIRTY);
    if (q->eager) mask |= CC_EAGER;
    if (!q->metadata) return mask | CC_UNKEYED;
    if (!q->ids[CA_LOGICAL]) return mask | CC_OBSERVER_UNRESOLVED | (q->eager ? 0u : CC_UNKNOWN);
    const uint32_t logical = cache_live(c, q->ids[CA_LOGICAL]);
    if (cache_live(c, q->ids[CA_BACKING]) > logical) mask |= CC_DIFFERENT_REGISTRATION;
    if (logical > cache_live(c, q->ids[CA_LOGICAL_GEN])) mask |= CC_GENERATION_LIVE;
    if (cache_seen(c, q->ids[CA_LOGICAL]) && !cache_seen(c, q->ids[CA_LOGICAL_GEN]))
        mask |= CC_GENERATION_PREVIOUS;
    const uint32_t id = q->ids[CA_NATIVE];
    if (!id) return mask;
    const struct cache_entry *e = &c->entries[id - 1u];
    if (e->live) return mask | CC_EXACT_LIVE;
    if (e->loss) return mask | e->loss;
    return mask | (e->seen || e->created ? CC_UNKNOWN : CC_COLD);
}

static void cache_use(struct cache_ledger *c, uint32_t id, unsigned mode, uint64_t bytes)
{
    struct cache_entry *e = &c->entries[id - 1u];
    if (e->seen == cache_epoch && bytes == e->bytes) return;
    struct cache_used *now = &c->hot[mode][cache_epoch & 3u];
    if (e->seen && cache_epoch - e->seen < 4u) {
        struct cache_used *old = &c->hot[mode][e->seen & 3u];
        --old->count;
        old->bytes -= e->bytes;
    }
    if (e->seen && bytes != e->bytes) {
        ++c->pool[C_charge_conflict];
        if (bytes < e->bytes) bytes = e->bytes;
    }
    e->seen = cache_epoch;
    e->bytes = bytes;
    ++now->count;
    now->bytes += bytes;
}

static void cache_pool(struct dm_m4_draw *d)
{
    if (!d->cache) return;
    uint64_t *p = d->cache->pool;
    p[C_image_end] = d->sample_image_bytes;
    p[C_snapshot_end] = d->sample_snapshot_bytes;
    p[C_slots_end] = d->sample_slots;
    if (p[C_image_peak] < p[C_image_end]) p[C_image_peak] = p[C_image_end];
    if (p[C_snapshot_peak] < p[C_snapshot_end]) p[C_snapshot_peak] = p[C_snapshot_end];
    if (p[C_slots_peak] < p[C_slots_end]) p[C_slots_peak] = p[C_slots_end];
    if (p[C_active_peak] < d->sample_count) p[C_active_peak] = d->sample_count;
}

static void cache_success(struct dm_m4_draw *d, const struct cache_request *q, const struct draw_sample *s,
                          unsigned how)
{
    struct cache_ledger *c = d->cache;
    if (!c) return;
    uint64_t *p = c->by_path[c->path];
    ++p[C_requests];
    ++p[q->eager ? C_eager : C_checked];
    ++p[how];
    if (q->facts & CC_EXACT_DIRTY) ++p[C_exact_dirty];
    if (q->facts & CC_ALIAS_DIRTY) ++p[C_alias_dirty];
    if (how == C_active_alias) ++p[s->upload ? C_active_alias_pending : C_active_alias_verified];
    if (q->snapshotless_refresh) ++p[C_snapshotless_refresh];
    if (how == C_upload_only) {
        if (q->facts & CC_EXACT_DIRTY) ++p[C_upload_only_exact_dirty];
        if (q->facts & CC_ALIAS_DIRTY) ++p[C_upload_only_alias_dirty];
    }
    if (!q->ids[CA_LOGICAL]) {
        ++p[C_identity_unresolved];
        p[C_unresolved_request_bytes] += s->image.allocation_size;
    }
    if (!q->metadata) {
        ++p[C_unkeyed];
        p[C_unkeyed_request_bytes] += s->image.allocation_size;
    }
    for (unsigned a = 0; a < CACHE_IDENTITIES; ++a) {
        if (!q->ids[a]) continue;
        if (a == CA_LOGICAL_GEN) c->entries[q->ids[a] - 1u].seen = cache_epoch;
        else if (a == CA_BACKING) {
            cache_format_use(d, q->ids[a], &s->image);
            cache_use(c, q->ids[a], a, s->image.allocation_size);
        }
        else cache_use(c, q->ids[a], a, a == CA_TEXTURE ? 0u : s->image.allocation_size);
    }
    cache_pool(d);
}

static void cache_release_sample(struct dm_m4_draw *d, struct draw_sample *s, unsigned loss, int trim)
{
    struct cache_ledger *c = d->cache;
    if (!c) return;
    uint64_t *p = c->pool;
    if (trim) {
        ++p[C_trim];
        p[C_trim_bytes] += s->image.allocation_size;
        if (loss & CL_TRIM_IMAGE) ++p[C_trim_image];
        if (loss & CL_TRIM_SLOTS) ++p[C_trim_slots];
    } else if (s->image.image) {
        ++p[C_rekey];
        if (loss & CL_REKEY_IMAGE) ++p[C_rekey_image];
        if (loss & CL_REKEY_SNAPSHOT) ++p[C_rekey_snapshot];
        if (loss & CL_REKEY_SLOTS) ++p[C_rekey_slots];
        if (loss & CL_REKEY_SNAPSHOTLESS_CAP) ++p[C_rekey_snapshotless_cap];
        if (loss & CL_OTHER) ++p[C_rekey_other];
    }
    for (unsigned a = 0; a < CACHE_IDENTITIES; ++a) {
        if (!s->cache.ids[a]) continue;
        struct cache_entry *e = &c->entries[s->cache.ids[a] - 1u];
        assert(e->live);
        if (!--e->live) e->loss = loss;
    }
    s->cache = (struct cache_sample){0};
}

static void cache_install(struct dm_m4_draw *d, struct draw_sample *s, const struct cache_request *q)
{
    struct cache_ledger *c = d->cache;
    if (!c) return;
    for (unsigned a = 0; a < CACHE_IDENTITIES; ++a) {
        const uint32_t id = q->ids[a];
        if (!id || s->cache.ids[a] == id) continue;
        assert(!s->cache.ids[a]);
        s->cache.ids[a] = id;
        struct cache_entry *e = &c->entries[id - 1u];
        ++e->live;
        e->loss = 0;
    }
}

static uint64_t *cache_path(struct dm_m4_draw *d)
{
    return d->cache ? d->cache->by_path[d->cache->path] : NULL;
}

static struct cache_physical cache_physical(const uint64_t *s)
{
    return s ? (struct cache_physical){s[C_vk_create], s[C_vk_alloc], s[C_vk_bytes]} : (struct cache_physical){0};
}

static int cache_classify(struct dm_m4_draw *d, const struct cache_request *q, struct cache_physical before,
                          unsigned mask, VkResult result)
{
    struct cache_ledger *c = d->cache;
    if (!c) return 0;
    uint64_t *s = c->by_path[c->path];
    struct cache_physical delta = {s[C_vk_create] - before.creates, s[C_vk_alloc] - before.allocations,
        s[C_vk_bytes] - before.bytes};
    if (!delta.creates) return 0;
    if (q->ids[CA_NATIVE]) c->entries[q->ids[CA_NATIVE] - 1u].created = 1;
    if (result != VK_SUCCESS) ++s[C_create_failed_request];
    for (uint32_t i = 0; i <= c->cause_count; ++i) {
        if (i == c->cause_count) {
            if (c->cause_count == c->cause_capacity) {
                uint32_t capacity = c->cause_capacity ? c->cause_capacity * 2u : 16u;
                if (capacity > CACHE_CAUSE_LIMIT) capacity = CACHE_CAUSE_LIMIT;
                if (capacity == c->cause_capacity) cache_fatal("creation cause limit");
                c->causes = cache_resize(c->causes, c->cause_capacity * sizeof *c->causes,
                                        capacity * sizeof *c->causes);
                c->cause_capacity = capacity;
            }
            c->causes[c->cause_count++] = (struct cache_cause){.path = c->path, .mask = mask};
        }
        struct cache_cause *out = &c->causes[i];
        if (out->path != c->path || out->mask != mask) continue;
        out->physical.creates += delta.creates;
        out->physical.allocations += delta.allocations;
        out->physical.bytes += delta.bytes;
        break;
    }
    if (mask & (CC_DIFFERENT_REGISTRATION - 1u)) {
        const uint64_t seen = cache_seen(c, q->ids[CA_NATIVE]);
        if (seen && cache_epoch - seen < 2u) {
            ++s[C_exact_loss_last_use_2];
            s[C_exact_loss_last_use_2_bytes] += delta.bytes;
        }
        if (seen && cache_epoch - seen < 4u) {
            ++s[C_exact_loss_last_use_4];
            s[C_exact_loss_last_use_4_bytes] += delta.bytes;
        }
    }
    return 1;
}
