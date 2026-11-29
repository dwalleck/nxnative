#ifndef DM_WINDOWS_M2_TEXTURE_WATCH_H
#define DM_WINDOWS_M2_TEXTURE_WATCH_H

#include <stddef.h>
#include <stdint.h>

// Observe a readable guest byte span before comparing or copying its backing.
// The returned sequence is a new baseline for this exact ptr/len, or 0 if
// unavailable. Pass the sequence paired with the retained snapshot as prior
// (initially 0). *clean is 1 only if that span is proven unchanged since prior;
// otherwise compare/copy as usual. Lost history, possible direct GPU writes
// and backing/protection changes or CPU stores on any covering page prevent
// a clean proof. Changes solely to other pages do not invalidate this span.
// This is not a fence for writers racing the caller's use of the backing.
uint64_t dm_texture_watch(const void *ptr, size_t len, uint64_t prior, int *clean);

// Like dm_texture_watch, but reports a relative half-open byte envelope of all
// covering pages possibly written since prior, clipped to [0, len]. With a
// nonempty span, [0, 0) proves unchanged and [0, len) is the fallback when no
// exact baseline can be used (including a zero return). first and end must
// point to distinct size_t outputs.
uint64_t dm_texture_watch_bounds(const void *ptr, size_t len, uint64_t prior,
                                 size_t *first, size_t *end);

#endif
