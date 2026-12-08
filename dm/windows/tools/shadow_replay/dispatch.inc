// Only this fixture sees these PFNs. Every operation below forwards to the
// driver; Vulkan determines the handles, offsets used by bind, and requirements.
#define SMALL_LIMIT UINT64_C(1048576)
#define PAGE_BYTES (4 * SMALL_LIMIT)
#define POOL_BYTES (8 * PAGE_BYTES)
static const bool expects_slab = SLAB_ENABLED != 0;
#define SAMPLE_BYTES (512 * SMALL_LIMIT)
#define ARRAY_COUNT(a) (sizeof (a) / sizeof *(a))

enum { AUDIT_SLOTS = 384, UPLOAD_IDS = 16 };
struct live_memory {
    VkDeviceMemory handle;
    VkDeviceSize bytes;
    uint32_t type;
    unsigned id, images;
    bool ordinary, buffer, page;
};
struct live_image {
    VkImage handle;
    VkMemoryRequirements req;
    VkDeviceSize offset;
    unsigned id, memory;
    bool sampled, eligible;
};
static struct {
    const struct dm_m4_device *device;
    VkPhysicalDeviceMemoryProperties physical_memory;
    PFN_vkAllocateMemory allocate;
    PFN_vkFreeMemory free;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements2 requirements;
    PFN_vkBindImageMemory bind;
    PFN_vkBindImageMemory2 bind2, bind2_khr;
    PFN_vkBindBufferMemory bind_buffer;
    PFN_vkCmdCopyBufferToImage copy;
    struct live_memory memory[AUDIT_SLOTS];
    struct live_image images[AUDIT_SLOTS];
    unsigned allocations, frees, creates, destroys;
    unsigned copies, copy_calls, copy_ids[UPLOAD_IDS];
    VkDeviceSize peak_page_bytes;
} audit;

static struct live_image *by_image(VkImage image)
{
    for (size_t i = 0; i < ARRAY_COUNT(audit.images); ++i)
        if (audit.images[i].handle == image) return &audit.images[i];
    REQUIRE(false);
    return NULL;
}

static const struct live_image *image_id(unsigned id)
{
    for (size_t i = 0; i < ARRAY_COUNT(audit.images); ++i)
        if (audit.images[i].handle && audit.images[i].id == id) return &audit.images[i];
    return NULL;
}

static struct live_memory *by_memory(VkDeviceMemory memory)
{
    for (size_t i = 0; i < ARRAY_COUNT(audit.memory); ++i)
        if (audit.memory[i].handle == memory) return &audit.memory[i];
    REQUIRE(false);
    return NULL;
}

static struct live_memory *memory_id(unsigned id)
{
    for (size_t i = 0; i < ARRAY_COUNT(audit.memory); ++i)
        if (audit.memory[i].handle && audit.memory[i].id == id) return &audit.memory[i];
    return NULL;
}

static bool ordinary_type(uint32_t index)
{
    return !(audit.physical_memory.memoryTypes[index].propertyFlags &
             (VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT));
}

static struct live_image describe_image(VkDevice device, VkImage image, const VkImageCreateInfo *ci)
{
    VkMemoryDedicatedRequirements dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 req = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dedicated};
    const VkImageMemoryRequirementsInfo2 info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = image,
    };
    audit.requirements(device, &info, &req);
    const bool sampled = ci->usage == (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    REQUIRE(req.memoryRequirements.size && req.memoryRequirements.alignment);
    const bool eligible = sampled && ci->tiling == VK_IMAGE_TILING_OPTIMAL && ci->samples == VK_SAMPLE_COUNT_1_BIT &&
        !(ci->flags & ~(VkImageCreateFlags)VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) && !ci->pNext &&
        !dedicated.requiresDedicatedAllocation && !dedicated.prefersDedicatedAllocation &&
        req.memoryRequirements.size <= SMALL_LIMIT && req.memoryRequirements.alignment <= SMALL_LIMIT;
    return (struct live_image){.handle = image, .req = req.memoryRequirements, .sampled = sampled, .eligible = eligible};
}

