// Fixture only. Compile the pinned renderer into this TU to exchange its inactive slots,
// not the game's descriptors. Real prepare/upload/dispatch/fence/guest writeback in both arms.
#include "m4_draw.c"
#include <inttypes.h>
#include "two.h"
#include "arraylast.h"
#include "four.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"handoff:%d: %s\n",__LINE__,#x); exit(1); } } while (0)
static void vk_ok(VkResult r, const char *step) {
    if (r != VK_SUCCESS) { fprintf(stderr,"%s: Vulkan %d\n",step ? step : "Vulkan",r); exit(1); }
}
static struct dm_m4_device dev;
static struct dm_m4_draw_requirements req;
static HMODULE loader;
#define IP(name) ((PFN_vk##name)dev.get_instance_proc(dev.instance,"vk" #name))
#define DP(name) ((PFN_vk##name)dev.get_device_proc(dev.device,"vk" #name))
static void open_gpu(void) {
    const char *step=NULL;
    const struct dm_m4_draw_capabilities cs={.stage=VK_SHADER_STAGE_COMPUTE_BIT};
    VkResult r=dm_m4_draw_requirements_init(&req,DM_M4_DRAW_BC,&cs,1,&step); vk_ok(r,step);
    loader=LoadLibraryExW(L"vulkan-1.dll",NULL,LOAD_LIBRARY_SEARCH_SYSTEM32); CHECK(loader);
    dev.get_instance_proc=(PFN_vkGetInstanceProcAddr)GetProcAddress(loader,"vkGetInstanceProcAddr"); CHECK(dev.get_instance_proc);
    const VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_2};
    const VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
    vk_ok(IP(CreateInstance)(&ici,NULL,&dev.instance),"instance");
    uint32_t count=0; vk_ok(IP(EnumeratePhysicalDevices)(dev.instance,&count,NULL),"device count");
    VkPhysicalDevice gpus[16]; CHECK(count && count<=16);
    vk_ok(IP(EnumeratePhysicalDevices)(dev.instance,&count,gpus),"devices");
    for (unsigned i=0;i<count;++i) {
        VkPhysicalDeviceDriverProperties drv={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p={.sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,.pNext=&drv};
        IP(GetPhysicalDeviceProperties2)(gpus[i],&p);
        if (drv.driverID!=VK_DRIVER_ID_NVIDIA_PROPRIETARY) continue;
        CHECK(!dev.physical); dev.physical=gpus[i]; printf("GPU %s %s\n",p.properties.deviceName,drv.driverInfo);
    }
    CHECK(dev.physical); count=0; IP(GetPhysicalDeviceQueueFamilyProperties)(dev.physical,&count,NULL);
    VkQueueFamilyProperties fam[64]; CHECK(count && count<=64);
    IP(GetPhysicalDeviceQueueFamilyProperties)(dev.physical,&count,fam);
    for (dev.queue_family=0;dev.queue_family<count;++dev.queue_family)
        if ((fam[dev.queue_family].queueFlags & (VK_QUEUE_GRAPHICS_BIT|VK_QUEUE_COMPUTE_BIT))==(VK_QUEUE_GRAPHICS_BIT|VK_QUEUE_COMPUTE_BIT)) break;
    CHECK(dev.queue_family<count);
    float priority=1; const VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=dev.queue_family,.queueCount=1,.pQueuePriorities=&priority};
    const VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&q,
        .pNext=req.requirements.device_create_next,.enabledExtensionCount=req.requirements.extension_count,
        .ppEnabledExtensionNames=req.requirements.extensions,.pEnabledFeatures=req.requirements.enabled_features};
    vk_ok(IP(CreateDevice)(dev.physical,&dci,NULL,&dev.device),"device"); dev.get_device_proc=IP(GetDeviceProcAddr);
    DP(GetDeviceQueue)(dev.device,dev.queue_family,0,&dev.queue); CHECK(dev.queue);
}

