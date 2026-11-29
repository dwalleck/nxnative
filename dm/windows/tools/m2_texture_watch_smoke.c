// Exercise the production VM hooks and observer against native write-watch.
#define main texture_watch_host_main
#include "m2_host.c"
#undef main

#define CHECK(expr) do { \
    if (!(expr)) dm_fail("texture watch smoke line %d: %s", __LINE__, #expr); \
} while (0)

static uint64_t expect_bounds(const void *ptr, size_t len, uint64_t prior,
                              size_t want_first, size_t want_end) {
    size_t first = SIZE_MAX, end = SIZE_MAX;
    const uint64_t next = dm_texture_watch_bounds(ptr, len, prior, &first, &end);
    CHECK(next && next != prior);
    if (first != want_first || end != want_end)
        dm_fail("span=%p len=%zu: got bounds [%zu, %zu), want [%zu, %zu)",
                ptr, len, first, end, want_first, want_end);
    return next;
}

static void expect_clean(const void *ptr, size_t len, uint64_t prior, int want_clean) {
    int clean = !want_clean;
    CHECK(dm_texture_watch(ptr, len, prior, &clean) && clean == want_clean);
}

static void expect_unavailable(const void *ptr, size_t len, uint64_t prior) {
    size_t first = SIZE_MAX, end = SIZE_MAX;
    CHECK(!dm_texture_watch_bounds(ptr, len, prior, &first, &end));
    CHECK(first == 0 && end == len);
}

int main(void) {
    const size_t page = DM_PAGE, bytes = 320 * page;
    unsigned char *mem = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
    CHECK(mem);
    arena = heap = (struct dm_span){(uintptr_t)mem, bytes};
    commit(arena.base, bytes);
    texture_watch_enable(arena.base, bytes);

    const size_t start = page + 13, stop = 260 * page + 31, len = stop - start;
    unsigned char *const span = mem + start;
    uint64_t prior = expect_bounds(span, len, 0, 0, len);

    // Both changes are in the same index blocks as the texture's edges,
    // but just beyond its first and last covering pages.
    protect(mem, page, PAGE_NOACCESS);
    protect(mem, page, PAGE_READWRITE);
    decommit(arena.base + 261 * page, page);
    commit(arena.base + 261 * page, page);
    expect_clean(span, len, prior, 1);
    prior = expect_bounds(span, len, prior, 0, 0);

    // A narrower observation collects a CPU write. Unrelated VM churn must
    // neither erase it nor turn the original span's bounds into a fallback.
    const size_t store = 86 * page;
    mem[store + 9] = 1;
    expect_bounds(mem + store, page, 0, 0, page);
    protect(mem, page, PAGE_READONLY);
    protect(mem, page, PAGE_READWRITE);
    prior = expect_bounds(span, len, prior, store - start, store + page - start);

    // Cover partial index blocks and full interior blocks in one remap.
    // Two neighbors share blocks with the remap but not any remapped page.
    const size_t remap = 63 * page, remap_len = 131 * page;
    const size_t after = remap + remap_len;
    const uint64_t before_token = expect_bounds(mem + remap - page, page, 0, 0, page);
    const uint64_t after_token = expect_bounds(mem + after, page, 0, 0, page);
    const uint64_t inside_token = expect_bounds(mem + store, page, 0, 0, page);
    decommit(arena.base + remap, remap_len);
    expect_unavailable(span, len, prior);
    commit(arena.base + remap, remap_len);
    CHECK(mem[store + 9] == 0);
    // Discard any native hit from the demand-zero fault: the remap itself
    // must invalidate an old proof even with no observed writes.
    CHECK(!ResetWriteWatch(mem + remap, remap_len));
    expect_clean(mem + store, page, inside_token, 0);
    expect_bounds(mem + remap - page, page, before_token, 0, 0);
    expect_bounds(mem + after, page, after_token, 0, 0);
    prior = expect_bounds(span, len, prior, 0, len);
    prior = expect_bounds(span, len, prior, 0, 0);

    // VirtualProtect rounds byte ranges to covering pages. Changes before
    // the first texture byte and after the last still invalidate its proof.
    protect(mem + page, 1, PAGE_NOACCESS);
    expect_unavailable(span, len, prior);
    protect(mem + page, 1, PAGE_READWRITE);
    prior = expect_bounds(span, len, prior, 0, len);
    protect(mem + stop, 1, PAGE_READONLY);
    protect(mem + stop, 1, PAGE_READWRITE);
    expect_clean(span, len, prior, 0);
    prior = expect_bounds(span, len, prior, 0, len);
    expect_bounds(span, len, prior, 0, 0);

    CHECK(VirtualFree(mem, 0, MEM_RELEASE));
    puts("texture watch: unrelated changes preserve proofs; remap and edge protection invalidate");
    return 0;
}
