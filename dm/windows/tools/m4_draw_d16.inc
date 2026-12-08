#include "m4_draw_d16_spv.inc"

// The compute shader and the CPU path share the byte-chunk writeback ABI.
enum { D16_LANES = 64, D16_VECTOR_BYTES = 16, D16_BINDINGS = 4 };
static_assert(TARGET_READBACK_CHUNK == 4 * D16_LANES * D16_VECTOR_BYTES, "D16 shader chunk size");

enum d16_mode { D16_NONE, D16_SEED, D16_COMPARE };

struct d16_readback {
    enum d16_mode mode;
    VkDeviceSize flags_offset;
    size_t bytes;
    uint32_t chunks, groups_x, groups_y;
    unsigned dst;
};

static void d16_init(struct dm_m4_draw *d)
{
    char value[2];
    if (GetEnvironmentVariableA("DM_M4_D16_DIFF", value, sizeof value) == 1 && value[0] == '0') return;
    const VkPhysicalDeviceLimits *l = &d->limits;
    const VkSubgroupFeatureFlags ops = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_VOTE_BIT;
    if (!(d->subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) ||
        (d->subgroup.supportedOperations & ops) != ops ||
        !l->maxComputeWorkGroupCount[0] || !l->maxComputeWorkGroupCount[1] ||
        l->maxComputeWorkGroupSize[0] < D16_LANES || l->maxComputeWorkGroupInvocations < D16_LANES ||
        l->maxComputeSharedMemorySize < sizeof(uint32_t) || l->maxPushConstantsSize < sizeof(uint32_t) ||
        !l->maxBoundDescriptorSets || l->maxPerStageResources < D16_BINDINGS ||
        l->maxPerStageDescriptorStorageBuffers < D16_BINDINGS || l->maxDescriptorSetStorageBuffers < D16_BINDINGS ||
        l->maxStorageBufferRange < TARGET_WIDE_MIN_BYTES || (!d->compute && check_compute_queue(d->device) != VK_SUCCESS))
        return;

    const struct dm_m4_device *device = d->device;
#define D16_LOAD(name) \
    if (!d->name) d->name = (PFN_vk##name)device->get_device_proc(device->device, "vk" #name); \
    if (!d->name) return;
    D16_LOAD(CreateDescriptorSetLayout)
    D16_LOAD(DestroyDescriptorSetLayout)
    D16_LOAD(CreateComputePipelines)
    D16_LOAD(DestroyPipeline)
    D16_LOAD(CmdCopyBuffer)
    D16_LOAD(CmdPushConstants)
    D16_LOAD(CmdDispatch)
#undef D16_LOAD
    d->d16.available = 1;
}

int m4_draw_d16_stats(const struct dm_m4_draw *d, uint64_t *seeds, uint64_t *hits)
{
    if (seeds) *seeds = d->d16.seeds;
    if (hits) *hits = d->d16.hits;
    return d->d16.available;
}

static void d16_free_buffer(struct dm_m4_draw *d, struct draw_d16_buffer *raw)
{
    const VkDevice vk = d->device->device;
    if (raw->buffer) d->DestroyBuffer(vk, raw->buffer, NULL);
    if (raw->memory) d->FreeMemory(vk, raw->memory, NULL);
    *raw = (struct draw_d16_buffer){0};
}

// Optional resource failure disables the path for this context. Never retry
// allocations on every draw, and never leave a proof pointing to freed bytes.
static void d16_release(struct dm_m4_draw *d)
{
    struct draw_d16 *s = &d->d16;
    const VkDevice vk = d->device->device;
    if (s->pool) d->DestroyDescriptorPool(vk, s->pool, NULL);
    if (s->pipeline) d->DestroyPipeline(vk, s->pipeline, NULL);
    if (s->layout) d->DestroyPipelineLayout(vk, s->layout, NULL);
    if (s->set_layout) d->DestroyDescriptorSetLayout(vk, s->set_layout, NULL);
    for (unsigned i = 0; i < 2; ++i) d16_free_buffer(d, &s->raw[i]);
    s->pool = VK_NULL_HANDLE;
    s->pipeline = VK_NULL_HANDLE;
    s->layout = VK_NULL_HANDLE;
    s->set_layout = VK_NULL_HANDLE;
    s->set = VK_NULL_HANDLE;
    s->available = 0;
    s->token = 0;
}

static int d16_buffer(struct dm_m4_draw *d, unsigned dst, VkDeviceSize bytes)
{
    struct draw_d16_buffer *raw = &d->d16.raw[dst];
    if (bytes <= raw->capacity) return 1;
    const VkDeviceSize grow = raw->capacity + raw->capacity / 4;
    const VkDeviceSize capacity = grow > bytes && grow <= d->limits.maxStorageBufferRange ? grow : bytes;
    // Only the destination can grow. Its previous bytes are disposable.
    d16_free_buffer(d, raw);
    const VkDevice vk = d->device->device;
    const VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = capacity,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    if (d->CreateBuffer(vk, &bi, NULL, &raw->buffer) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    d->GetBufferMemoryRequirements(vk, raw->buffer, &req);
    const uint32_t type = memory_type(d, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (type == UINT32_MAX) return 0;
    const VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type,
    };
    if (d->AllocateMemory(vk, &ai, NULL, &raw->memory) != VK_SUCCESS ||
        d->BindBufferMemory(vk, raw->buffer, raw->memory, 0) != VK_SUCCESS) return 0;
    raw->capacity = capacity;
    return 1;
}

static int d16_pipeline(struct dm_m4_draw *d)
{
    struct draw_d16 *s = &d->d16;
    if (s->pipeline) return 1;
    const VkDevice vk = d->device->device;
    VkDescriptorSetLayoutBinding bindings[D16_BINDINGS];
    for (uint32_t i = 0; i < D16_BINDINGS; ++i)
        bindings[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                                     VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    const VkDescriptorSetLayoutCreateInfo set = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = D16_BINDINGS,
        .pBindings = bindings,
    };
    if (d->CreateDescriptorSetLayout(vk, &set, NULL, &s->set_layout) != VK_SUCCESS) return 0;
    const VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, D16_BINDINGS};
    const VkDescriptorPoolCreateInfo pool = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size,
    };
    if (d->CreateDescriptorPool(vk, &pool, NULL, &s->pool) != VK_SUCCESS) return 0;
    const VkDescriptorSetAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->pool,
        .descriptorSetCount = 1, .pSetLayouts = &s->set_layout,
    };
    if (d->AllocateDescriptorSets(vk, &alloc, &s->set) != VK_SUCCESS) return 0;
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
    const VkPipelineLayoutCreateInfo layout = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &s->set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
    };
    if (d->CreatePipelineLayout(vk, &layout, NULL, &s->layout) != VK_SUCCESS) return 0;
    const VkShaderModuleCreateInfo shader = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof m4_draw_d16_spv,
        .pCode = m4_draw_d16_spv,
    };
    VkShaderModule module;
    if (d->CreateShaderModule(vk, &shader, NULL, &module) != VK_SUCCESS) return 0;
    const VkComputePipelineCreateInfo pipeline = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
        .layout = s->layout,
    };
    const VkResult r = d->CreateComputePipelines(vk, VK_NULL_HANDLE, 1, &pipeline, NULL, &s->pipeline);
    d->DestroyShaderModule(vk, module, NULL);
    return r == VK_SUCCESS;
}