enum texture { SMALL, BIG, RGBA, R16, N_TEXTURES };
static struct dm_m4_draw_sampled_image images[]={
    {.format=VK_FORMAT_BC4_UNORM_BLOCK,.width=1024,.height=1024,.level_count=11,.components={3,3,3,3}},
    {.format=VK_FORMAT_BC4_UNORM_BLOCK,.width=2048,.height=2048,.level_count=12,.components={3,3,3,3}},
    {.format=VK_FORMAT_R16G16B16A16_SFLOAT,.width=512,.height=512,.level_count=1,.components={3,4,5,6}},
    {.format=VK_FORMAT_R16_UNORM,.width=1360,.height=1000,.level_count=1,.array_layers=8,.components={3,3,3,2}}};
static struct dm_m4_draw_pixels planes[N_TEXTURES][12];
static unsigned layers(unsigned t) { return images[t].array_layers ? images[t].array_layers : 1; }
static unsigned mip_bytes(unsigned t,unsigned mip) {
    unsigned w=images[t].width>>mip,h=images[t].height>>mip;
    return t<=BIG ? ((w+3)/4)*((h+3)/4)*8 : w*h*(t==R16 ? 2u : 8u);
}
static void init_planes(void) {
    for(unsigned t=0;t<N_TEXTURES;++t) {
        images[t].levels=planes[t]; images[t].sampler=(VkSamplerCreateInfo){.sType=VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,.maxLod=15};
        for(unsigned i=0;i<images[t].level_count*layers(t);++i) {
            unsigned n=mip_bytes(t,i%images[t].level_count); void *p=calloc(1,n); CHECK(p);
            planes[t][i]=(struct dm_m4_draw_pixels){p,n,0};
        }
    }
}
// Change both corners of every plane between dispatches. Leave all BC selectors at endpoint zero.
static void paint(unsigned t,unsigned pass,uint32_t *expected) {
    for (unsigned i=0;i<images[t].level_count*layers(t);++i) {
        uint8_t *p=(uint8_t *)planes[t][i].data; size_t n=planes[t][i].size; unsigned unit=t==R16?2:8;
        for(unsigned j=0;j<2;++j) {
            uint8_t v=(uint8_t)(13+pass*29+t*17+i*11+j*7); uint8_t *at=p+(j?n-unit:0);
            uint32_t val=v*UINT32_C(0x01010101);
            if(t<=BIG) *at=v;
            else if(t==R16) { uint16_t u=(uint16_t)(v*257u); memcpy(at,&u,2); val|=0xff000000; }
            else {
                uint16_t half[4]; val=0;
                for(unsigned c=0;c<4;++c) { unsigned bit=((unsigned)v>>c)&1; half[c]=(uint16_t)(bit*0x3c00u); val|=(bit*255u)<<(8*c); }
                memcpy(at,half,8);
            }
            expected[2*i+j]=val;
        }
        if(n==unit) expected[2*i]=expected[2*i+1];
    }
}
struct program { struct dm_m4_shader cs; struct dm_m4_shader_binding recipe[5]; };
static void make_program(struct program *p,unsigned n,int array_last,const uint32_t *spv,size_t size) {
    p->cs=(struct dm_m4_shader){.stage=VK_SHADER_STAGE_COMPUTE_BIT,.binding_count=n+1,.bindings=p->recipe,.local={1,1,1}};
    VkDescriptorSetLayoutBinding bindings[5];
    for(unsigned i=0;i<=n;++i) {
        if(i==n) p->recipe[i]=(struct dm_m4_shader_binding){.binding=5,.count=1,.descriptor_type=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.source=DM_M4_SHADER_SBUF,.sbuf={.flags=1}};
        else p->recipe[i]=(struct dm_m4_shader_binding){.binding=1+i,.count=1,.descriptor_type=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,.source=DM_M4_SHADER_TEXTURE,.image={.type=(array_last && i+1==n)?0x103u:3u,.tbx=-1}};
        bindings[i]=(VkDescriptorSetLayoutBinding){p->recipe[i].binding,p->recipe[i].descriptor_type,1,p->cs.stage,NULL};
    }
    const VkDescriptorSetLayoutCreateInfo li={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=n+1,.pBindings=bindings};
    vk_ok(DP(CreateDescriptorSetLayout)(dev.device,&li,NULL,&p->cs.set_layout),"set layout");
    const VkShaderModuleCreateInfo ci={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=size,.pCode=spv};
    vk_ok(DP(CreateShaderModule)(dev.device,&ci,NULL,&p->cs.module),"shader");
}

