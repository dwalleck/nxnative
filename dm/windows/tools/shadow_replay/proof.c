// Offscreen hardware Vulkan with the pinned TicketFour draw/readback oracle.
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <stdbool.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "m4_draw.h"
#include "m2_texture_watch.h"
#include "../../gfx/nvn/include/nvn.h"
#include "../../gfx/tex/nvn_deswizzle.h"
#include "shadow_spv.h"
#ifdef TICKET_REPLAY
#include "ticket_texture.h"
#endif

static const char *phase = "initialization";
#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "alias proof (%s), line %d: %s\n", phase, __LINE__, #expr); exit(1); \
} } while (0)

#define SLAB_ENABLED 0
#include "dispatch.inc"
static VkResult proof_submit(struct dm_m4_draw *, const struct dm_m4_draw_info *, const char **);
#define dm_m4_draw_submit proof_submit
#include "m4_draw_smoke.inc"
#undef dm_m4_draw_submit

void ticket_watch_region(void *data, size_t size);
int ticket_replace_pages(void *data, size_t size);

static struct dm_m4_device native, observed;
static HMODULE vulkan;
static struct dm_m4_draw_requirements requirements;

static struct {
    PFN_vkCreateImageView create_view;
    PFN_vkUpdateDescriptorSets update;
    struct { VkImageView view; unsigned image_id; } depth_views[16];
    unsigned view_count, depth_copies, color_copies, copied_depth[2];
    uint64_t depth_bytes;
    VkDescriptorImageInfo selected[3];
    VkDescriptorSet selected_set;
} shadow;