static VkDeviceSize d16_alignment(const struct dm_m4_draw *d)
{
    const VkDeviceSize align = d->limits.minStorageBufferOffsetAlignment;
    return align > D16_VECTOR_BYTES ? align : D16_VECTOR_BYTES;
}

static size_t d16_flag_bytes(const struct d16_readback *p)
{
    return (size_t)p->chunks * sizeof(uint32_t);
}

static void d16_plan(const struct dm_m4_draw *d, const struct dm_m4_draw_info *info, struct draw_target *z,
                     uint32_t colors, VkDeviceSize before_depth, VkDeviceSize *used, struct d16_readback *p)
{
    const struct dm_m4_draw_attachment *src = &info->depth;
    if (!d->d16.available || !info->attachment_writes || !m4_phase_target_diff() ||
        src->format != VK_FORMAT_D16_UNORM || z->retain != VK_IMAGE_ASPECT_DEPTH_BIT || z->pixels.pitch != z->pixels.row)
        return;
    const size_t bytes = z->pixels.row * z->pixels.rows;
    if (bytes < TARGET_WIDE_MIN_BYTES || bytes % D16_VECTOR_BYTES || bytes > d->limits.maxStorageBufferRange) return;
    // A GPU comparison cannot see CPU writeback aliases, or imported writes to
    // the caller's input during the draw. Only use it on an independent plane.
    if (target_download_aliases(d, info, &src->pixels, colors) || gmem_host_range(d, src->pixels.data, src->pixels.size))
        return;

    const uint32_t chunks = 1 + (uint32_t)((bytes - 1) / TARGET_READBACK_CHUNK);
    const uint32_t groups_y = 1 + (chunks - 1) / d->limits.maxComputeWorkGroupCount[0];
    if (groups_y > d->limits.maxComputeWorkGroupCount[1]) return;
    VkDeviceSize aligned = before_depth, offset;
    if (!reserve(&aligned, d16_alignment(d), bytes, &offset)) return;
    // Depth is the final target. Re-align its already reserved staging range
    // before reserving any later bytes, so it can also hold the sparse payload.
    z->pixels.offset = z->copies[0].bufferOffset = offset;
    *used = aligned;
    // The mirror token alone is insufficient: prepare_target must also have
    // proved reuse of the same live image, format, extent and stored aspect.
    const int compare = z->resident == VK_IMAGE_ASPECT_DEPTH_BIT && d->d16.token == src->input_token;
    *p = (struct d16_readback){
        .mode = compare ? D16_COMPARE : D16_SEED, .bytes = bytes, .chunks = chunks,
        .groups_x = 1 + (chunks - 1) / groups_y, .groups_y = groups_y,
        .dst = d->d16.reference ^ (unsigned)compare,
    };
}