static struct dm_m4_draw *draw;
static PFN_vkCreateImage orig_create;
static PFN_vkCmdCopyBufferToImage orig_copy;
static PFN_vkWaitForFences orig_wait;
static unsigned births, small_births, uploads, uploaded_mask;
static uint64_t upload_bytes;
static VKAPI_ATTR VkResult VKAPI_CALL count_create(VkDevice device,const VkImageCreateInfo *ci,const VkAllocationCallbacks *cb,VkImage *out) {
    VkResult r=orig_create(device,ci,cb,out);
    if(r==VK_SUCCESS && (ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT)) { ++births; small_births+=ci->format==images[SMALL].format && ci->extent.width==1024; }
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL bounded_wait(VkDevice device,uint32_t n,const VkFence *f,VkBool32 all,uint64_t ns) {
    return orig_wait(device,n,f,all,ns<5000000000ull ? ns : 5000000000ull);
}
static VKAPI_ATTR void VKAPI_CALL count_copy(VkCommandBuffer cmd,VkBuffer src,VkImage img,VkImageLayout layout,uint32_t count,const VkBufferImageCopy *r) {
    unsigned i=0; while(i<draw->sample_count && draw->samples[i].image.image!=img) ++i;
    CHECK(i<draw->sample_count && !(uploaded_mask & (1u<<i))); uploaded_mask|=1u<<i;
    const struct draw_image *im=&draw->samples[i].image; unsigned t=0;
    while(t<N_TEXTURES && !sample_view_equal(im,&images[t])) ++t;
    CHECK(t<N_TEXTURES && count==images[t].level_count);
    for(unsigned m=0;m<count;++m) {
        CHECK(r[m].imageSubresource.mipLevel==m && !r[m].imageSubresource.baseArrayLayer && r[m].imageSubresource.layerCount==layers(t));
        CHECK(!r[m].imageOffset.x && !r[m].imageOffset.y && !r[m].imageOffset.z && r[m].imageExtent.depth==1);
        CHECK(r[m].imageExtent.width==(images[t].width>>m) && r[m].imageExtent.height==(images[t].height>>m));
        upload_bytes+=(uint64_t)mip_bytes(t,m)*layers(t);
    }
    ++uploads; orig_copy(cmd,src,img,layout,count,r);
}

// One BC4 donor, no extra slot/bytes. Before the next completed-to-new dispatch,
// move its inactive storage to its upcoming binding, releasing the other (at least
// as large) eager victim first. Never move keys with content proofs or active descriptors.
static unsigned handoff(const unsigned *ts,unsigned n) {
    for(unsigned dst=1;dst<n && dst<draw->sample_slots;++dst) {
        if(ts[dst]!=SMALL) continue;
        for(unsigned src=0;src<dst;++src) {
            struct draw_sample *a=&draw->samples[src],*b=&draw->samples[dst];
            if(a->resident || b->resident || a->key.generation || b->key.generation || !b->image.view ||
               b->image.allocation_size<a->image.allocation_size || ts[src]==SMALL ||
               !reusable_sample_image(&a->image,&images[SMALL],VK_IMAGE_ASPECT_COLOR_BIT,VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT|VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) continue;
            swap_sample_slots(draw,src,dst); return 1;
        }
    }
    return 0;
}
// A draw serial can cover multiple fenced compute submissions. Keep only physical
// storage for one intervening dispatch; the allocator still charges it while idle.
enum policy { BASELINE, SAME_DISPATCH, SERIAL, PRESSURE, NEW_SERIAL };
static struct draw_image spare;
static unsigned spare_serial, offers, pressure_drops, serial_drops;
static VkDeviceSize budget, peak_spare;
static PFN_vkAllocateMemory orig_alloc;
static void drop_spare(void) {
    CHECK(spare.view && draw->sample_image_bytes>=spare.allocation_size);
    draw->sample_image_bytes-=spare.allocation_size;
    destroy_image(draw,&spare);
}
static VKAPI_ATTR VkResult VKAPI_CALL budget_alloc(VkDevice device,const VkMemoryAllocateInfo *ci,
                                                  const VkAllocationCallbacks *cb,VkDeviceMemory *out) {
    // Conservatively shed the donor even for unrelated buffer allocations.
    if(spare.view && (draw->sample_image_bytes>budget || ci->allocationSize>budget-draw->sample_image_bytes)) {
        drop_spare(); ++pressure_drops;
    }
    return orig_alloc(device,ci,cb,out);
}
static int eager(const struct draw_sample *s) {
    return !s->resident && !s->snapshot && !s->key.generation && !s->upload && !s->pixels;
}
static unsigned serial_handoff(const unsigned *ts,unsigned n,unsigned serial) {
    const VkFormatFeatureFlags features=VK_FORMAT_FEATURE_TRANSFER_DST_BIT|VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if(spare.view) {
        if(serial!=spare_serial) { drop_spare(); ++serial_drops; }
        else {
            for(unsigned i=0;i<n && i<draw->sample_slots;++i) {
                struct draw_sample *s=&draw->samples[i];
                if(ts[i]!=SMALL || !eager(s) || !reusable_sample_image(&spare,&images[ts[i]],VK_IMAGE_ASPECT_COLOR_BIT,features)) continue;
                unindex_sample(draw,s);
                draw->sample_image_bytes-=s->image.allocation_size;
                destroy_image(draw,&s->image);
                s->image=spare; spare=(struct draw_image){0};
                return 1;
            }
            drop_spare(); // no compatible request in the following submission
        }
    }
    for(unsigned i=0;i<n;++i) if(ts[i]==SMALL) return 0;
    if(draw->sample_image_bytes>budget) return 0;
    for(unsigned i=0;i<n && i<draw->sample_slots;++i) {
        struct draw_sample *s=&draw->samples[i];
        if(!eager(s) || s->image.allocation_size>2u*1024*1024 ||
           !reusable_sample_image(&s->image,&images[SMALL],VK_IMAGE_ASPECT_COLOR_BIT,features)) continue;
        unindex_sample(draw,s);
        spare=s->image; s->image=(struct draw_image){0};
        spare_serial=serial; ++offers;
        if(peak_spare<spare.allocation_size) peak_spare=spare.allocation_size;
        break;
    }
    return 0;
}
static void leg(enum policy mode,int positive,struct program *programs) {
    const char *why=NULL; VkResult r=dm_m4_draw_create(&draw,&dev,&req,&why); vk_ok(r,why);
    orig_create=draw->CreateImage; draw->CreateImage=count_create;
    orig_copy=draw->CmdCopyBufferToImage; draw->CmdCopyBufferToImage=count_copy;
    orig_wait=draw->WaitForFences; draw->WaitForFences=bounded_wait;
    orig_alloc=draw->AllocateMemory; draw->AllocateMemory=budget_alloc;
    offers=pressure_drops=serial_drops=0; budget=SAMPLE_CACHE_BYTES; peak_spare=0;
    static const unsigned archive[][4]={{BIG,SMALL},{RGBA,R16},{SMALL,BIG,RGBA,R16}};
    static const unsigned control[][4]={{SMALL,RGBA},{BIG,SMALL}};
    births=small_births=uploads=0; upload_bytes=0; unsigned hits=0;
    for(unsigned s=0;s<(positive?2u:3u);++s) {
        const unsigned *ts=positive?control[s]:archive[s]; unsigned n=!positive && s==2 ? 4 : 2;
        struct program *p=&programs[n==4 ? 2 : ts[1]==R16 ? 1 : 0];
        struct dm_m4_draw_binding inputs[5]={0}; uint32_t actual[130],expected[130];
        memset(actual,0xdb,sizeof actual); memcpy(expected,actual,sizeof expected);
        for(unsigned b=0;b<n;++b) { inputs[b].texture=&images[ts[b]]; paint(ts[b],s+1,&expected[1+b*32]); }
        inputs[n]=(struct dm_m4_draw_binding){.buffer={actual,sizeof actual},.writeback=actual};
        if(mode==SAME_DISPATCH) hits+=handoff(ts,n);
        if(mode>=SERIAL) {
            if(mode==PRESSURE && s==1) budget=draw->sample_image_bytes;
            hits+=serial_handoff(ts,n,1+(mode==NEW_SERIAL && s==2));
        }
        uploaded_mask=0;
        const struct dm_m4_compute_info info={.cs={&p->cs,inputs},.groups={1,1,1}};
        r=dm_m4_compute_submit(draw,&info,&why); vk_ok(r,why);
        CHECK(uploaded_mask==(1u<<n)-1 && draw->sample_count==n);
        VkDeviceSize charge=spare.allocation_size;
        for(unsigned i=0;i<draw->sample_slots;++i) charge+=draw->samples[i].image.allocation_size;
        CHECK(charge==draw->sample_image_bytes && (!spare.view || charge<=budget));
        for(unsigned i=0;i<130;++i) if(actual[i]!=expected[i]) {
            fprintf(stderr,"pass %u word %u actual %08x expected %08x\n",s,i,actual[i],expected[i]); exit(1);
        }
    }
    static const char *const names[]={"baseline","strict","serial","pressure","serial-change"};
    printf("%s %s handoffs=%u image_allocs=%u bc4_1024_allocs=%u full_uploads=%u upload_bytes=%" PRIu64
           " peak_donor_bytes=%" PRIu64 " pressure_drops=%u serial_drops=%u writeback=pass\n",
           positive?"positive":"archived",names[mode],hits,births,small_births,uploads,upload_bytes,
           (uint64_t)peak_spare,pressure_drops,serial_drops);
    unsigned want=(mode==SERIAL || (mode==SAME_DISPATCH && positive));
    CHECK(!spare.view && small_births==2u-want && hits==want && offers==(unsigned)(mode>=SERIAL));
    CHECK(pressure_drops==(unsigned)(mode==PRESSURE) && serial_drops==(unsigned)(mode==NEW_SERIAL));
    dm_m4_draw_destroy(draw); draw=NULL;
}
int main(void) {
    open_gpu(); init_planes(); struct program progs[3]={0};
    make_program(&progs[0],2,0,two,sizeof two); make_program(&progs[1],2,1,arraylast,sizeof arraylast);
    make_program(&progs[2],4,1,four,sizeof four);
    for(enum policy mode=BASELINE;mode<=NEW_SERIAL;++mode) leg(mode,0,progs);
    leg(BASELINE,1,progs); leg(SAME_DISPATCH,1,progs);
    for(unsigned i=0;i<3;++i) { DP(DestroyShaderModule)(dev.device,progs[i].cs.module,NULL); DP(DestroyDescriptorSetLayout)(dev.device,progs[i].cs.set_layout,NULL); }
    for(unsigned t=0;t<N_TEXTURES;++t) for(unsigned i=0;i<images[t].level_count*layers(t);++i) free((void *)planes[t][i].data);
    DP(DestroyDevice)(dev.device,NULL); IP(DestroyInstance)(dev.instance,NULL); FreeLibrary(loader); return 0;
}
