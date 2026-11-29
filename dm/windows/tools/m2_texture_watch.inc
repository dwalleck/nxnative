// Included by m2_host.c; the guest reservation and watcher live until process exit.
#include "m2_texture_watch.h"
#include "m4_texture_gpu_exposure.h"

enum { WATCH_BLOCK_PAGES = 64, WATCH_BASELINES = 1 << 16 };
static SRWLOCK texture_watch_lock = SRWLOCK_INIT;
static struct {
    uintptr_t base;
    size_t size;
    uint64_t seq, global_invalid_through, gpu_epoch;
    uint64_t *page_seq, *block_max;
    uint64_t *vm_page_seq;
    struct texture_watch_vm_node {
        uint64_t latest; // Any change within this node.
        uint64_t full;   // A change covering this node, not pushed to its children.
    } *vm_tree;
    size_t leaf;
    void **hits;
    size_t hit_capacity;
    struct texture_baseline {
        uint64_t seq;
        uintptr_t start;
        size_t len;
    } baselines[WATCH_BASELINES];
} texture_watch;

// Publish the single write-watched reservation after the loader has sealed it.
static void texture_watch_enable(uintptr_t base, size_t size) {
    if (!base || (base | size) % DM_PAGE || size > UINTPTR_MAX - base) return;
    AcquireSRWLockExclusive(&texture_watch_lock);
    texture_watch.base = base;
    texture_watch.size = size;
    ReleaseSRWLockExclusive(&texture_watch_lock);
}

// VM changes can discard native dirty flags without any CPU store. Keep a
// separate history: unlike a dirty page, a remap invalidates the exact proof
// and requires full validation of an intersecting texture.
static void texture_watch_stamp_vm(size_t node, size_t begin, size_t end,
                                   size_t first, size_t limit, uint64_t seq) {
    struct texture_watch_vm_node *vm = &texture_watch.vm_tree[node];
    vm->latest = seq;
    if (first <= begin && end <= limit) {
        vm->full = seq;
    } else if (end - begin == WATCH_BLOCK_PAGES) {
        const size_t from = first > begin ? first : begin;
        const size_t to = limit < end ? limit : end;
        for (size_t i = from; i < to; ++i) texture_watch.vm_page_seq[i] = seq;
    } else {
        const size_t mid = begin + (end - begin) / 2;
        if (first < mid) texture_watch_stamp_vm(2 * node, begin, mid, first, limit, seq);
        if (mid < limit) texture_watch_stamp_vm(2 * node + 1, mid, end, first, limit, seq);
    }
}

static int texture_watch_vm_changed(size_t node, size_t begin, size_t end,
                                    size_t first, size_t limit, uint64_t prior) {
    const struct texture_watch_vm_node *vm = &texture_watch.vm_tree[node];
    if (vm->latest < prior) return 0;
    if (vm->full >= prior || (first <= begin && end <= limit)) return 1;
    if (end - begin == WATCH_BLOCK_PAGES) {
        const size_t from = first > begin ? first : begin;
        const size_t to = limit < end ? limit : end;
        for (size_t i = from; i < to; ++i)
            if (texture_watch.vm_page_seq[i] >= prior) return 1;
        return 0;
    }
    const size_t mid = begin + (end - begin) / 2;
    return (first < mid && texture_watch_vm_changed(2 * node, begin, mid, first, limit, prior)) ||
           (mid < limit && texture_watch_vm_changed(2 * node + 1, mid, end, first, limit, prior));
}

// Called with the watcher locked, after a backing/protection change. Decompose
// the range into complete tree nodes plus at most two partial blocks. Both
// updating and testing for overlap take O(log(blocks) + WATCH_BLOCK_PAGES),
// without pushing full-node stamps down or clearing any history.
static void texture_watch_invalidate(uintptr_t start, size_t len) {
    if (!texture_watch.seq || !len) return; // No prior proof to invalidate.
    if (start < texture_watch.base) {
        const size_t outside = texture_watch.base - start;
        if (len <= outside) return;
        len -= outside;
        start = texture_watch.base;
    }
    const size_t offset = start - texture_watch.base;
    if (offset >= texture_watch.size) return;
    if (len > texture_watch.size - offset) len = texture_watch.size - offset;
    const size_t first = offset / DM_PAGE, limit = (offset + len - 1) / DM_PAGE + 1;
    // A change after observation N can invalidate N, but not N+1. Do not
    // consume sequence numbers (and baseline slots) for unrelated VM churn.
    texture_watch_stamp_vm(1, 0, texture_watch.leaf * WATCH_BLOCK_PAGES,
                           first, limit, texture_watch.seq);
}