static int d16_in_staging(const struct dm_m4_draw *d, VkDeviceSize offset, VkDeviceSize size)
{
    return offset % d16_alignment(d) == 0 && offset <= d->buffer_capacity &&
           size <= d->buffer_capacity - offset && size <= d->limits.maxStorageBufferRange;
}

static void d16_prepare(struct dm_m4_draw *d, const struct draw_target *z, struct d16_readback *p)
{
    if (!p->mode) return;
    const VkDeviceSize flags_size = d16_flag_bytes(p);
    if (!d16_in_staging(d, z->pixels.offset, p->bytes) || !d16_in_staging(d, p->flags_offset, flags_size) ||
        p->flags_offset < z->pixels.offset + p->bytes) {
        p->mode = D16_NONE;
        return;
    }
    if (!d16_buffer(d, p->dst, p->bytes) || (p->mode == D16_COMPARE && !d16_pipeline(d))) {
        d16_release(d);
        p->mode = D16_NONE;
        return;
    }
    if (p->mode != D16_COMPARE) return;

    // The prior submission is fenced and reset. Reuse one ordinary set for
    // both orientations of the raw buffers and any new staging allocation.
    const struct draw_d16 *s = &d->d16;
    const VkDescriptorBufferInfo buffers[D16_BINDINGS] = {
        {s->raw[p->dst].buffer, 0, p->bytes},
        {s->raw[s->reference].buffer, 0, p->bytes},
        {d->buffer, z->pixels.offset, p->bytes},
        {d->buffer, p->flags_offset, flags_size},
    };
    VkWriteDescriptorSet writes[D16_BINDINGS];
    for (uint32_t i = 0; i < D16_BINDINGS; ++i)
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = s->set, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffers[i]};
    d->UpdateDescriptorSets(d->device->device, D16_BINDINGS, writes, 0, NULL);
}