static VKAPI_ATTR VkResult VKAPI_CALL create_view(VkDevice device, const VkImageViewCreateInfo *ci,
                                                const VkAllocationCallbacks *cb, VkImageView *out)
{
    const VkResult r = shadow.create_view(device, ci, cb, out);
    if (r == VK_SUCCESS && ci->format == VK_FORMAT_D16_UNORM) {
        REQUIRE(ci->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
        REQUIRE(ci->subresourceRange.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
        REQUIRE(ci->subresourceRange.layerCount == 4 && ci->subresourceRange.levelCount == 1);
        REQUIRE(shadow.view_count < ARRAY_COUNT(shadow.depth_views));
        shadow.depth_views[shadow.view_count].view = *out;
        shadow.depth_views[shadow.view_count++].image_id = by_image(ci->image)->id;
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL update_descriptors(VkDevice device, uint32_t writes,
                                                   const VkWriteDescriptorSet *infos, uint32_t copies,
                                                   const VkCopyDescriptorSet *copy_infos)
{
    for (uint32_t i = 0; i < writes; ++i) {
        const VkWriteDescriptorSet *w = &infos[i];
        REQUIRE(w->dstBinding >= 1 && w->dstBinding <= 3 && !w->dstArrayElement);
        REQUIRE(w->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && w->descriptorCount == 1);
        REQUIRE(!shadow.selected_set || shadow.selected_set == w->dstSet);
        shadow.selected_set = w->dstSet;
        REQUIRE(!shadow.selected[w->dstBinding - 1].imageView);
        shadow.selected[w->dstBinding - 1] = *w->pImageInfo;
    }
    shadow.update(device, writes, infos, copies, copy_infos);
}

static VKAPI_ATTR void VKAPI_CALL copy_to_image(VkCommandBuffer cmd, VkBuffer src, VkImage dst,
                                              VkImageLayout layout, uint32_t count,
                                              const VkBufferImageCopy *regions)
{
    const struct live_image *img = by_image(dst);
    if (img->sampled) {
        REQUIRE(count == 1);
        const VkImageSubresourceLayers layers = regions[0].imageSubresource;
        if (layers.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT) {
            REQUIRE(layers.layerCount == 4 && shadow.depth_copies < ARRAY_COUNT(shadow.copied_depth));
            const VkExtent3D extent = regions[0].imageExtent;
            shadow.depth_bytes += (uint64_t)extent.width * extent.height * extent.depth * layers.layerCount * 2;
            shadow.copied_depth[shadow.depth_copies++] = img->id;
        } else {
            REQUIRE(layers.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && layers.layerCount == 2);
            ++shadow.color_copies;
        }
    }
    audit_copy(cmd, src, dst, layout, count, regions);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL proof_proc(VkDevice device, const char *name)
{
    const PFN_vkVoidFunction real = audit_proc(device, name);
    if (!real) return NULL;
    if (!strcmp(name, "vkCreateImageView")) {
        shadow.create_view = (PFN_vkCreateImageView)real;
        return (PFN_vkVoidFunction)create_view;
    }
    if (!strcmp(name, "vkUpdateDescriptorSets")) {
        shadow.update = (PFN_vkUpdateDescriptorSets)real;
        return (PFN_vkVoidFunction)update_descriptors;
    }
    if (!strcmp(name, "vkCmdCopyBufferToImage")) return (PFN_vkVoidFunction)copy_to_image;
    return real;
}

static void success(VkResult r, const char *step)
{
    if (r != VK_SUCCESS) {
        fprintf(stderr, "alias proof (%s): %s: VkResult %d\n", phase, step ? step : "Vulkan", (int)r);
        exit(1);
    }
}

static void open_device(void)
{
    const char *step = NULL;
    const VkResult initialized = dm_m4_draw_requirements_init(&requirements, 0, NULL, 0, &step);
    success(initialized, step);
    vulkan = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    REQUIRE(vulkan);
    native.get_instance_proc = (PFN_vkGetInstanceProcAddr)GetProcAddress(vulkan, "vkGetInstanceProcAddr");
    REQUIRE(native.get_instance_proc);
    const PFN_vkCreateInstance make = (PFN_vkCreateInstance)native.get_instance_proc(NULL, "vkCreateInstance");
    REQUIRE(make);
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "D16 shadow alias proof", .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    success(make(&info, NULL, &native.instance), "create offscreen Vulkan 1.2 instance");
#define INSTANCE(name) (PFN_vk##name)native.get_instance_proc(native.instance, "vk" #name)
    const PFN_vkEnumeratePhysicalDevices enumerate = INSTANCE(EnumeratePhysicalDevices);
    const PFN_vkGetPhysicalDeviceProperties properties = INSTANCE(GetPhysicalDeviceProperties);
    const PFN_vkGetPhysicalDeviceQueueFamilyProperties families = INSTANCE(GetPhysicalDeviceQueueFamilyProperties);
    const PFN_vkGetPhysicalDeviceMemoryProperties memory = INSTANCE(GetPhysicalDeviceMemoryProperties);
    const PFN_vkCreateDevice make_device = INSTANCE(CreateDevice);
    native.get_device_proc = INSTANCE(GetDeviceProcAddr);
    REQUIRE(enumerate && properties && families && memory && make_device && native.get_device_proc);
    uint32_t count = 0;
    success(enumerate(native.instance, &count, NULL), "count Vulkan devices");
    REQUIRE(count);
    VkPhysicalDevice *gpus = calloc(count, sizeof(*gpus));
    REQUIRE(gpus);
    success(enumerate(native.instance, &count, gpus), "enumerate Vulkan devices");
    VkResult last = VK_ERROR_FEATURE_NOT_PRESENT;
    for (uint32_t i = 0; i < count && !native.device; ++i) {
        VkPhysicalDeviceProperties props;
        properties(gpus[i], &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU || props.apiVersion < VK_API_VERSION_1_2) continue;
        uint32_t n = 0;
        families(gpus[i], &n, NULL);
        if (!n) continue;
        VkQueueFamilyProperties *queues = calloc(n, sizeof(*queues));
        REQUIRE(queues);
        families(gpus[i], &n, queues);
        for (uint32_t q = 0; q < n; ++q) {
            if (!queues[q].queueCount || !(queues[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            const float priority = 1.0f;
            const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = q, .queueCount = 1, .pQueuePriorities = &priority};
            const struct dm_m4_device_requirements *req = &requirements.requirements;
            const VkDeviceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                .pNext = req->device_create_next, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue,
                .enabledExtensionCount = req->extension_count, .ppEnabledExtensionNames = req->extensions,
                .pEnabledFeatures = req->enabled_features};
            VkDevice handle = VK_NULL_HANDLE;
            last = make_device(gpus[i], &ci, NULL, &handle);
            if (last != VK_SUCCESS) continue;
            native.physical = gpus[i];
            native.device = handle;
            native.queue_family = q;
            native.timestamp_valid_bits = queues[q].timestampValidBits;
            printf("Vulkan: %s (vendor=%04x device=%04x), no surface or present\n",
                   props.deviceName, props.vendorID, props.deviceID);
            break;
        }
        free(queues);
    }
    free(gpus);
    success(last, "create hardware graphics device with production draw requirements");
    const PFN_vkGetDeviceQueue get_queue = (PFN_vkGetDeviceQueue)native.get_device_proc(native.device, "vkGetDeviceQueue");
    REQUIRE(get_queue);
    get_queue(native.device, native.queue_family, 0, &native.queue);
    REQUIRE(native.queue);
    audit.device = &native;
    audit.requirements = (PFN_vkGetImageMemoryRequirements2)native.get_device_proc(native.device, "vkGetImageMemoryRequirements2");
    REQUIRE(audit.requirements);
    memory(native.physical, &audit.physical_memory);
    observed = native;
    observed.get_device_proc = proof_proc;
#undef INSTANCE
}

static void close_device(void)
{
    const PFN_vkDestroyDevice destroy_device = (PFN_vkDestroyDevice)native.get_device_proc(native.device, "vkDestroyDevice");
    const PFN_vkDestroyInstance destroy_instance = (PFN_vkDestroyInstance)native.get_instance_proc(native.instance, "vkDestroyInstance");
    REQUIRE(destroy_device && destroy_instance);
    destroy_device(native.device, NULL);
    destroy_instance(native.instance, NULL);
    REQUIRE(FreeLibrary(vulkan));
}

static struct dm_m4_draw *new_draw(void)
{
    const char *step = NULL;
    struct dm_m4_draw *draw = NULL;
    shadow.view_count = 0;
    const VkResult r = dm_m4_draw_create(&draw, &observed, &requirements, &step);
    success(r, step);
    return draw;
}

enum { DEPTH_KIND = 0x503, COLOR_KIND = 0x103, BIG_SIDE = 6144, DEPTH_LAYERS = 4, COLOR_LAYERS = 2,
       LOW = 0x4000, HIGH = 0xc000, PRESSURE_BLUE = 37 };
struct fixture_texture {
    struct dm_m4_draw_sample_upload upload;
    struct dm_m4_draw_sampled_image image;
    uint16_t extra_depth;
    unsigned writes;
};

static const char *write_depth(void *ctx, uint32_t mip, struct dm_m4_draw_mutable_pixels dst)
{
    struct fixture_texture *t = ctx;
    const struct dm_m4_draw_sample_upload *upload = &t->upload;
    const struct dm_m4_draw_sample_layout *view = &upload->layout;
    const nvn_texdesc *desc = &view->desc;
    nvn_texlayout layout;
    nvn_tex_layout(desc, &layout);
    const size_t row = (size_t)desc->width * sizeof(uint16_t), part = row * desc->height;
    if (mip || view->offset || view->pitch || view->base_level || view->base_layer ||
        view->format != NVN_FORMAT_DEPTH16 || layout.layers != DEPTH_LAYERS ||
        layout.layer_size != upload->layer_bytes || layout.layer_size != upload->layer_stride ||
        layout.size != upload->encoded_size || !dst.data || dst.row_pitch != row || dst.size != DEPTH_LAYERS * part)
        return "D16 fixture: checked native layout disagrees with staging";
    for (uint32_t layer = 0; layer < DEPTH_LAYERS; ++layer) {
        uint8_t *out = (uint8_t *)dst.data + layer * part;
        if (nvn_deswizzle_from(desc, mip, layer, upload->encoded, view->offset, out, dst.row_pitch))
            return "D16 fixture: native deswizzle failed";
        if (layer == DEPTH_LAYERS - 1 && t->extra_depth) {
            for (uint32_t y = desc->height / 2 - 1; y <= desc->height / 2 + 1; ++y)
                for (uint32_t x = desc->width / 2 - 1; x <= desc->width / 2 + 1; ++x)
                    memcpy(out + y * row + x * sizeof(uint16_t), &t->extra_depth, sizeof(uint16_t));
        }
    }
    ++t->writes;
    return NULL;
}

static const char *write_pressure(void *ctx, uint32_t mip, struct dm_m4_draw_mutable_pixels dst)
{
    struct fixture_texture *t = ctx;
    if (mip || !dst.data || dst.row_pitch != (size_t)t->image.width * 4 || dst.size != t->upload.encoded_size)
        return "pressure fixture: staging layout disagrees with the two RGBA layers";
    memcpy(dst.data, t->upload.encoded, dst.size);
    ++t->writes;
    return NULL;
}

static const VkSamplerCreateInfo nearest = {
    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
    .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
};

static nvn_texdesc depth_desc(uint32_t side)
{
    return (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = NVN_FORMAT_DEPTH16,
        .width = side, .height = side, .depth = DEPTH_LAYERS, .levels = 1, .samples = 1, .gob_order = 1};
}

static void opt_in(struct fixture_texture *t, bool equivalent)
{
#if ALIAS_CANDIDATE
    t->upload.native_shadow_equivalent = equivalent;
#else
    (void)t;
    (void)equivalent;
#endif
}

static void init_depth(struct fixture_texture *t, uint8_t *backing, nvn_texdesc desc, uint32_t id)
{
    nvn_texlayout layout;
    nvn_tex_layout(&desc, &layout);
    REQUIRE(layout.layers == DEPTH_LAYERS && layout.bpb == sizeof(uint16_t));
    REQUIRE(layout.layer_size * DEPTH_LAYERS == layout.size);
    t->upload = (struct dm_m4_draw_sample_upload){.pool_generation = 1, .id = id, .kind = DEPTH_KIND,
        .layers = DEPTH_LAYERS, .layout = {.desc = desc, .format = NVN_FORMAT_DEPTH16},
        .encoded = backing, .encoded_size = (size_t)layout.size, .layer_bytes = (size_t)layout.layer_size,
        .layer_stride = (size_t)layout.layer_size, .context = t, .write_mip = write_depth,
        .share_depth_backing = 1, .exact_write_mip = 1};
    t->image = (struct dm_m4_draw_sampled_image){.format = VK_FORMAT_D16_UNORM, .width = desc.width,
        .height = desc.height, .level_count = 1, .array_layers = DEPTH_LAYERS, .upload = &t->upload, .sampler = nearest};
    t->image.sampler.compareEnable = VK_TRUE;
    t->image.sampler.compareOp = VK_COMPARE_OP_LESS;
    opt_in(t, true);
}

static void init_pressure(struct fixture_texture *t, uint8_t *backing, uint32_t side)
{
    const size_t layer_bytes = (size_t)side * side * 4;
    t->upload = (struct dm_m4_draw_sample_upload){.pool_generation = 1, .id = 1, .kind = COLOR_KIND,
        .layers = COLOR_LAYERS, .encoded = backing, .encoded_size = COLOR_LAYERS * layer_bytes,
        .layer_bytes = layer_bytes, .layer_stride = layer_bytes, .context = t, .write_mip = write_pressure,
        .exact_write_mip = 1};
    t->image = (struct dm_m4_draw_sampled_image){.format = VK_FORMAT_R8G8B8A8_UNORM, .width = side,
        .height = side, .level_count = 1, .array_layers = COLOR_LAYERS, .upload = &t->upload, .sampler = nearest};
    for (uint32_t y = side / 2 - 1; y <= side / 2 + 1; ++y)
        for (uint32_t x = side / 2 - 1; x <= side / 2 + 1; ++x)
            backing[layer_bytes + ((size_t)y * side + x) * 4 + 2] = PRESSURE_BLUE;
}

static void paint_depth(uint8_t *backing, const struct dm_m4_draw_sample_upload *upload, uint16_t value)
{
    const nvn_texdesc *d = &upload->layout.desc;
    uint32_t row, rows, slices, bpb;
    uint64_t base;
    unsigned tile_h, tile_d;
    REQUIRE(backing == upload->encoded);
    REQUIRE(!nvn_deswizzle_geom(d, 0, DEPTH_LAYERS - 1, &row, &rows, &slices, &base, &tile_h, &tile_d, &bpb));
    REQUIRE(slices == 1 && bpb == sizeof(value));
    for (uint32_t y = d->height / 2 - 1; y <= d->height / 2 + 1; ++y) {
        for (uint32_t x = d->width / 2 - 1; x <= d->width / 2 + 1; ++x) {
            const uint64_t offset = base + nvn_bl_offset(x * bpb, y, 0, row, rows, tile_h, tile_d, nvn_gob_order(d));
            REQUIRE(offset <= upload->encoded_size - sizeof(value));
            memcpy(backing + offset, &value, sizeof(value));
        }
    }
}

struct observation { uint64_t prior, next; int clean; };
static struct {
    uint8_t *backing;
    const struct dm_m4_draw_sample_upload *layout;
    uint16_t after_first_clean;
    unsigned count;
    struct observation event[4];
} watch;

static uint64_t observe(const void *ptr, size_t size, uint64_t prior, int *clean)
{
    // Never substitute a verdict or token. In the single armed case a real
    // store occurs after the first exact watcher query has returned clean.
    const uint64_t next = dm_texture_watch(ptr, size, prior, clean);
    if (ptr == watch.backing) {
        REQUIRE(size == watch.layout->encoded_size && next && watch.count < ARRAY_COUNT(watch.event));
        watch.event[watch.count++] = (struct observation){prior, next, *clean};
        if (watch.after_first_clean) {
            REQUIRE(watch.count == 1 && prior && *clean);
            paint_depth(watch.backing, watch.layout, watch.after_first_clean);
            watch.after_first_clean = 0;
        }
    }
    return next;
}

static void check_watch(const char *pattern)
{
    REQUIRE(watch.count == strlen(pattern) && !watch.after_first_clean);
    for (unsigned i = 0; i < watch.count; ++i) {
        const struct observation *o = &watch.event[i];
        REQUIRE(o->next > o->prior);
        switch (pattern[i]) {
        case '0': REQUIRE(!o->prior && !o->clean); break;
        case 'C': REQUIRE(o->prior && o->clean); break;
        case 'D': REQUIRE(o->prior && !o->clean); break;
        default: REQUIRE(false);
        }
        if (i && pattern[i] != '0') REQUIRE(o->prior == watch.event[i - 1].next);
    }
}

static unsigned depth_image(VkImageView view)
{
    for (unsigned i = 0; i < shadow.view_count; ++i) {
        if (shadow.depth_views[i].view != view) continue;
        const struct live_image *image = image_id(shadow.depth_views[i].image_id);
        if (image && image->sampled && image->memory) return image->id;
    }
    REQUIRE(false);
    return 0;
}

struct expected {
    uint8_t red, green;
    unsigned pressure_writes, source_writes, alias_writes;
    const char *observations;
    bool separate_views;
};

static void render(struct dm_m4_draw *draw, const struct dm_m4_draw_info *base,
                   struct fixture_texture *pressure, struct fixture_texture *source, struct fixture_texture *alias,
                   struct expected want)
{
    VkSamplerCreateInfo opposite = alias->image.sampler;
    opposite.compareOp = VK_COMPARE_OP_GREATER;
    const struct dm_m4_draw_binding bindings[] = {
        {.texture = &pressure->image}, {.texture = &source->image}, {.texture = &alias->image, .sampler = &opposite},
    };
    struct dm_m4_draw_info info = *base;
    uint64_t samples = 0;
    info.ps.bindings = bindings;
    info.samples_passed = &samples;
    enum { SIDE = 8, PITCH = 36 };
    const uint8_t keep[] = {17, 34, 51, 68};
    const uint8_t lit[] = {want.red, want.green, PRESSURE_BLUE, 255};
    uint8_t color[SIDE][PITCH];
    float depth[SIDE][SIDE];
    memset(color, 0xdb, sizeof(color));
    for (unsigned y = 0; y < SIDE; ++y) {
        for (unsigned x = 0; x < SIDE; ++x) {
            memcpy(&color[y][4 * x], keep, sizeof(keep));
            depth[y][x] = 1.0f;
        }
    }
    info.colors[0].pixels = (struct dm_m4_draw_mutable_pixels){color, sizeof(color), PITCH};
    info.depth.pixels = (struct dm_m4_draw_mutable_pixels){depth, sizeof(depth), 0};
    pressure->writes = source->writes = alias->writes = 0;
    shadow.depth_copies = shadow.color_copies = audit.copies = audit.copy_calls = watch.count = 0;
    shadow.depth_bytes = 0;
    shadow.selected_set = VK_NULL_HANDLE;
    memset(shadow.selected, 0, sizeof(shadow.selected));
    const char *step = NULL;
    const VkResult r = dm_m4_draw_submit(draw, &info, &step);
    success(r, step);
    REQUIRE(audit_seam() == 0);
    REQUIRE(depth[2][2] == 0.25f && !memcmp(&color[2][8], lit, sizeof(lit)));
    REQUIRE(depth[6][6] == 1.0f && !memcmp(&color[6][24], keep, sizeof(keep)));
    unsigned visible = 0;
    uint64_t coverage = 0;
    for (unsigned y = 0; y < SIDE; ++y) {
        for (unsigned x = 0; x < SIDE; ++x) {
            REQUIRE(depth[y][x] == 1.0f || depth[y][x] == 0.25f);
            const bool covered = depth[y][x] == 0.25f;
            REQUIRE(!memcmp(&color[y][4 * x], covered ? lit : keep, sizeof(lit)));
            visible += covered;
            if (covered) coverage |= UINT64_C(1) << (y * SIDE + x);
        }
        for (unsigned x = 4 * SIDE; x < PITCH; ++x) REQUIRE(color[y][x] == 0xdb);
    }
    REQUIRE(visible && samples == visible);
    REQUIRE(shadow.selected[0].imageView && shadow.selected[0].sampler);
    const unsigned first = depth_image(shadow.selected[1].imageView), second = depth_image(shadow.selected[2].imageView);
    REQUIRE((first != second) == want.separate_views);
    REQUIRE((shadow.selected[1].imageView != shadow.selected[2].imageView) == want.separate_views);
    REQUIRE(shadow.selected[1].sampler && shadow.selected[2].sampler &&
            shadow.selected[1].sampler != shadow.selected[2].sampler);
    const unsigned depth_copies = want.source_writes + want.alias_writes;
    REQUIRE(shadow.depth_copies == depth_copies && shadow.color_copies == want.pressure_writes);
    REQUIRE(shadow.depth_bytes == (uint64_t)depth_copies * source->upload.encoded_size);
    REQUIRE(audit.copy_calls == depth_copies + want.pressure_writes && audit.copies == audit.copy_calls);
    REQUIRE(pressure->writes == want.pressure_writes && source->writes == want.source_writes);
    if (source != alias) REQUIRE(alias->writes == want.alias_writes);
    if (depth_copies) REQUIRE(shadow.copied_depth[0] == first);
    if (depth_copies == 2) REQUIRE(shadow.copied_depth[1] == second);
    check_watch(want.observations);
#ifdef TICKET_REPLAY
    // Offscreen test boundaries, not WSI presents. Counts come from the production fence path.
    dm_ticket_present();
#endif
    printf("%s: RGBA=%u,%u,%u,%u coverage=%016" PRIx64
           " depth_copies=%u depth_bytes=%" PRIu64 " pressure_copies=%u shared=%d watch=%s\n", phase,
           (unsigned)color[2][8], (unsigned)color[2][9], (unsigned)color[2][10], (unsigned)color[2][11],
           coverage, shadow.depth_copies, shadow.depth_bytes, shadow.color_copies, first == second, want.observations);
}

static void pressure_cases(const struct dm_m4_draw_info *base)
{
    phase = "initialize real 576 MiB active backing";
    const nvn_texdesc desc = depth_desc(BIG_SIDE);
    nvn_texlayout layout;
    nvn_tex_layout(&desc, &layout);
    const size_t half = 288u * 1024u * 1024u;
    REQUIRE(layout.size == half && (size_t)BIG_SIDE * BIG_SIDE * COLOR_LAYERS * 4 == half);
    REQUIRE(half <= SAMPLE_BYTES && 2 * half > SAMPLE_BYTES);
    uint8_t *memory = VirtualAlloc(NULL, 2 * half, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    REQUIRE(memory);
    // Write every page before the first observation, including those not sampled:
    // ARM64 demand-zero pages can be reported written on their first ordinary read.
    memset(memory, 0, 2 * half);
    ticket_watch_region(memory, 2 * half);
    struct fixture_texture pressure = {0}, source = {0}, alias = {0};
    init_pressure(&pressure, memory, BIG_SIDE);
    init_depth(&source, memory + half, desc, 19);
    init_depth(&alias, memory + half, desc, 20);
    REQUIRE(source.upload.id != alias.upload.id && source.upload.context != alias.upload.context);
    watch.backing = memory + half;
    watch.layout = &source.upload;
    paint_depth(watch.backing, watch.layout, HIGH);
    struct dm_m4_draw *draw = new_draw();
    dm_m4_draw_watch_samples(draw, observe);
    phase = "cold two-registration draw seeds one fenced D16 upload";
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 1, 1, 0, "0"});
    phase = "same registered ID proves the ordinary exact witness hit";
    render(draw, base, &pressure, &source, &source, (struct expected){255, 0, 0, 0, 0, "C"});
    const unsigned clean_copies = ALIAS_CANDIDATE ? 0u : 1u;
    const char *const clean_watch = ALIAS_CANDIDATE ? "CC" : "C0";
    phase = "clean distinct IDs in one submission";
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 0, clean_copies, 0, clean_watch});
    phase = "real store after source observation before alias validation";
    watch.after_first_clean = LOW;
    render(draw, base, &pressure, &source, &alias, (struct expected){0, 255, 0, 1, 0,
           ALIAS_CANDIDATE ? "CD0" : "C0"});
    phase = "clean aliases after fenced fallback";
    render(draw, base, &pressure, &source, &alias, (struct expected){0, 255, 0, clean_copies, 0, clean_watch});
    phase = "next draw is dirty despite the earlier clean result";
    paint_depth(watch.backing, watch.layout, HIGH);
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 0, 1, 0, "D0"});
    phase = "alias lacks its native equivalence opt-in";
    opt_in(&alias, false);
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 0, 1, 0, "C0"});
    opt_in(&alias, true);
    phase = "original source lacks its native equivalence opt-in";
    opt_in(&source, false);
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 0, 1, 0, "C0"});
    phase = "current registrations opt in but the previous fenced upload did not";
    opt_in(&source, true);
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 0, 1, 0, "C0"});
    phase = "clean bytes with no watcher";
    dm_m4_draw_watch_samples(draw, NULL);
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 0, 1, 0, ""});
    phase = "restored watcher seeds, but cannot inherit a witness";
    dm_m4_draw_watch_samples(draw, observe);
    render(draw, base, &pressure, &source, &alias, (struct expected){255, 0, 0, 1, 0, "0"});
    phase = "alias ID alone cannot inherit the previous submission's witness";
    render(draw, base, &pressure, &alias, &alias, (struct expected){255, 0, 0, 1, 0, "0"});
    phase = "recommitted same address must sample the cleared depth, not the old resident contents";
    REQUIRE(ticket_replace_pages(watch.backing, half));
    render(draw, base, &pressure, &alias, &source, (struct expected){0, 255, 0, 1, 0, "D0"});
    dm_m4_draw_destroy(draw);
    audit_empty();
    watch.backing = NULL;
    watch.layout = NULL;
    REQUIRE(VirtualFree(memory, 0, MEM_RELEASE));
}