static int texture_watch_prepare(size_t pages) {
    if (!texture_watch.page_seq) {
        // Indexing by page keeps the rounded tree and hit-buffer sizes
        // representable even at the largest validated reservation size.
        const size_t total = texture_watch.size / DM_PAGE;
        size_t leaf = 1;
        while (leaf * WATCH_BLOCK_PAGES < total) leaf *= 2;
        // Demand-zero both histories. A large VM change stamps whole nodes;
        // only dirty pages and the edges of VM changes need per-page entries.
        const size_t stamps = 2 * total + 2 * leaf;
        uint64_t *seqs = VirtualAlloc(NULL, stamps * sizeof(*seqs) +
                                      2 * leaf * sizeof(*texture_watch.vm_tree),
                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!seqs) {
            texture_watch.size = 0;
            return 0;
        }
        texture_watch.page_seq = seqs;
        texture_watch.block_max = seqs + total;
        texture_watch.vm_page_seq = texture_watch.block_max + 2 * leaf;
        texture_watch.vm_tree = (struct texture_watch_vm_node *)(seqs + stamps);
        texture_watch.leaf = leaf;
    }
    if (pages <= texture_watch.hit_capacity) return 1;
    size_t capacity = texture_watch.hit_capacity ? texture_watch.hit_capacity : WATCH_BLOCK_PAGES;
    while (capacity < pages) capacity *= 2;
    void **hits = malloc(capacity * sizeof(*hits));
    if (!hits) return 0;
    free(texture_watch.hits);
    texture_watch.hits = hits;
    texture_watch.hit_capacity = capacity;
    return 1;
}

static void texture_watch_stamp(size_t page, uint64_t seq) {
    texture_watch.page_seq[page] = seq;
    // Every new stamp is a new maximum. Hits in the same query only update
    // the shared portion of their ancestor paths once.
    for (size_t n = texture_watch.leaf + page / WATCH_BLOCK_PAGES;
         n && texture_watch.block_max[n] != seq; n /= 2)
        texture_watch.block_max[n] = seq;
}

static int texture_watch_partial_dirty(size_t first, size_t end, uint64_t prior) {
    if (texture_watch.block_max[texture_watch.leaf + first / WATCH_BLOCK_PAGES] > prior) {
        for (size_t i = first; i < end; ++i)
            if (texture_watch.page_seq[i] > prior) return 1;
    }
    return 0;
}

static int texture_watch_dirty(size_t first, size_t end, uint64_t prior) {
    if (texture_watch.block_max[1] <= prior) return 0;
    if (first % WATCH_BLOCK_PAGES) {
        const size_t next = first + WATCH_BLOCK_PAGES - first % WATCH_BLOCK_PAGES;
        const size_t cut = next < end ? next : end;
        if (texture_watch_partial_dirty(first, cut, prior)) return 1;
        first = cut;
    }
    if (first == end) return 0;
    if (end % WATCH_BLOCK_PAGES) {
        const size_t cut = end - end % WATCH_BLOCK_PAGES;
        if (texture_watch_partial_dirty(cut, end, prior)) return 1;
        end = cut;
    }
    // Query the complete blocks in logarithmic time, even for a large texture.
    for (size_t left = texture_watch.leaf + first / WATCH_BLOCK_PAGES,
                right = texture_watch.leaf + end / WATCH_BLOCK_PAGES; left < right;
         left /= 2, right /= 2) {
        if ((left & 1) && texture_watch.block_max[left++] > prior) return 1;
        if ((right & 1) && texture_watch.block_max[--right] > prior) return 1;
    }
    return 0;
}

// Search in address order (or reverse). A fully covered subtree with a
// newer stamp must contain a hit; only the clipped edges can be false
// positives. Thus a search visits O(tree height) nodes and scans at most
// the boundary blocks and the block containing its answer.
static size_t texture_watch_find_page(size_t node, size_t begin, size_t end,
                                      size_t first, size_t limit, uint64_t prior, int last) {
    if (end <= first || limit <= begin || texture_watch.block_max[node] <= prior)
        return limit;
    if (end - begin == WATCH_BLOCK_PAGES) {
        const size_t from = first > begin ? first : begin;
        const size_t to = limit < end ? limit : end;
        if (last) {
            for (size_t i = to; i > from;)
                if (texture_watch.page_seq[--i] > prior) return i;
        } else {
            for (size_t i = from; i < to; ++i)
                if (texture_watch.page_seq[i] > prior) return i;
        }
        return limit;
    }

    const size_t mid = begin + (end - begin) / 2;
    const size_t found = last ? texture_watch_find_page(2 * node + 1, mid, end, first, limit, prior, last)
                              : texture_watch_find_page(2 * node, begin, mid, first, limit, prior, last);
    if (found != limit) return found;
    return last ? texture_watch_find_page(2 * node, begin, mid, first, limit, prior, last)
                : texture_watch_find_page(2 * node + 1, mid, end, first, limit, prior, last);
}