static VkBufferMemoryBarrier d16_transfer_barrier(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes, VkAccessFlags access)
{
    return (VkBufferMemoryBarrier){.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = access,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer, .offset = offset, .size = bytes};
}

static void d16_record(struct dm_m4_draw *d, const struct draw_target *z, const struct d16_readback *p)
{
    const struct draw_d16 *s = &d->d16;
    const VkBuffer raw = s->raw[p->dst].buffer;
    const VkPipelineStageFlags transfer = VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (p->mode == D16_SEED) {
        readback_target(d, z);
        const VkBufferMemoryBarrier staging = d16_transfer_barrier(d->buffer, z->pixels.offset, p->bytes,
                                                                  VK_ACCESS_TRANSFER_READ_BIT);
        d->CmdPipelineBarrier(d->cmd, transfer, transfer, 0, 0, NULL, 1, &staging, 0, NULL);
        const VkBufferCopy copy = {.srcOffset = z->pixels.offset, .size = p->bytes};
        d->CmdCopyBuffer(d->cmd, d->buffer, raw, 1, &copy);
        return;
    }

    target_readback_layout(d, z);
    VkBufferImageCopy copy = z->copies[0];
    copy.bufferOffset = 0;
    d->CmdCopyImageToBuffer(d->cmd, z->image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, raw, 1, &copy);
    // Both raw planes were written by transfers, including the reference
    // transfer in a prior submission. There are no shader writes to either.
    const VkBufferMemoryBarrier raw_ready[] = {
        d16_transfer_barrier(raw, 0, p->bytes, VK_ACCESS_SHADER_READ_BIT),
        d16_transfer_barrier(s->raw[s->reference].buffer, 0, p->bytes, VK_ACCESS_SHADER_READ_BIT),
    };
    d->CmdPipelineBarrier(d->cmd, transfer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 2, raw_ready, 0, NULL);
    d->CmdBindPipeline(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipeline);
    d->CmdBindDescriptorSets(d->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->layout, 0, 1, &s->set, 0, NULL);
    const uint32_t vectors = (uint32_t)(p->bytes / D16_VECTOR_BYTES);
    d->CmdPushConstants(d->cmd, s->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof vectors, &vectors);
    d->CmdDispatch(d->cmd, p->groups_x, p->groups_y, 1);
}

static size_t d16_download(const struct dm_m4_draw *d, struct draw_target *z, const struct dm_m4_draw_attachment *src,
                           const struct d16_readback *p)
{
    const uint64_t start = m4_phase_ticks();
    const uint32_t *flags = (const uint32_t *)(d->mapped + p->flags_offset);
    const uint8_t *from = d->mapped + z->pixels.offset;
    uint8_t *to = src->pixels.data;
    size_t copied = 0;
    for (uint32_t chunk = 0; chunk < p->chunks;) {
        if (!flags[chunk]) { ++chunk; continue; }
        const size_t first = (size_t)chunk * TARGET_READBACK_CHUNK;
        do { ++chunk; } while (chunk < p->chunks && flags[chunk]);
        const size_t end = chunk == p->chunks ? p->bytes : (size_t)chunk * TARGET_READBACK_CHUNK;
        if (!copied) z->partial.first = first;
        z->partial.end = end;
        memcpy(to + first, from + first, end - first);
        copied += end - first;
    }
    // Holes in the old CPU bounding range already equal the reference. The
    // actual downloads can skip them without narrowing the reported rows.
    m4_phase_add(M4_PHASE_READBACK, start);
    m4_phase_bytes(M4_BYTES_READBACK, copied);
    return copied;
}

static void d16_complete(struct dm_m4_draw *d, const struct draw_target *z, const struct d16_readback *p, size_t copied)
{
    if (!p->mode) return;
    const int compared = p->mode == D16_COMPARE;
    if (compared) ++d->d16.hits;
    else ++d->d16.seeds;
    d->d16.reference = p->dst;
    d->d16.token = z->image->target_token;
    m4_phase_d16_readback(p->bytes, compared ? d16_flag_bytes(p) : 0, copied);
}