static VKAPI_ATTR VkResult VKAPI_CALL audit_allocate(VkDevice vk, const VkMemoryAllocateInfo *info,
                                                     const VkAllocationCallbacks *callbacks, VkDeviceMemory *out)
{
    const VkResult result = audit.allocate(vk, info, callbacks, out);
    if (result == VK_SUCCESS) {
        REQUIRE(info->memoryTypeIndex < audit.physical_memory.memoryTypeCount);
        struct live_memory *m = by_memory(VK_NULL_HANDLE);
        *m = (struct live_memory){.handle = *out, .bytes = info->allocationSize, .type = info->memoryTypeIndex,
            .id = ++audit.allocations, .ordinary = !info->pNext && ordinary_type(info->memoryTypeIndex)};
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL audit_free(VkDevice vk, VkDeviceMemory memory, const VkAllocationCallbacks *callbacks)
{
    if (memory) {
        struct live_memory *m = by_memory(memory);
        REQUIRE(!m->images); // Every VkImage bound to it had to be destroyed first.
        *m = (struct live_memory){0};
        ++audit.frees;
    }
    audit.free(vk, memory, callbacks);
}

static VKAPI_ATTR VkResult VKAPI_CALL audit_create(VkDevice vk, const VkImageCreateInfo *ci,
                                                   const VkAllocationCallbacks *callbacks, VkImage *out)
{
    const VkResult result = audit.create_image(vk, ci, callbacks, out);
    if (result == VK_SUCCESS) {
        struct live_image *i = by_image(VK_NULL_HANDLE);
        *i = describe_image(vk, *out, ci);
        i->id = ++audit.creates;
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL audit_destroy(VkDevice vk, VkImage image, const VkAllocationCallbacks *callbacks)
{
    audit.destroy_image(vk, image, callbacks);
    if (image) {
        struct live_image *i = by_image(image);
        if (i->memory) {
            struct live_memory *m = memory_id(i->memory);
            REQUIRE(m && m->images);
            --m->images;
        }
        *i = (struct live_image){0};
        ++audit.destroys;
    }
}

static void record_bind(VkImage image, VkDeviceMemory memory, VkDeviceSize offset)
{
    struct live_image *i = by_image(image);
    struct live_memory *m = by_memory(memory);
    REQUIRE(!i->memory && (i->req.memoryTypeBits & (UINT32_C(1) << m->type)));
    REQUIRE(offset % i->req.alignment == 0 && offset <= m->bytes && i->req.size <= m->bytes - offset);
    const bool page = m->ordinary && i->eligible && m->bytes > i->req.size;
    REQUIRE(!m->page || page);
    if (page) {
        REQUIRE(expects_slab && !m->buffer && m->bytes <= PAGE_BYTES);
        m->page = true;
        VkDeviceSize bytes = 0;
        for (size_t n = 0; n < ARRAY_COUNT(audit.memory); ++n)
            if (audit.memory[n].page) bytes += audit.memory[n].bytes;
        REQUIRE(bytes <= POOL_BYTES);
        if (bytes > audit.peak_page_bytes) audit.peak_page_bytes = bytes;
    } else {
        REQUIRE(!offset && !m->images);
    }
    for (size_t n = 0; n < ARRAY_COUNT(audit.images); ++n) {
        const struct live_image *other = &audit.images[n];
        if (other->memory != m->id) continue;
        REQUIRE(offset + i->req.size <= other->offset || other->offset + other->req.size <= offset);
    }
    ++m->images;
    i->memory = m->id;
    i->offset = offset;
}

static VKAPI_ATTR VkResult VKAPI_CALL audit_bind(VkDevice vk, VkImage image, VkDeviceMemory memory, VkDeviceSize offset)
{
    const VkResult result = audit.bind(vk, image, memory, offset);
    if (result == VK_SUCCESS) record_bind(image, memory, offset);
    return result;
}

static VkResult forward_bind2(PFN_vkBindImageMemory2 fn, VkDevice vk, uint32_t count, const VkBindImageMemoryInfo *info)
{
    const VkResult result = fn(vk, count, info);
    if (result == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i) record_bind(info[i].image, info[i].memory, info[i].memoryOffset);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL audit_bind2(VkDevice vk, uint32_t count, const VkBindImageMemoryInfo *info)
{
    return forward_bind2(audit.bind2, vk, count, info);
}

static VKAPI_ATTR VkResult VKAPI_CALL audit_bind2_khr(VkDevice vk, uint32_t count, const VkBindImageMemoryInfo *info)
{
    return forward_bind2(audit.bind2_khr, vk, count, info);
}

static VKAPI_ATTR VkResult VKAPI_CALL audit_bind_buffer(VkDevice vk, VkBuffer buffer, VkDeviceMemory mem, VkDeviceSize offset)
{
    const VkResult result = audit.bind_buffer(vk, buffer, mem, offset);
    if (result == VK_SUCCESS) {
        struct live_memory *m = by_memory(mem);
        REQUIRE(!m->page);
        m->buffer = true;
    }
    return result;
}

static VKAPI_ATTR void VKAPI_CALL audit_copy(VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout,
                                             uint32_t count, const VkBufferImageCopy *regions)
{
    const struct live_image *i = by_image(dst);
    if (i->sampled) {
        REQUIRE(audit.copy_calls < ARRAY_COUNT(audit.copy_ids));
        audit.copy_ids[audit.copy_calls++] = i->id;
        audit.copies += count;
    }
    audit.copy(cmd, src, dst, layout, count, regions);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL audit_proc(VkDevice vk, const char *name)
{
    const PFN_vkVoidFunction real = audit.device->get_device_proc(vk, name);
    if (!real) return NULL;
#define WRAP(vulkan, member, wrapper, type) \
    if (!strcmp(name, "vk" #vulkan)) { audit.member = (type)real; return (PFN_vkVoidFunction)wrapper; }
    WRAP(AllocateMemory, allocate, audit_allocate, PFN_vkAllocateMemory)
    WRAP(FreeMemory, free, audit_free, PFN_vkFreeMemory)
    WRAP(CreateImage, create_image, audit_create, PFN_vkCreateImage)
    WRAP(DestroyImage, destroy_image, audit_destroy, PFN_vkDestroyImage)
    WRAP(BindImageMemory, bind, audit_bind, PFN_vkBindImageMemory)
    WRAP(BindImageMemory2, bind2, audit_bind2, PFN_vkBindImageMemory2)
    WRAP(BindImageMemory2KHR, bind2_khr, audit_bind2_khr, PFN_vkBindImageMemory2)
    WRAP(BindBufferMemory, bind_buffer, audit_bind_buffer, PFN_vkBindBufferMemory)
    WRAP(CmdCopyBufferToImage, copy, audit_copy, PFN_vkCmdCopyBufferToImage)
#undef WRAP
    return real;
}

static VkDeviceSize audit_seam(void)
{
    VkDeviceSize committed = 0;
    for (size_t i = 0; i < ARRAY_COUNT(audit.memory); ++i) {
        const struct live_memory *m = &audit.memory[i];
        if (!m->page) continue;
        REQUIRE(m->handle && m->images && !m->buffer);
        committed += m->bytes;
    }
    REQUIRE(committed <= POOL_BYTES);
    return committed;
}

static void audit_empty(void)
{
    REQUIRE(audit_seam() == 0 && audit.allocations == audit.frees && audit.creates == audit.destroys);
    for (size_t i = 0; i < AUDIT_SLOTS; ++i) REQUIRE(!audit.images[i].handle && !audit.memory[i].handle);
}