static void texture_watch_dirty_bounds(size_t first, size_t end, size_t offset, size_t len,
                                       uint64_t prior, size_t *dirty_first, size_t *dirty_end) {
    const size_t tree_end = texture_watch.leaf * WATCH_BLOCK_PAGES;
    const size_t lo = texture_watch_find_page(1, 0, tree_end, first, end, prior, 0);
    if (lo == end) {
        *dirty_end = 0;
        return;
    }

    const size_t hi = texture_watch_find_page(1, 0, tree_end, lo, end, prior, 1);
    const size_t begin = lo * DM_PAGE, limit = (hi + 1) * DM_PAGE;
    *dirty_first = begin > offset ? begin - offset : 0;
    *dirty_end = limit < offset + len ? limit - offset : len;
}

static uint64_t texture_watch_observe(const void *ptr, size_t len, uint64_t prior,
                                      int *clean, size_t *dirty_first, size_t *dirty_end) {
    uint64_t result = 0;
    const uintptr_t start = (uintptr_t)ptr;
    AcquireSRWLockExclusive(&texture_watch_lock);
    if (!len || start < texture_watch.base) goto done;
    const size_t offset = start - texture_watch.base;
    if (offset >= texture_watch.size || len > texture_watch.size - offset ||
        texture_watch.seq == UINT64_MAX ||
        !dm_guest_range(ptr, len, 0)) goto done;

    const uint64_t gpu_epoch = dm_texture_gpu_epoch();
    if (gpu_epoch != texture_watch.gpu_epoch) {
        texture_watch.global_invalid_through = texture_watch.seq;
        texture_watch.gpu_epoch = gpu_epoch;
    }
    if (!gpu_epoch) goto done;

    // Even if only part of either edge page belongs to this span, we cannot
    // distinguish its writes from those outside the span on that same page.
    const size_t first = offset / DM_PAGE;
    const size_t end = (offset + len - 1) / DM_PAGE + 1;
    const size_t pages = end - first;
    if (!texture_watch_prepare(pages)) goto done;
    const uint64_t seq = ++texture_watch.seq;
    const uintptr_t query = texture_watch.base + first * DM_PAGE;
    const size_t bytes = pages * DM_PAGE;
    ULONG_PTR count = pages;
    DWORD granularity = 0;
    // Query and reset in one operation so later CPU stores survive the reset.
    // There is space for a hit from every covering page, including the edges.
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)query, bytes, texture_watch.hits,
                      &count, &granularity) || count > pages || granularity != DM_PAGE)
        goto failed_reset;
    for (size_t i = 0; i < count; ++i) {
        const uintptr_t hit = (uintptr_t)texture_watch.hits[i];
        if (hit < query || hit - query >= bytes || hit % DM_PAGE) goto failed_reset;
        const size_t page = (hit - texture_watch.base) / DM_PAGE;
        if (texture_watch.page_seq[page] == seq) goto failed_reset;
        // A reset by another span/renderer must not hide its writes from us.
        texture_watch_stamp(page, seq);
    }
    const uint64_t end_gpu_epoch = dm_texture_gpu_epoch();
    if (end_gpu_epoch != gpu_epoch) {
        texture_watch.gpu_epoch = end_gpu_epoch;
        goto failed_reset;
    }

    const struct texture_baseline *old = &texture_watch.baselines[prior % WATCH_BASELINES];
    if (prior > texture_watch.global_invalid_through && old->seq == prior &&
        old->start == start && old->len == len && (!clean || !count) &&
        (texture_watch.vm_tree[1].latest < prior ||
         !texture_watch_vm_changed(1, 0, texture_watch.leaf * WATCH_BLOCK_PAGES,
                                   first, end, prior))) {
        if (clean) *clean = !texture_watch_dirty(first, end, prior);
        else texture_watch_dirty_bounds(first, end, offset, len, prior, dirty_first, dirty_end);
    }
    // An expired slot cannot prove a match. Keep distinct tokens even when
    // several observers watch the same exact span.
    texture_watch.baselines[seq % WATCH_BASELINES] = (struct texture_baseline){seq, start, len};
    result = seq;
    goto done;

failed_reset:
    // A failed/uncertain reset may already have erased evidence needed by an
    // overlapping observer. No prior baseline can cross this observation.
    texture_watch.global_invalid_through = texture_watch.seq;
done:
    ReleaseSRWLockExclusive(&texture_watch_lock);
    return result;
}

uint64_t dm_texture_watch(const void *ptr, size_t len, uint64_t prior, int *clean) {
    if (!clean) return 0;
    *clean = 0;
    return texture_watch_observe(ptr, len, prior, clean, NULL, NULL);
}

uint64_t dm_texture_watch_bounds(const void *ptr, size_t len, uint64_t prior,
                                 size_t *first, size_t *end) {
    if (first) *first = 0;
    if (end) *end = len;
    if (!first || !end || first == end) return 0;
    return texture_watch_observe(ptr, len, prior, NULL, first, end);
}
