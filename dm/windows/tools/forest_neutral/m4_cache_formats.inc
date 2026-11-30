/* Format census over the legacy CA_BACKING one-frame union; no guest reads. */
#define CACHE_FORMAT_COUNTERS(X) \
    X(backing_count) X(hot_vk_bytes) X(actual_vk_bytes) X(guest_span_bytes) X(guest_min_bytes) \
    X(host_payload_bytes) X(reinterpreted_count) X(frame_allocation_conflict_count) X(historical_charge_excess_count)
#define CACHE_FORMAT_ENUM(x) CF_##x,
enum { CACHE_FORMAT_COUNTERS(CACHE_FORMAT_ENUM) CF_COUNTER_COUNT };
#undef CACHE_FORMAT_ENUM

/* Numeric IDs are NVNformat and VkFormat from the pinned nvn.h and vulkan_core.h.
 * Only the selected NVN backing formats and core sampled_block Vk formats fit here.
 * Use shared flush scratch and clear only pairs seen in a context this interval. */
enum {
    CF_NV_FORMATS = NVN_FORMAT_BGRA8_SRGB + 1,
    CF_VK_FORMATS = VK_FORMAT_ASTC_12x12_SRGB_BLOCK + 1,
    CF_PAIR_COUNT = CF_NV_FORMATS * CF_VK_FORMATS,
};
_Static_assert(CF_PAIR_COUNT <= UINT16_MAX, "format pair index too narrow");
struct cache_format_totals { uint64_t v[CF_COUNTER_COUNT]; };
static struct cache_format_totals cache_format_pairs[CF_PAIR_COUNT];
static uint16_t cache_format_touched[CF_PAIR_COUNT];
static struct draw_block cache_format_host_blocks[CF_VK_FORMATS];

static void cache_format_header(void)
{
    fputs("neutral-cache-formats\t1\nformat-fields", cache_format_file);
#define CACHE_FORMAT_FIELD(x) fputs("\t" #x, cache_format_file);
    CACHE_FORMAT_COUNTERS(CACHE_FORMAT_FIELD)
#undef CACHE_FORMAT_FIELD
    fputc('\n', cache_format_file);
}
#undef CACHE_FORMAT_COUNTERS

/* Called immediately before cache_use changes seen/bytes. A hit needs only
 * to track the actual allocation if it differs from the first observation. */
static void cache_format_use(struct dm_m4_draw *d, uint32_t id, const struct draw_image *image)
{
    struct cache_ledger *c = d->cache;
    struct cache_entry *e = &c->entries[id - 1u];
    const uint64_t actual = image->allocation_size;
    if (e->seen == cache_epoch) {
        struct cache_format_member *m = &c->format_members[e->format_member];
        if (actual != m->actual) {
            m->conflicting = 1;
            if (actual > m->actual) m->actual = actual;
        }
        return;
    }
    const struct cache_key *k = &e->key;
    const unsigned host = (unsigned)image->format;
    if (!actual || !image->memory || host >= CF_VK_FORMATS || k->format != image->format ||
        k->width != image->width || k->height != image->height || k->depth != image->depth ||
        k->levels != image->levels || k->layers != image->array_layers || k->cube != image->cube)
        cache_fatal("unknown or inconsistent backing Vulkan image metadata");
    struct draw_block *block = &cache_format_host_blocks[host];
    if (!block->bytes) {
        VkImageAspectFlags aspects = 0;
        const char *step = NULL;
        if (sampled_block(d, image->format, block, &aspects, &step) != VK_SUCCESS ||
            aspects != image->aspects || !block->width || !block->height || !block->bytes)
            cache_fatal("unknown backing Vulkan block geometry");
    }
    if (c->format_count == c->format_capacity) {
        if (c->format_capacity == CACHE_KEY_LIMIT) cache_fatal("format member limit");
        const uint32_t capacity = c->format_capacity ? 2u * c->format_capacity : 256u;
        c->format_members = cache_resize(c->format_members, c->format_capacity * sizeof *c->format_members,
                                         capacity * sizeof *c->format_members);
        c->format_capacity = capacity;
    }
    e->format_member = c->format_count;
    c->format_members[c->format_count++] = (struct cache_format_member){.actual = actual, .id = id};
}

static uint64_t cache_format_mul(uint64_t a, uint64_t b)
{
    if (b && a > UINT64_MAX / b) cache_fatal("format byte product overflow");
    return a * b;
}

static void cache_format_add(uint64_t *sum, uint64_t bytes)
{
    if (bytes > UINT64_MAX - *sum) cache_fatal("format total overflow");
    *sum += bytes;
}

/* One mip across all z slices, before array-layer multiplication. */
static uint64_t cache_format_mip_bytes(uint32_t w, uint32_t h, uint32_t z, struct draw_block block)
{
    const uint64_t columns = 1u + (w - 1u) / block.width;
    const uint64_t rows = 1u + (h - 1u) / block.height;
    return cache_format_mul(columns * block.bytes, rows * z);
}

