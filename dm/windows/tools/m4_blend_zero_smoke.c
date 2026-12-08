// Applies dm_m4_shader_guard_blend_zero to one SPIR-V file and checks what
// the loader relies on. No Vulkan device and no game data.
//   m4_blend_zero_smoke in.spv out.spv guarded|unchanged
#define VK_NO_PROTOTYPES
#include "m4_shader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { fprintf(stderr, "m4_blend_zero_smoke: failed: %s\n", #condition); return 1; } \
} while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 4);
    const int expect_guard = !strcmp(argv[3], "guarded");
    CHECK(expect_guard || !strcmp(argv[3], "unchanged"));
    FILE *in = fopen(argv[1], "rb");
    CHECK(in);
    CHECK(!fseek(in, 0, SEEK_END));
    const long bytes = ftell(in);
    CHECK(bytes >= 20 && bytes % 4 == 0 && !fseek(in, 0, SEEK_SET));
    const size_t words = (size_t)bytes / 4;
    uint32_t *code = malloc((size_t)bytes);
    CHECK(code && fread(code, 4, words, in) == words);
    fclose(in);

    const size_t need = dm_m4_shader_guard_blend_zero(code, words, NULL, 0);
    CHECK(need);
    CHECK(expect_guard ? need > words : need == words);
    uint32_t *out = malloc((need + 1) * sizeof *out);
    CHECK(out);
    out[need] = UINT32_C(0xfeedface);
    if (need != words) {
        // A span that is too small is measured, not written past.
        CHECK(dm_m4_shader_guard_blend_zero(code, words, out, need - 1) == need);
        CHECK(dm_m4_shader_guard_blend_zero(code, words, out, need) == need);
        CHECK(out[need] == UINT32_C(0xfeedface));
        CHECK(out[3] > code[3]);
        // The guard is added once.
        CHECK(dm_m4_shader_guard_blend_zero(out, need, NULL, 0) == need);
    } else {
        memcpy(out, code, words * sizeof *out);
    }
    // An instruction with no length is refused.
    const uint32_t first = code[5];
    code[5] &= 0xffffu;
    CHECK(!dm_m4_shader_guard_blend_zero(code, words, NULL, 0));
    code[5] = first;
    FILE *file = fopen(argv[2], "wb");
    CHECK(file && fwrite(out, 4, need, file) == need && !fclose(file));
    free(out);
    free(code);
    return 0;
}
