#include "m4_draw_d16.h"

// Deliberately above 4 MiB. 4 KiB chunks do not align to these rows and
// the last chunk is only 1024 bytes.
enum { D16_WIDTH = 1536, D16_HEIGHT = 1367, D16_ROW_BYTES = 2 * D16_WIDTH, D16_PADDED_PITCH = D16_ROW_BYTES + 8 };

static PFN_vkGetDeviceProcAddr d16_smoke_device_proc;
static PFN_vkCreateBuffer d16_smoke_create_buffer;
static size_t d16_smoke_staging_capacity;
static unsigned d16_smoke_staging_failures;

static VKAPI_ATTR VkResult VKAPI_CALL d16_smoke_fail_staging(VkDevice vk, const VkBufferCreateInfo *ci,
                                                           const VkAllocationCallbacks *alloc, VkBuffer *out)
{
    // Only the shared staging buffer has vertex usage; leave the D16 mirrors alone.
    const int staging = (ci->usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) != 0;
    if (staging && d16_smoke_staging_failures) {
        --d16_smoke_staging_failures;
        return ci->size > d16_smoke_staging_capacity ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkResult r = d16_smoke_create_buffer(vk, ci, alloc, out);
    if (r == VK_SUCCESS && staging) d16_smoke_staging_capacity = (size_t)ci->size;
    return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL d16_smoke_fault_device_proc(VkDevice vk, const char *name)
{
    PFN_vkVoidFunction proc = d16_smoke_device_proc(vk, name);
    if (proc && !strcmp(name, "vkCreateBuffer")) {
        d16_smoke_create_buffer = (PFN_vkCreateBuffer)proc;
        return (PFN_vkVoidFunction)d16_smoke_fail_staging;
    }
    return proc;
}

static void d16_smoke_set(uint8_t *pixels, size_t pitch, VkOffset2D at, uint16_t value)
{
    memcpy(pixels + (size_t)at.y * pitch + (size_t)at.x * sizeof value, &value, sizeof value);
}

static VkResult draw_d16_diff_smoke(const struct dm_m4_device *device,
                                    const struct dm_m4_draw_requirements *requirements, const char **step)
{
    struct dm_m4_draw *draw = NULL;
    struct dm_m4_shader vs = {.stage = VK_SHADER_STAGE_VERTEX_BIT};
    uint8_t *pixels = NULL;
    struct dm_m4_device fault_device = *device;
    d16_smoke_device_proc = device->get_device_proc;
    d16_smoke_staging_capacity = 0;
    d16_smoke_staging_failures = 0;
    fault_device.get_device_proc = d16_smoke_fault_device_proc;
    VkResult result = dm_m4_draw_create(&draw, &fault_device, requirements, step);
    if (result != VK_SUCCESS) goto done;
    *step = "D16 GPU diff backend unavailable";
    if (!m4_draw_d16_stats(draw, NULL, NULL)) {
        result = VK_ERROR_FEATURE_NOT_PRESENT;
        goto done;
    }

    const VkDevice vk = device->device;
    PFN_vkCreateShaderModule make_shader = (PFN_vkCreateShaderModule)device->get_device_proc(vk, "vkCreateShaderModule");
    PFN_vkCreateDescriptorSetLayout make_set = (PFN_vkCreateDescriptorSetLayout)
        device->get_device_proc(vk, "vkCreateDescriptorSetLayout");
    *step = "load D16 smoke dispatch";
    if (!make_shader || !make_set) {
        result = VK_ERROR_INITIALIZATION_FAILED;
        goto done;
    }
    const VkShaderModuleCreateInfo module = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .pCode = position_spv, .codeSize = sizeof position_spv,
    };
    *step = "create D16 smoke vertex shader";
    result = make_shader(vk, &module, NULL, &vs.module);
    if (result != VK_SUCCESS) goto done;
    const VkDescriptorSetLayoutCreateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    *step = "create D16 smoke descriptor set layout";
    result = make_set(vk, &set, NULL, &vs.set_layout);
    if (result != VK_SUCCESS) goto done;

    const size_t max_bytes = (size_t)D16_PADDED_PITCH * D16_HEIGHT;
    pixels = malloc(2 * max_bytes);
    if (!pixels) {
        *step = "allocate D16 smoke pixels and reference";
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto done;
    }
    uint8_t *const expected = pixels + max_bytes;
    float vertices[2][4];
    const VkVertexInputBindingDescription stream = {.stride = sizeof vertices[0]};
    const VkVertexInputAttributeDescription attribute = {.format = VK_FORMAT_R32G32B32A32_SFLOAT};
    const VkPipelineVertexInputStateCreateInfo input = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &stream,
        .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &attribute,
    };
    const VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.f,
    };
    const VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    const VkPipelineDepthStencilStateCreateInfo depth = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_ALWAYS,
        .maxDepthBounds = 1.f,
    };
    struct dm_m4_draw_attachment_writes writes;
    struct dm_m4_draw_info info = {
        .vs = {&vs},
        .pipeline = {.vertex_input = &input, .topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
                     .rasterization = &raster, .multisample = &multisample, .depth_stencil = &depth, .viewport_count = 1},
        .extent = {D16_WIDTH, D16_HEIGHT}, .viewport = {0, 0, D16_WIDTH, D16_HEIGHT, 0.f, 1.f},
        .scissor = {{0, 0}, {D16_WIDTH, D16_HEIGHT}},
        .depth = {.format = VK_FORMAT_D16_UNORM, .width = D16_WIDTH, .height = D16_HEIGHT},
        .instance_count = 1,
    };
    enum { UNCHANGED = 1, EXTERNAL_INPUT = 2, QUERY_ALIAS = 4, NO_ROWS = 8, NO_TOKEN = 16, PADDED = 32,
           FAIL_FLAG_STAGING = 64, FAIL_BASE_STAGING = 128 };
    static const struct {
        const char *name;
        VkOffset2D points[2];
        unsigned count;
        struct dm_m4_draw_rows rows;
        unsigned flags, seeds, hits;
    } cases[] = {
        // The first two stores straddle 4 KiB, yet are in the same texel row.
        {"D16 nonresident CPU comparison and seed", {{511, 257}}, 1, {256, 258}, 0, 1, 0},
        {"D16 resident comparison survives both staging allocation failures", {{512, 257}}, 1, {257, 259},
         FAIL_FLAG_STAGING | FAIL_BASE_STAGING, 0, 1},
        {"D16 resident same-value store reports no writes", {{512, 257}}, 1, {0}, UNCHANGED, 0, 1},
        {"D16 resident sparse stores preserve holes inside the row bounds", {{17, 319}, {1019, 485}}, 2, {318, 487}, 0, 0, 1},
        {"D16 resident store in the partial final chunk", {{1535, 1366}}, 1, {1366, 1367}, 0, 0, 1},
        {"D16 external mutation and mismatched token force CPU comparison", {{512, 257}}, 1, {257, 259}, EXTERNAL_INPUT, 1, 0},
        {"D16 resident diff resumes after reseeding", {{113, 33}}, 1, {32, 34}, 0, 0, 1},
        {"D16 without attachment write output uses CPU download", {{40, 12}}, 1, {0}, NO_ROWS, 0, 0},
        {"D16 CPU draw invalidates the GPU mirror despite a matching image token", {{7, 133}}, 1, {132, 134}, 0, 1, 0},
        {"D16 aliased query forces full CPU download", {{45, 71}}, 1, {0}, QUERY_ALIAS, 0, 0},
        {"D16 without an output token stays on CPU", {{31, 52}}, 1, {52, 54}, NO_TOKEN, 0, 0},
        {"D16 padded target reports texel rows and preserves padding", {{5, 5}, {111, 111}}, 2, {5, 112}, PADDED, 0, 0},
        {"D16 padded resident same-value store stays on CPU", {{111, 111}}, 1, {0}, PADDED | UNCHANGED, 0, 0},
        {"D16 tight target reseeds after padded targets", {{13, 71}}, 1, {70, 72}, 0, 1, 0},
        {"D16 failed flag staging uses CPU comparison when base staging succeeds", {{19, 91}}, 1, {90, 92},
         FAIL_FLAG_STAGING, 0, 0},
    };
    uint64_t sequence = 0, seeds = 0, hits = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        const unsigned flags = cases[i].flags;
        const size_t pitch = flags & PADDED ? D16_PADDED_PITCH : D16_ROW_BYTES;
        const size_t bytes = pitch * D16_HEIGHT;
        info.depth.input_token = info.depth.output_token;
        info.depth.output_token = flags & NO_TOKEN ? 0 : ++sequence;
        if (info.depth.pixels.row_pitch != pitch) {
            info.depth.input_token = 0;
            memset(expected, 0xad, bytes);
            for (int32_t y = 0; y < D16_HEIGHT; ++y)
                for (int32_t x = 0; x < D16_WIDTH; ++x)
                    d16_smoke_set(expected, pitch, (VkOffset2D){x, y}, (uint16_t)(0x4000 + ((97 * x + 19 * y) & 0x3fff)));
            memcpy(pixels, expected, bytes);
        }
        info.depth.pixels = (struct dm_m4_draw_mutable_pixels){pixels, bytes, pitch};
        if (flags & EXTERNAL_INPUT) {
            // Restore a previously drawn sample to nonzero. A stale mirror
            // would see zero both before and after and miss this store.
            info.depth.input_token = ++sequence;
            d16_smoke_set(pixels, pitch, cases[i].points[0], 0xdd91);
            // The adjacent, uncovered row is in the same 4 KiB chunk.
            const VkOffset2D hole = {500, 258};
            d16_smoke_set(pixels, pitch, hole, 0xa4bf);
            d16_smoke_set(expected, pitch, hole, 0xa4bf);
        }
        info.samples_passed = NULL;
        if (flags & QUERY_ALIAS) {
            // Query publication precedes depth download. This word is far
            // outside the dirty rows, but the full copy must restore it.
            uint64_t initial;
            memcpy(&initial, expected, sizeof initial);
            info.samples_passed = (void *)pixels;
            *info.samples_passed = initial;
        }
        info.attachment_writes = flags & NO_ROWS ? NULL : &writes;
        info.vertex_count = cases[i].count;
        info.vertices[0] = (struct dm_m4_draw_span){vertices, cases[i].count * sizeof vertices[0]};
        for (unsigned p = 0; p < cases[i].count; ++p) {
            const VkOffset2D at = cases[i].points[p];
            vertices[p][0] = (2.f * (float)at.x + 1.f) / D16_WIDTH - 1.f;
            vertices[p][1] = (2.f * (float)at.y + 1.f) / D16_HEIGHT - 1.f;
            vertices[p][2] = 0.f;
            vertices[p][3] = 1.f;
        }
        if (flags & FAIL_FLAG_STAGING) {
            // Fill the current capacity exactly with the plane and vertex span.
            // Only the added flags require growth; the base retry restores the old size.
            info.vertex_zero_tail[0] = d16_smoke_staging_capacity - bytes - info.vertices[0].size;
            d16_smoke_staging_failures = flags & FAIL_BASE_STAGING ? 2u : 1u;
        }
        if (flags & FAIL_BASE_STAGING) {
            result = dm_m4_draw_submit(draw, &info, step);
            if (result != VK_ERROR_OUT_OF_HOST_MEMORY || !*step || strcmp(*step, "create draw staging buffer") ||
                d16_smoke_staging_failures || memcmp(pixels, expected, bytes) || !no_attachment_writes(&writes)) {
                *step = "D16 failed base staging returns its error without publishing the draw";
                result = VK_ERROR_UNKNOWN;
                goto done;
            }
            // Reallocate staging without the padding and retry the same resident draw.
            info.vertex_zero_tail[0] = 0;
        }
        result = dm_m4_draw_submit(draw, &info, step);
        info.vertex_zero_tail[0] = 0;
        if (result != VK_SUCCESS) goto done;
        *step = cases[i].name;
        if (d16_smoke_staging_failures) {
            fputs("D16 smoke: missed staging allocation failure\n", stderr);
            result = VK_ERROR_UNKNOWN;
            goto done;
        }
        for (unsigned p = 0; p < cases[i].count; ++p)
            d16_smoke_set(expected, pitch, cases[i].points[p], 0);
        if (memcmp(pixels, expected, bytes)) {
            fputs("D16 smoke: plane contents differ\n", stderr);
            result = VK_ERROR_UNKNOWN;
            goto done;
        }
        if (!(flags & NO_ROWS) && (flags & UNCHANGED ? !no_attachment_writes(&writes) :
            (writes.colors || writes.depth_stencil != VK_IMAGE_ASPECT_DEPTH_BIT ||
             writes.depth_rows.first != cases[i].rows.first || writes.depth_rows.end != cases[i].rows.end))) {
            fprintf(stderr, "D16 smoke: depth aspect %#x, rows [%u, %u)\n",
                    writes.depth_stencil, writes.depth_rows.first, writes.depth_rows.end);
            result = VK_ERROR_UNKNOWN;
            goto done;
        }
        uint64_t next_seeds, next_hits;
        const int available = m4_draw_d16_stats(draw, &next_seeds, &next_hits);
        const int disabled = (flags & (FAIL_FLAG_STAGING | FAIL_BASE_STAGING)) == FAIL_FLAG_STAGING;
        if (available == disabled) {
            fputs("D16 smoke: unexpected comparison availability\n", stderr);
            result = VK_ERROR_UNKNOWN;
            goto done;
        }
        if (next_seeds != seeds + cases[i].seeds || next_hits != hits + cases[i].hits) {
            fprintf(stderr, "D16 smoke: seeds %llu, hits %llu (expected %llu, %llu)\n",
                    next_seeds, next_hits, seeds + cases[i].seeds, hits + cases[i].hits);
            result = VK_ERROR_UNKNOWN;
            goto done;
        }
        seeds = next_seeds;
        hits = next_hits;
    }
    printf("Vulkan D16 depth writes, unchanged draws, and CPU fallbacks passed (seeds=%llu hits=%llu)\n", seeds, hits);
done:
    dm_m4_draw_destroy(draw);
    dm_m4_shader_destroy(device, &vs);
    free(pixels);
    return result;
}

static int run_d16_diff_smoke(void)
{
    struct dm_m4_draw_requirements requirements;
    struct dm_m4_window *window = NULL;
    const char *step = NULL;
    VkResult result = dm_m4_draw_requirements_init(&requirements, 0, NULL, 0, &step);
    if (result == VK_SUCCESS) {
        step = "create Vulkan D16 smoke device";
        result = dm_m4_window_create(&window, L"D16 GPU diff smoke", 320, 180, &requirements.requirements);
    }
    if (result == VK_SUCCESS) result = draw_d16_diff_smoke(dm_m4_window_get_device(window), &requirements, &step);
    if (window) dm_m4_window_destroy(window);
    if (result == VK_SUCCESS) return 0;
    fprintf(stderr, "%s: VkResult %d\n", step, (int)result);
    return 1;
}
