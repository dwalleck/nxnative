// DiagPassiveFull: 1024-square BC4 fits same-draw handoff; 1536-square BC4 exceeds headroom.
// Only the storage shape and release/reacquire order come from the archive, not contents.
enum { BC_MIPS = 11 };
static const VkImageSubresourceRange bc_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, BC_MIPS, 0, 1};
struct bc_slot {
    VkImage image;
    VkImageView view;
    VkDeviceMemory memory;
    VkDeviceSize charge;
    unsigned pool; // zero until an upload into this image completes
};

static void bc_allocate(const struct device *dev, unsigned side, struct bc_slot *s) {
    DEVICE((*dev), vkCreateImage); DEVICE((*dev), vkGetImageMemoryRequirements); DEVICE((*dev), vkAllocateMemory);
    DEVICE((*dev), vkBindImageMemory); DEVICE((*dev), vkCreateImageView);
    const VkImageCreateInfo ci = {.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType=VK_IMAGE_TYPE_2D,
        .format=VK_FORMAT_BC4_UNORM_BLOCK, .extent={side,side,1}, .mipLevels=BC_MIPS, .arrayLayers=1,
        .samples=VK_SAMPLE_COUNT_1_BIT, .usage=VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VK(vkCreateImage(dev->device, &ci, NULL, &s->image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev->device, s->image, &req);
    const VkMemoryAllocateInfo ai = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=req.size, .memoryTypeIndex=device_type(&dev->memory, req.memoryTypeBits)};
    VK(vkAllocateMemory(dev->device, &ai, NULL, &s->memory));
    VK(vkBindImageMemory(dev->device, s->image, s->memory, 0));
    s->charge = req.size;
    const VkImageViewCreateInfo vi = {.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image=s->image,
        .viewType=VK_IMAGE_VIEW_TYPE_2D, .format=ci.format, .subresourceRange=bc_range,
        .components={VK_COMPONENT_SWIZZLE_R,VK_COMPONENT_SWIZZLE_R,VK_COMPONENT_SWIZZLE_R,VK_COMPONENT_SWIZZLE_R}};
    VK(vkCreateImageView(dev->device, &vi, NULL, &s->view));
}

static void bc_release(const struct device *dev, struct bc_slot *s) {
    DEVICE((*dev), vkDestroyImageView); DEVICE((*dev), vkDestroyImage); DEVICE((*dev), vkFreeMemory);
    vkDestroyImageView(dev->device, s->view, NULL);
    vkDestroyImage(dev->device, s->image, NULL);
    vkFreeMemory(dev->device, s->memory, NULL);
    *s = (struct bc_slot){0};
}

static VkShaderModule bc_shader(const struct device *dev, const char *path) {
    DEVICE((*dev), vkCreateShaderModule);
    FILE *file = NULL;
    if (fopen_s(&file, path, "rb") || fseek(file, 0, SEEK_END)) fail("cannot open sampled-reuse SPIR-V");
    long size = ftell(file);
    if (size <= 0 || size > 65536 || size % 4 || fseek(file, 0, SEEK_SET)) fail("invalid sampled-reuse SPIR-V length");
    uint32_t *code = malloc((size_t)size);
    if (!code || fread(code, 1, (size_t)size, file) != (size_t)size) fail("cannot read sampled-reuse SPIR-V");
    fclose(file);
    VkShaderModule module;
    const VkShaderModuleCreateInfo ci = {.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize=(size_t)size, .pCode=code};
    VK(vkCreateShaderModule(dev->device, &ci, NULL, &module));
    free(code);
    return module;
}

static void probe_sampled_reuse(const char *shader_path, unsigned side) {
    struct device d;
    open_device(&d, BC_SAMPLING);
    printf("BC4 RRRR extent=%ux%u mips=%u\n", side, side, BC_MIPS);
    DEVICE(d, vkCreateBuffer); DEVICE(d, vkGetBufferMemoryRequirements); DEVICE(d, vkAllocateMemory);
    DEVICE(d, vkBindBufferMemory); DEVICE(d, vkMapMemory); DEVICE(d, vkCreateSampler);
    DEVICE(d, vkCreateDescriptorSetLayout); DEVICE(d, vkCreateDescriptorPool); DEVICE(d, vkAllocateDescriptorSets);
    DEVICE(d, vkCreatePipelineLayout); DEVICE(d, vkCreateComputePipelines); DEVICE(d, vkDestroyShaderModule);
    DEVICE(d, vkCreateCommandPool); DEVICE(d, vkAllocateCommandBuffers); DEVICE(d, vkCreateFence);
    DEVICE(d, vkUpdateDescriptorSets); DEVICE(d, vkResetCommandPool); DEVICE(d, vkBeginCommandBuffer);
    DEVICE(d, vkCmdPipelineBarrier); DEVICE(d, vkCmdCopyBufferToImage); DEVICE(d, vkCmdBindPipeline);
    DEVICE(d, vkCmdBindDescriptorSets); DEVICE(d, vkCmdPushConstants); DEVICE(d, vkCmdDispatch);
    DEVICE(d, vkEndCommandBuffer); DEVICE(d, vkQueueSubmit); DEVICE(d, vkWaitForFences); DEVICE(d, vkResetFences);
    DEVICE(d, vkDestroyFence); DEVICE(d, vkDestroyCommandPool); DEVICE(d, vkDestroyPipeline);
    DEVICE(d, vkDestroyPipelineLayout); DEVICE(d, vkDestroyDescriptorPool); DEVICE(d, vkDestroyDescriptorSetLayout);
    DEVICE(d, vkDestroySampler); DEVICE(d, vkUnmapMemory); DEVICE(d, vkDestroyBuffer); DEVICE(d, vkFreeMemory);

    // One guarded mapped guest-output proxy followed by a private persistent upload snapshot.
    // Keeping these bytes is part of the fixture's budget, not a free game-side equality proof.
    VkBufferImageCopy regions[BC_MIPS];
    uint32_t starts[BC_MIPS], pixels = 0, bytes = 0;
    for (unsigned m = 0; m < BC_MIPS; ++m) {
        const unsigned n = side >> m, blocks = (n + 3) / 4;
        starts[m] = 1 + pixels;
        regions[m] = (VkBufferImageCopy){.bufferOffset=bytes, .imageExtent={n,n,1},
            .imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,m,0,1}};
        bytes += blocks * blocks * 8;
        pixels += n * n;
    }
    const unsigned output_bytes = (pixels + 2) * 4, stage = (output_bytes + 7u) & ~7u;
    VkBuffer buffer;
    const VkBufferCreateInfo bi = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size=stage+bytes,
        .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VK(vkCreateBuffer(d.device, &bi, NULL, &buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(d.device, buffer, &req);
    const VkMemoryAllocateInfo ai = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=req.size, .memoryTypeIndex=coherent_type(&d.memory, req.memoryTypeBits)};
    if (ai.memoryTypeIndex == UINT32_MAX) fail("no coherent readback memory for BC4 fixture");
    VkDeviceMemory buffer_mem;
    VK(vkAllocateMemory(d.device, &ai, NULL, &buffer_mem));
    VK(vkBindBufferMemory(d.device, buffer, buffer_mem, 0));
    void *mapped;
    VK(vkMapMemory(d.device, buffer_mem, 0, VK_WHOLE_SIZE, 0, &mapped));
    uint32_t *out = mapped;
    uint8_t *snapshot = (uint8_t *)mapped + stage;
    for (unsigned m = 0; m < BC_MIPS; ++m) regions[m].bufferOffset += stage;

    VkSampler sampler;
    const VkSamplerCreateInfo si = {.sType=VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .maxLod=BC_MIPS-1};
    VK(vkCreateSampler(d.device, &si, NULL, &sampler));
    const VkDescriptorSetLayoutBinding binds[] = {{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL},
        {1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,NULL}};
    const VkDescriptorSetLayoutCreateInfo li = {.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=2,.pBindings=binds};
    VkDescriptorSetLayout layout;
    VK(vkCreateDescriptorSetLayout(d.device, &li, NULL, &layout));
    const VkDescriptorPoolSize sizes[] = {{binds[0].descriptorType,1},{binds[1].descriptorType,1}};
    const VkDescriptorPoolCreateInfo dpi = {.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=1,.poolSizeCount=2,.pPoolSizes=sizes};
    VkDescriptorPool dp;
    VK(vkCreateDescriptorPool(d.device, &dpi, NULL, &dp));
    VkDescriptorSet set;
    const VkDescriptorSetAllocateInfo sai = {.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=dp,.descriptorSetCount=1,.pSetLayouts=&layout};
    VK(vkAllocateDescriptorSets(d.device, &sai, &set));
    const VkPushConstantRange pc = {VK_SHADER_STAGE_COMPUTE_BIT,0,8};
    VkPipelineLayout pl;
    const VkPipelineLayoutCreateInfo pli = {.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&layout,.pushConstantRangeCount=1,.pPushConstantRanges=&pc};
    VK(vkCreatePipelineLayout(d.device, &pli, NULL, &pl));
    VkShaderModule module = bc_shader(&d, shader_path);
    VkPipeline pipe;
    const VkComputePipelineCreateInfo cpi = {.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,.layout=pl,
        .stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=module,.pName="main"}};
    VK(vkCreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &cpi, NULL, &pipe));
    vkDestroyShaderModule(d.device, module, NULL);
    VkCommandPool cp;
    const VkCommandPoolCreateInfo pci = {.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=d.family};
    VK(vkCreateCommandPool(d.device, &pci, NULL, &cp));
    VkCommandBuffer cmd;
    const VkCommandBufferAllocateInfo cai = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=cp,.commandBufferCount=1};
    VK(vkAllocateCommandBuffers(d.device, &cai, &cmd));
    VkFence fence;
    const VkFenceCreateInfo fi = {.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(d.device, &fi, NULL, &fence));

    static const char *const modes[] = {"fresh", "storage-only", "byte-proven"};
    static const char *const cases[] = {"cold", "unchanged", "last-mip-write", "pool-recreated", "after-pressure"};
    uint8_t *guest = VirtualAlloc(NULL, bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (!guest) fail("cannot reserve guest pool address");
    for (unsigned mode = 0; mode < 3; ++mode) {
        struct bc_slot slot = {0};
        unsigned pool = 0, allocs = 0, uploads = 0;
        VkDeviceSize peak = 0;
        for (unsigned step = 0; step < 5; ++step) {
            if (step == 0 || step == 3) {
                if (step && !VirtualFree(guest, bytes, MEM_DECOMMIT)) fail("pool teardown failed");
                if (VirtualAlloc(guest, bytes, MEM_COMMIT, PAGE_READWRITE) != guest) fail("pool recreation failed");
                ++pool;
                for (unsigned b = 0; b < bytes; b += 8) guest[b] = (uint8_t)(b / 8 * 37u + 11);
                if (step) guest[bytes-8] ^= 0xff; // deliberately identical bytes across the lifetime boundary
            } else if (step == 2) {
                DWORD old;
                if (!VirtualProtect(guest, bytes, PAGE_READWRITE, &old)) fail("guest mutation failed");
                guest[bytes-8] ^= 0xff; // endpoint 0 of the last block of mip 10
            }
            DWORD old;
            if (!VirtualProtect(guest, bytes, PAGE_READONLY, &old)) fail("cannot protect sampled guest source");
            const int fresh = !slot.image;
            if (fresh) { bc_allocate(&d, side, &slot); ++allocs; }
            if (peak < slot.charge) peak = slot.charge;
            const int upload = mode != 2 || slot.pool != pool || memcmp(snapshot, guest, bytes) != 0;
            if (fresh != (!mode || step == 0 || step == 4) || upload != (mode != 2 || step != 1))
                fail("unexpected allocation/content reuse decision");
            if (upload) memcpy(snapshot, guest, bytes);
            // A non-grey sentinel cannot be a legal RRRR pixel. Do not accept a previous pass's output.
            for (unsigned i = 0; i < pixels + 2; ++i) out[i] = 0x12345678;
            const VkDescriptorImageInfo ii = {sampler,slot.view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkDescriptorBufferInfo db = {buffer,0,output_bytes};
            const VkWriteDescriptorSet writes[] = {
                {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=set,.dstBinding=0,.descriptorCount=1,.descriptorType=binds[0].descriptorType,.pImageInfo=&ii},
                {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=set,.dstBinding=1,.descriptorCount=1,.descriptorType=binds[1].descriptorType,.pBufferInfo=&db}};
            vkUpdateDescriptorSets(d.device, 2, writes, 0, NULL);
            VK(vkResetCommandPool(d.device, cp, 0));
            const VkCommandBufferBeginInfo begin = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            VK(vkBeginCommandBuffer(cmd, &begin));
            if (upload) {
                VkImageMemoryBarrier bar = {.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask=fresh ? 0 : VK_ACCESS_SHADER_READ_BIT,.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
                    .oldLayout=fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    .newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,.image=slot.image,.subresourceRange=bc_range,
                    .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED};
                vkCmdPipelineBarrier(cmd, fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &bar);
                vkCmdCopyBufferToImage(cmd, buffer, slot.image, bar.newLayout, BC_MIPS, regions);
                ++uploads;
                bar.oldLayout = bar.newLayout; bar.newLayout = ii.imageLayout;
                bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &bar);
            }
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
            for (unsigned m = 0; m < BC_MIPS; ++m) {
                const unsigned args[] = {m,starts[m]}, groups = ((side >> m) + 15) / 16;
                vkCmdPushConstants(cmd, pl, pc.stageFlags, 0, sizeof args, args);
                vkCmdDispatch(cmd, groups, groups, 1);
            }
            const VkMemoryBarrier host = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
            VK(vkEndCommandBuffer(cmd));
            const VkSubmitInfo sub = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&cmd};
            VK(vkQueueSubmit(d.queue, 1, &sub, fence));
            VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_C(5000000000)));
            VK(vkResetFences(d.device, 1, &fence));
            slot.pool = pool;
            if (out[0] != 0x12345678 || out[pixels+1] != 0x12345678) fail("guest-output guard modified");
            for (unsigned m = 0; m < BC_MIPS; ++m) {
                const unsigned n = side >> m, blocks = (n + 3) / 4;
                const uint8_t *src = guest + (regions[m].bufferOffset - stage);
                for (unsigned y = 0; y < n; ++y) for (unsigned x = 0; x < n; ++x) {
                    const uint32_t red = src[8 * ((y/4) * blocks + x/4)];
                    if (out[starts[m] + y*n+x] != red * UINT32_C(0x01010101)) {
                        fprintf(stderr,"%s/%s: pixel mismatch mip=%u x=%u y=%u\n", modes[mode],cases[step],m,x,y);
                        fail("sampled output differs from BC4 endpoint oracle");
                    }
                }
            }
            printf("%s/%s allocations=%d uploads=%d pixels_ok=%u guards_ok=2\n", modes[mode],cases[step],fresh,upload,pixels);
            // One completed image at most. No donor may survive zero headroom, even with identical bytes.
            const VkDeviceSize available = step == 3 ? 0 : 2 * MIB;
            if (!mode || slot.charge > available || step == 4) bc_release(&d, &slot);
        }
        if (!VirtualFree(guest, bytes, MEM_DECOMMIT)) fail("pool teardown failed");
        printf("%s image_allocs=%u image_uploads=%u upload_bytes=%u peak_image_bytes=%" PRIu64 " staging_bytes=%u\n",
            modes[mode],allocs,uploads,uploads*bytes,(uint64_t)peak,bytes);
    }
    if (!VirtualFree(guest, 0, MEM_RELEASE)) fail("guest pool release failed");
    vkDestroyFence(d.device, fence, NULL); vkDestroyCommandPool(d.device, cp, NULL);
    vkDestroyPipeline(d.device, pipe, NULL); vkDestroyPipelineLayout(d.device, pl, NULL);
    vkDestroyDescriptorPool(d.device, dp, NULL); vkDestroyDescriptorSetLayout(d.device, layout, NULL);
    vkDestroySampler(d.device, sampler, NULL); vkUnmapMemory(d.device, buffer_mem);
    vkDestroyBuffer(d.device, buffer, NULL); vkFreeMemory(d.device, buffer_mem, NULL);
    close_device(&d);
}