static void differing_context(const struct dm_m4_draw_info *base)
{
    phase = "same range with a non-equivalent source is not an alias";
    enum { SIDE = 64 };
    const nvn_texdesc desc = depth_desc(SIDE);
    nvn_texlayout layout;
    nvn_tex_layout(&desc, &layout);
    uint8_t *depth = calloc(1, (size_t)layout.size);
    uint8_t *rgba = calloc(COLOR_LAYERS * SIDE * SIDE, 4);
    REQUIRE(depth && rgba);
    struct fixture_texture pressure = {0}, source = {0}, alias = {0};
    init_pressure(&pressure, rgba, SIDE);
    init_depth(&source, depth, desc, 19);
    init_depth(&alias, depth, desc, 20);
    paint_depth(depth, &alias.upload, HIGH);
    // The original decoder has an extra context input in this case. It is
    // deliberately ineligible even though the function and physical span match.
    source.extra_depth = LOW;
    source.upload.share_depth_backing = source.upload.exact_write_mip = 0;
    opt_in(&source, false);
    struct dm_m4_draw *draw = new_draw();
    render(draw, base, &pressure, &source, &alias, (struct expected){0, 0, 1, 1, 1, "", true});
    dm_m4_draw_destroy(draw);
    audit_empty();
    free(rgba);
    free(depth);
}

