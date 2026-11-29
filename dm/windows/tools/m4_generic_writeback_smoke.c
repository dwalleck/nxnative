// Build with build_generic_writeback_smoke.cmd; uses real Vulkan and the host write watcher.
#ifdef M4_GENERIC_WRITEBACK_SMOKE_HOST
#define main embedded_host_main
#include "m2_host.c"
#undef main

void generic_smoke_watch(void *base, size_t size);
void generic_smoke_watch(void *base, size_t size)
{
    arena = heap = (struct dm_span){(uintptr_t)base, size};
    texture_watch_enable(arena.base, arena.size);
}
#else
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "m2_texture_watch.h"
#include "m4_guest_resources.h"
#include "m4_phase.h"
#include "../../gfx/tex/nvn_deswizzle.h"

#define OP(words, opcode) (((words) << 16u) | (opcode))
#include "m4_position_smoke_spv.inc"
// An opaque red fragment; the pipeline masks every component except red.
static const uint32_t red_spv[] = {
    0x07230203, 0x00010000, 0, 12, 0,
    OP(2, 17), 1, OP(3, 14), 0, 1,
    OP(6, 15), 4, 1, 0x6e69616d, 0, 2, OP(3, 16), 1, 7,
    OP(4, 71), 2, 30, 0,
    OP(2, 19), 3, OP(3, 33), 4, 3,
    OP(3, 22), 5, 32, OP(4, 23), 6, 5, 4, OP(4, 32), 7, 3, 6,
    OP(4, 43), 5, 8, 0x3f800000, OP(4, 43), 5, 9, 0,
    OP(7, 44), 6, 11, 8, 9, 9, 8,             // vec4(1, 0, 0, 1)
    OP(4, 59), 7, 2, 3,
    OP(5, 54), 3, 1, 0, 4, OP(2, 248), 10,
    OP(3, 62), 2, 11, OP(1, 253), OP(1, 56),
};
#undef OP

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "generic writeback line %d: %s\n", __LINE__, #expr); exit(EXIT_FAILURE); \
} } while (0)

static void success(VkResult result, const char *step)
{
    if (result == VK_SUCCESS) return;
    fprintf(stderr, "%s: VkResult %d\n", step ? step : "generic writeback", (int)result);
    exit(EXIT_FAILURE);
}

void generic_smoke_watch(void *base, size_t size);

enum { WIDTH = 1025, HEIGHT = 1025, PAGE = 4096 };
struct backing {
    uint8_t *bytes;
    size_t size;
};

static void *storage(const void *context, const struct dm_m4_draw_texture *tex, nvn_texlayout *layout, int write)
{
    const struct backing *b = context;
    (void)write;
    nvn_tex_layout(&tex->desc, layout);
    CHECK(tex->pool == b && tex->offset >= 0 && (uint64_t)tex->offset <= b->size &&
          layout->size <= b->size - (size_t)tex->offset);
    return b->bytes + tex->offset;
}

static size_t encoded_at(const nvn_texdesc *d, unsigned byte, unsigned row)
{
    unsigned th, td;
    nvn_tex_level_tiles(d, 0, &th, &td);
    return (size_t)nvn_bl_offset(byte, row, 0, nvn_tex_level_gobs(d, 0) * 64, HEIGHT, th, td, nvn_gob_order(d));
}

static void store32(uint8_t *p, uint32_t value) { memcpy(p, &value, sizeof value); }

static PFN_vkGetDeviceProcAddr device_proc;
static PFN_vkCmdCopyBufferToImage copy_to_image;
static VkImageAspectFlags uploads;