static struct cache_format_totals cache_format_measure(const struct cache_entry *e,
                                                        const struct cache_format_member *m,
                                                        struct draw_block host)
{
    const struct cache_key *k = &e->key;
    const struct dm_m4_draw_sample_layout *layout = &k->native.layout;
    const nvn_texdesc *desc = &layout->desc;
    const uint32_t base = layout->base_level, layers = image_layer_count(k->layers, k->cube);
    const int volume = desc->target == NVN_TEXTURE_TARGET_3D;
    if ((!volume && desc->target != NVN_TEXTURE_TARGET_2D && desc->target != NVN_TEXTURE_TARGET_2D_ARRAY &&
         desc->target != NVN_TEXTURE_TARGET_CUBEMAP && desc->target != NVN_TEXTURE_TARGET_CUBEMAP_ARRAY) ||
        !desc->width || !desc->height || !k->levels || base >= DRAW_MIPS || base >= desc->levels ||
        k->levels > DRAW_MIPS - base || k->levels > desc->levels - base ||
        k->width != mip_size(desc->width, base) || k->height != mip_size(desc->height, base) ||
        (volume ? (!desc->depth || k->depth != mip_size(desc->depth, base) || layers != 1 || layout->base_layer)
                : k->depth != 0))
        cache_fatal("unknown or inconsistent backing NVN shape");
    int bw, bh;
    const int bpb = nvn_fmt_bpb(desc->format, &bw, &bh);
    if (bpb <= 0 || bw <= 0 || bh <= 0) cache_fatal("unknown backing NVN block geometry");
    const struct draw_block guest = {(uint32_t)bw, (uint32_t)bh, (uint32_t)bpb};
    uint64_t guest_min = 0, host_payload = 0;
    for (uint32_t mip = 0; mip < k->levels; ++mip) {
        const uint32_t w = mip_size(k->width, mip), h = mip_size(k->height, mip), z = mip_size(k->depth, mip);
        const uint64_t source = cache_format_mip_bytes(w, h, z, guest);
        cache_format_add(&guest_min, source);
        cache_format_add(&host_payload, (guest.width == host.width && guest.height == host.height &&
                                         guest.bytes == host.bytes) ? source : cache_format_mip_bytes(w, h, z, host));
    }
    if (guest_min > k->native.layer_bytes) cache_fatal("backing NVN minimum exceeds encoded span");
    if (e->bytes < m->actual) cache_fatal("backing hot charge is below observed allocation");
    return (struct cache_format_totals){.v = {
        [CF_backing_count] = 1,
        [CF_hot_vk_bytes] = e->bytes,
        [CF_actual_vk_bytes] = m->actual,
        [CF_guest_span_bytes] = cache_format_mul(k->native.layer_bytes, layers),
        [CF_guest_min_bytes] = cache_format_mul(guest_min, layers),
        [CF_host_payload_bytes] = cache_format_mul(host_payload, layers),
        [CF_reinterpreted_count] = layout->format != desc->format,
        [CF_frame_allocation_conflict_count] = m->conflicting,
        [CF_historical_charge_excess_count] = e->bytes > m->actual,
    }};
}

static void cache_format_fields(const struct cache_format_totals *row)
{
    for (unsigned i = 0; i < CF_COUNTER_COUNT; ++i) fprintf(cache_format_file, "\t%llu", row->v[i]);
    fputc('\n', cache_format_file);
}

static void cache_format_flush(struct cache_ledger *c, uint64_t present)
{
    unsigned touched = 0;
    for (uint32_t i = 0; i < c->format_count; ++i) {
        const struct cache_format_member *m = &c->format_members[i];
        const struct cache_entry *e = &c->entries[m->id - 1u];
        if (e->seen != cache_epoch || e->format_member != i) cache_fatal("format member epoch or dedup mismatch");
        const unsigned guest = (unsigned)e->key.native.layout.desc.format, host = (unsigned)e->key.format;
        if (guest >= CF_NV_FORMATS || host >= CF_VK_FORMATS || !cache_format_host_blocks[host].bytes)
            cache_fatal("unknown backing format enum");
        const unsigned index = guest * CF_VK_FORMATS + host;
        struct cache_format_totals *pair = &cache_format_pairs[index];
        if (!pair->v[CF_backing_count]) cache_format_touched[touched++] = (uint16_t)index;
        const struct cache_format_totals row = cache_format_measure(e, m, cache_format_host_blocks[host]);
        for (unsigned k = 0; k < CF_COUNTER_COUNT; ++k) cache_format_add(&pair->v[k], row.v[k]);
    }
    struct cache_format_totals total = {0};
    for (unsigned i = 0; i < touched; ++i) {
        const unsigned index = cache_format_touched[i];
        struct cache_format_totals *pair = &cache_format_pairs[index];
        fprintf(cache_format_file, "format\t%llu\t%llu\t%u\t%u", present, c->id,
                index / CF_VK_FORMATS, index % CF_VK_FORMATS);
        cache_format_fields(pair);
        for (unsigned k = 0; k < CF_COUNTER_COUNT; ++k) cache_format_add(&total.v[k], pair->v[k]);
        *pair = (struct cache_format_totals){0};
    }
    const struct cache_used *hot = &c->hot[CA_BACKING][cache_epoch & 3u];
    if (total.v[CF_backing_count] != hot->count || total.v[CF_hot_vk_bytes] != hot->bytes)
        cache_fatal("format totals disagree with CA_BACKING 1-frame hot count or charge");
    fprintf(cache_format_file, "total\t%llu\t%llu", present, c->id);
    cache_format_fields(&total);
    c->format_count = 0;
}