static bool arm;
static VkResult proof_submit(struct dm_m4_draw *draw, const struct dm_m4_draw_info *base, const char **step)
{
    if (arm) {
        arm = false;
        phase = "paired D16 fragment shader with pinned smoke geometry";
        REQUIRE(base->color_count == 1 && base->extent.width == 8 && base->extent.height == 8);
        const VkDevice vk = native.device;
        const PFN_vkCreateShaderModule make_module = (PFN_vkCreateShaderModule)native.get_device_proc(vk, "vkCreateShaderModule");
        const PFN_vkCreateDescriptorSetLayout make_set = (PFN_vkCreateDescriptorSetLayout)
            native.get_device_proc(vk, "vkCreateDescriptorSetLayout");
        REQUIRE(make_module && make_set);
        struct dm_m4_shader ps = {.stage = VK_SHADER_STAGE_FRAGMENT_BIT, .set = 1, .frag_write_mask = 15};
        const VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .pCode = alias_shadow_spv, .codeSize = sizeof(alias_shadow_spv)};
        success(make_module(vk, &module, NULL, &ps.module), "create paired depth fragment shader");
        VkDescriptorSetLayoutBinding vk_bindings[3];
        struct dm_m4_shader_binding recipes[3];
        for (uint32_t i = 0; i < 3; ++i) {
            vk_bindings[i] = (VkDescriptorSetLayoutBinding){.binding = i + 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
            recipes[i] = base->ps.shader->bindings[0];
            recipes[i].binding = i + 1;
            recipes[i].image.type = i ? DEPTH_KIND : COLOR_KIND;
            recipes[i].image.format = i ? VK_FORMAT_D16_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
        }
        const VkDescriptorSetLayoutCreateInfo set = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 3, .pBindings = vk_bindings};
        success(make_set(vk, &set, NULL, &ps.set_layout), "create paired depth descriptor set layout");
        ps.bindings = recipes;
        ps.binding_count = 3;
        struct dm_m4_draw_info paired = *base;
        paired.ps.shader = &ps;
        pressure_cases(&paired);
        differing_context(&paired);
        ps.bindings = NULL;
        dm_m4_shader_destroy(&native, &ps);
        phase = "pinned 2D-array color/depth smoke";
    }
    return dm_m4_draw_submit(draw, base, step);
}

int main(int argc, char **argv)
{
    const char *const mode = ALIAS_CANDIDATE ? "candidate" : "parent";
    if (argc != 2 || strcmp(argv[1], mode)) {
        fprintf(stderr, "Usage: alias-proof.exe %s (mode must match linked root)\n", mode);
        return 2;
    }
    printf("D16 shadow alias proof mode=%s\n", mode);
#ifdef TICKET_REPLAY
    REQUIRE(dm_ticket_open() && dm_ticket_enabled);
    dm_ticket_window_open();
#endif
    open_device();
    const char *step = NULL;
    arm = true;
    const VkResult r = draw_pixels_smoke(&native, &requirements, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0, &step);
    success(r, step);
    REQUIRE(!arm);
    close_device();
    printf("PASS %s: real D16 Vulkan shadow aliases, real write watch, checked readback and copy dispatch\n", mode);
    return 0;
}