static VKAPI_ATTR void VKAPI_CALL count_upload(VkCommandBuffer cmd, VkBuffer src, VkImage dst,
                                                VkImageLayout layout, uint32_t count, const VkBufferImageCopy *copies)
{
    for (uint32_t i = 0; i < count; ++i) uploads |= copies[i].imageSubresource.aspectMask;
    copy_to_image(cmd, src, dst, layout, count, copies);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL count_device_proc(VkDevice device, const char *name)
{
    const PFN_vkVoidFunction proc = device_proc(device, name);
    if (proc && !strcmp(name, "vkCmdCopyBufferToImage")) {
        copy_to_image = (PFN_vkCmdCopyBufferToImage)proc;
        return (PFN_vkVoidFunction)count_upload;
    }
    return proc;
}

static void stage(struct dm_m4_guest_resources *ws, const struct dm_m4_draw_state *state,
                  const struct dm_m4_draw_resolver *resolve, struct dm_m4_draw_info *info)
{
    const char *error = dm_m4_guest_resources_prepare(ws, state, resolve, info);
    if (error) fprintf(stderr, "%s\n", error);
    CHECK(!error);
}

static void handoff(struct dm_m4_guest_resources *ws, const struct dm_m4_draw_attachment_writes *writes)
{
    const char *error = dm_m4_guest_resources_writeback(ws, writes);
    if (error) fprintf(stderr, "%s\n", error);
    CHECK(!error);
}

int main(void)
{
    CHECK(SetEnvironmentVariableA("DM_M4_TARGET_DIFF", "1"));
    m4_phase_init();
    struct dm_m4_draw_requirements requirements;
    const char *step = NULL;
    VkResult result = dm_m4_draw_requirements_init(&requirements, 0, NULL, 0, &step);
    success(result, step);
    struct dm_m4_window *window = NULL;
    success(dm_m4_window_create(&window, L"Generic attachment writeback smoke", 320, 180,
                                &requirements.requirements), "create Vulkan window");
    const struct dm_m4_device *device = dm_m4_window_get_device(window);
    const VkDevice vk = device->device;
    device_proc = device->get_device_proc;
    struct dm_m4_device observed = *device;
    observed.get_device_proc = count_device_proc;
    struct dm_m4_draw *draw = NULL;
    result = dm_m4_draw_create(&draw, &observed, &requirements, &step);
    success(result, step);

    PFN_vkCreateShaderModule make_shader = (PFN_vkCreateShaderModule)device_proc(vk, "vkCreateShaderModule");
    PFN_vkCreateDescriptorSetLayout make_set = (PFN_vkCreateDescriptorSetLayout)
        device_proc(vk, "vkCreateDescriptorSetLayout");
    PFN_vkGetPhysicalDeviceFormatProperties get_format = (PFN_vkGetPhysicalDeviceFormatProperties)
        device->get_instance_proc(device->instance, "vkGetPhysicalDeviceFormatProperties");
    CHECK(make_shader && make_set && get_format);
    VkFormatProperties formats;
    get_format(device->physical, VK_FORMAT_D24_UNORM_S8_UINT, &formats);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    const int z24 = (formats.optimalTilingFeatures & needed) == needed;

    struct dm_m4_shader vs = {.stage = VK_SHADER_STAGE_VERTEX_BIT};
    struct dm_m4_shader ps = {.stage = VK_SHADER_STAGE_FRAGMENT_BIT, .set = 1, .frag_write_mask = 15};
    VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pCode = position_spv, .codeSize = sizeof position_spv};
    success(make_shader(vk, &module, NULL, &vs.module), "create vertex shader");
    module.pCode = red_spv;
    module.codeSize = sizeof red_spv;
    success(make_shader(vk, &module, NULL, &ps.module), "create fragment shader");
    const VkDescriptorSetLayoutCreateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    success(make_set(vk, &set, NULL, &vs.set_layout), "create vertex descriptor set");
    success(make_set(vk, &set, NULL, &ps.set_layout), "create fragment descriptor set");

    struct backing backing;
    struct dm_m4_draw_state state = {.color_count = 1};
    state.colors[0] = (struct dm_m4_draw_texture){.pool = &backing, .desc = {
        .target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGB10A2,
        .width = WIDTH, .height = HEIGHT, .depth = 1, .levels = 2, .gob_order = 1,
    }};
    state.depth = state.colors[0];
    state.depth.desc.format = z24 ? NVN_FORMAT_DEPTH24_STENCIL8 : NVN_FORMAT_DEPTH32F_STENCIL8;
    state.depth.desc.gob_order = 0;
    nvn_texlayout color_layout, depth_layout;
    nvn_tex_layout(&state.colors[0].desc, &color_layout);
    nvn_tex_layout(&state.depth.desc, &depth_layout);
    const size_t depth_at = (color_layout.size + PAGE - 1) & ~(size_t)(PAGE - 1);
    state.depth.offset = (int64_t)depth_at;
    backing.size = (depth_at + depth_layout.size + PAGE - 1) & ~(size_t)(PAGE - 1);
    backing.bytes = VirtualAlloc(NULL, backing.size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    uint8_t *expected = malloc(backing.size);
    CHECK(backing.bytes && expected);
    generic_smoke_watch(backing.bytes, backing.size);
    uint8_t *depth = backing.bytes + depth_at;
    memset(backing.bytes, 0xa5, backing.size);
    if (!z24) {
        for (unsigned y = 0; y < HEIGHT; ++y)
            for (unsigned x = 0; x < WIDTH; ++x)
                store32(depth + encoded_at(&state.depth.desc, x * 8, y), 0x3f800000u);
    }
    memcpy(expected, backing.bytes, backing.size);

    const VkVertexInputBindingDescription stream = {.stride = 4 * sizeof(float)};
    const VkVertexInputAttributeDescription attribute = {.format = VK_FORMAT_R32G32B32A32_SFLOAT};
    const VkPipelineVertexInputStateCreateInfo input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &stream,
        .vertexAttributeDescriptionCount = 1, .pVertexAttributeDescriptions = &attribute};
    const VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .lineWidth = 1.f};
    const VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo zs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_ALWAYS,
        .stencilTestEnable = VK_TRUE, .maxDepthBounds = 1.f,
        .front = {.passOp = VK_STENCIL_OP_REPLACE, .compareOp = VK_COMPARE_OP_ALWAYS, .writeMask = 0x0f, .reference = 0x5b}};
    zs.back = zs.front;
    const VkPipelineColorBlendAttachmentState mask = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT};
    const VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &mask};
    static const unsigned points[][2] = {{WIDTH - 1, HEIGHT - 1}, {13, 8}};
    float vertices[2][4];
    size_t color_pos[2], stencil_pos[2];
    for (unsigned p = 0; p < 2; ++p) {
        const unsigned x = points[p][0], y = points[p][1];
        vertices[p][0] = (2.f * (float)x + 1.f) / WIDTH - 1.f;
        vertices[p][1] = (2.f * (float)y + 1.f) / HEIGHT - 1.f;
        vertices[p][2] = 0.f;
        vertices[p][3] = 1.f;
        color_pos[p] = encoded_at(&state.colors[0].desc, x * 4, y);
        const size_t z = depth_at + encoded_at(&state.depth.desc, x * depth_layout.bpb, y);
        stencil_pos[p] = z + (z24 ? 0u : 4u);
        store32(expected + color_pos[p], 0xa5a5a7ffu);
        memset(expected + z + (z24 ? 1u : 0u), 0, z24 ? 3u : 4u);
        expected[stencil_pos[p]] = 0xab;
    }
    CHECK(color_pos[0] / PAGE != color_pos[1] / PAGE);
    const size_t padding = encoded_at(&state.colors[0].desc, WIDTH * 4, HEIGHT - 1);
    struct dm_m4_draw_attachment_writes writes;
    struct dm_m4_draw_info info = {
        .vs = {&vs}, .ps = {&ps}, .pipeline = {.vertex_input = &input, .topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
            .rasterization = &raster, .multisample = &ms, .depth_stencil = &zs, .blend = &blend, .viewport_count = 1},
        .extent = {WIDTH, HEIGHT}, .viewport = {0, 0, WIDTH, HEIGHT, 0.f, 1.f}, .scissor = {{0, 0}, {WIDTH, HEIGHT}},
        .instance_count = 1, .vertex_count = 2, .vertices = {{vertices, sizeof vertices}}, .attachment_writes = &writes,
    };
    const struct dm_m4_draw_resolver resolve = {.context = &backing, .texture_storage = storage};
    struct dm_m4_guest_resources ws = {0};
    const VkImageAspectFlags zs_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    uint64_t color_token = 0, zs_token = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (i == 2) {
            // A writer after the preceding handoff must invalidate both proofs.
            store32(backing.bytes + color_pos[0], 0x82745678u);
            backing.bytes[stencil_pos[0]] = 0xc1;
            store32(expected + color_pos[0], 0x827457ffu);
            expected[stencil_pos[0]] = 0xcb;
        }
        stage(&ws, &state, &resolve, &info);
        CHECK(info.colors[0].input_token == (i == 1 ? color_token : 0));
        CHECK(info.depth.input_token == (i & 1u ? zs_token : 0));
        color_token = info.colors[0].output_token;
        zs_token = info.depth.output_token;
        CHECK(color_token && zs_token);
        uploads = 0;
        result = dm_m4_draw_submit(draw, &info, &step);
        success(result, step);
        VkImageAspectFlags wanted_uploads = i & 1u ? (z24 ? 0 : VK_IMAGE_ASPECT_DEPTH_BIT) : zs_aspects;
        if (i != 1) wanted_uploads |= VK_IMAGE_ASPECT_COLOR_BIT;
        CHECK(uploads == wanted_uploads);
        CHECK(writes.colors == (i & 1u ? 0u : 1u));
        CHECK(writes.depth_stencil == (i == 0 ? zs_aspects : i == 2 ? VK_IMAGE_ASPECT_STENCIL_BIT : 0));
        if (i == 0) {
            // The destination already agrees on this page, but the retained
            // input does not. Record the intervening write before checking dirtiness.
            store32(backing.bytes + color_pos[0], 0xa5a5a7ffu);
            int clean;
            CHECK(dm_texture_watch(backing.bytes, depth_at, 0, &clean) && !clean);
        } else if (i == 2) {
            // Padding is not draw output: neither overwrite it nor claim the
            // old snapshot matches it by rereading from guest after encoding.
            backing.bytes[padding] ^= 0x83;
            expected[padding] ^= 0x83;
        }
        handoff(&ws, &writes);
        if (i == 0) {
            void *pages[2];
            ULONG_PTR count = 2;
            DWORD granularity;
            CHECK(!GetWriteWatch(0, backing.bytes, depth_at, pages, &count, &granularity));
            CHECK(granularity == PAGE && count == 1 && pages[0] == backing.bytes + (color_pos[1] & ~(size_t)(PAGE - 1)));
        }
        CHECK(!memcmp(backing.bytes, expected, backing.size));
    }
    // Abandon a staged draw, as if submission failed, and try again. No
    // token published by previous writeback may certify the borrowed rows.
    stage(&ws, &state, &resolve, &info);
    CHECK(info.colors[0].input_token == color_token && info.depth.input_token == zs_token);
    ((uint8_t *)info.colors[0].pixels.data)[0] ^= 0x82;
    stage(&ws, &state, &resolve, &info);
    CHECK(!info.colors[0].input_token && !info.depth.input_token);
    result = dm_m4_draw_submit(draw, &info, &step);
    success(result, step);
    CHECK(!writes.colors && !writes.depth_stencil);
    handoff(&ws, &writes);
    vs.gmem = 2; // Potential raw guest writers cannot consume or publish a proof.
    stage(&ws, &state, &resolve, &info);
    CHECK(!info.colors[0].input_token && !info.depth.input_token &&
          !info.colors[0].output_token && !info.depth.output_token);
    vs.gmem = 0;
    stage(&ws, &state, &resolve, &info);
    CHECK(!info.colors[0].input_token && !info.depth.input_token);

    dm_m4_guest_resources_destroy(&ws);
    dm_m4_draw_destroy(draw);
    dm_m4_shader_destroy(device, &vs);
    dm_m4_shader_destroy(device, &ps);
    dm_m4_window_destroy(window);
    free(expected);
    CHECK(VirtualFree(backing.bytes, 0, MEM_RELEASE));
    puts("Generic writeback: packed/masked stores, next-draw Vulkan reuse, and revocation passed");
    return 0;
}
#endif
