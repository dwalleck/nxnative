// Native ARM64 measurements for the N1X performance workbook (docs/n1x-performance-workbook.md); no game files, no window.
//
//   n1x_probe topology    the CPU clusters Windows reports, against NVIDIA's documented masks
//   n1x_probe memory      heaps, memory types, host-pointer import per type, and the driver's own budget
//   n1x_probe coherence   CPU writes and GPU writes seen across a fence, coherent, non-coherent and imported
//   n1x_probe alloc       an image's create/allocate/bind lifecycle for the classes the game reaches
//   n1x_probe submit      a submit with and without a fence wait, and a batch of submits
//   n1x_probe sampled-reuse <shader.spv>   offscreen BC4 donor and content-proof fixture
//
// Every measurement prints the device and driver it was taken on, so a number is never read out of context.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "win_native_arm64.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#define MIB (UINT64_C(1) << 20)
#define GIB (UINT64_C(1) << 30)

__declspec(noreturn) static void fail(const char *message) {
    fprintf(stderr, "%s\n", message);
    exit(1);
}
static void check(VkResult result, const char *call) {
    if (result == VK_SUCCESS) return;
    fprintf(stderr, "%s: VkResult %d\n", call, (int)result);
    exit(1);
}
#define VK(call) check((call), #call)
#define LOAD(name, lookup) PFN_##name name = (PFN_##name)(lookup); if (!name) fail("missing " #name)
#define INSTANCE(dev, name) LOAD(name, (dev).gipa((dev).instance, #name))
#define DEVICE(dev, name) LOAD(name, (dev).gdpa((dev).device, #name))

static double now_ms(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}
static unsigned bits_set(uint64_t v) {
    unsigned n = 0;
    for (; v; v &= v - 1) ++n;
    return n;
}
static int cmp_double(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
// mean, median and p95 of n samples
static void report(const char *label, const double *v, unsigned n) {
    double *s = malloc(n * sizeof(*s)), sum = 0.0;
    if (!s) fail("sample allocation failed");
    memcpy(s, v, n * sizeof(*s));
    qsort(s, n, sizeof(*s), cmp_double);
    for (unsigned i = 0; i < n; ++i) sum += v[i];
    printf("  %-36s mean=%8.3f ms  p50=%8.3f  p95=%8.3f  (n=%u)\n", label, sum / (double)n, s[n / 2],
           s[(unsigned)((double)(n - 1) * 0.95)], n);
    free(s);
}
// The first memory type in bits that is device local: where an image lands.
static uint32_t device_type(const VkPhysicalDeviceMemoryProperties *memory, uint32_t bits) {
    uint32_t fallback = UINT32_MAX;
    for (uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
        if (!(bits & (UINT32_C(1) << i))) continue;
        if (memory->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) return i;
        if (fallback == UINT32_MAX) fallback = i;
    }
    return fallback;
}

// The first memory type in bits that is host visible and coherent: where an import must land.
static uint32_t coherent_type(const VkPhysicalDeviceMemoryProperties *memory, uint32_t bits) {
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < memory->memoryTypeCount; ++i)
        if ((bits & (UINT32_C(1) << i)) && (memory->memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

/* ---- the device every probe but topology shares ---------------------------------------------------------------- */

struct device {
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkPhysicalDeviceMemoryProperties memory;
    HMODULE loader;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    int host_import;
    VkDeviceSize import_alignment;
};

enum probe_requirement { BASIC_DEVICE, HOST_IMPORT, BC_SAMPLING };

static void open_device(struct device *d, enum probe_requirement requirement) {
    memset(d, 0, sizeof(*d));
    d->loader = LoadLibraryExW(L"vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!d->loader) fail("no Vulkan loader in System32");
    d->gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(d->loader, "vkGetInstanceProcAddr");
    if (!d->gipa) fail("no vkGetInstanceProcAddr");
    const PFN_vkGetInstanceProcAddr gipa = d->gipa;
    LOAD(vkCreateInstance, gipa(NULL, "vkCreateInstance"));
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2 };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VK(vkCreateInstance(&ici, NULL, &d->instance));
    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)gipa(d->instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties2 properties2 =
        (PFN_vkGetPhysicalDeviceProperties2)gipa(d->instance, "vkGetPhysicalDeviceProperties2");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties families_api =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(d->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties memory_api =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(d->instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)gipa(d->instance, "vkCreateDevice");
    PFN_vkEnumerateDeviceExtensionProperties extensions_api =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(d->instance, "vkEnumerateDeviceExtensionProperties");
    if (!enumerate || !properties2 || !families_api || !memory_api || !create_device || !extensions_api)
        fail("missing instance entry points");
    uint32_t count = 0;
    VK(enumerate(d->instance, &count, NULL));
    if (!count) fail("no Vulkan devices");
    VkPhysicalDevice *devices = calloc(count, sizeof(*devices));
    if (!devices) fail("device list allocation failed");
    VK(enumerate(d->instance, &count, devices));
    d->gpu = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < count; ++i) {   // the proprietary NVIDIA device the replay backend requires
        VkPhysicalDeviceDriverProperties drv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
        VkPhysicalDeviceProperties2 p = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv };
        properties2(devices[i], &p);
        const uint32_t v = p.properties.apiVersion;
        printf("device_offer=%s api=%u.%u.%u driver=%s %s\n", p.properties.deviceName, VK_API_VERSION_MAJOR(v),
               VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v), drv.driverName, drv.driverInfo);
        if (!d->gpu && v >= VK_API_VERSION_1_2 && drv.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY) d->gpu = devices[i];
    }
    free(devices);
    if (!d->gpu) fail("no proprietary NVIDIA Vulkan 1.2+ device");
    memory_api(d->gpu, &d->memory);
    uint32_t family_count = 0;
    families_api(d->gpu, &family_count, NULL);
    VkQueueFamilyProperties *f = calloc(family_count, sizeof(*f));
    if (!f) fail("queue family allocation failed");
    families_api(d->gpu, &family_count, f);
    d->family = family_count;
    for (uint32_t i = 0; i < family_count; ++i)
        if ((f[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) { d->family = i; break; }
    free(f);
    if (d->family == family_count) fail("no graphics and compute queue family");
    count = 0;
    VK(extensions_api(d->gpu, NULL, &count, NULL));
    VkExtensionProperties *available = calloc(count ? count : 1, sizeof(*available));
    if (!available) fail("extension list allocation failed");
    VK(extensions_api(d->gpu, NULL, &count, available));
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(available[i].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) d->host_import = 1;
    free(available);
    if (requirement == HOST_IMPORT && !d->host_import) fail("VK_EXT_external_memory_host is not offered");
    const char *enabled[1];
    uint32_t enabled_count = 0;
    if (d->host_import) {
        enabled[enabled_count++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT host = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &host };
        properties2(d->gpu, &p);
        d->import_alignment = host.minImportedHostPointerAlignment;
        printf("host_pointer_import alignment=%" PRIu64 " bytes\n", (uint64_t)d->import_alignment);
    }
    float priority = 1.0f;
    const VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = d->family, .queueCount = 1, .pQueuePriorities = &priority };
    const VkPhysicalDeviceFeatures features = {.textureCompressionBC = requirement == BC_SAMPLING};
    const VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .enabledExtensionCount = enabled_count,
        .ppEnabledExtensionNames = enabled, .pEnabledFeatures = requirement == BC_SAMPLING ? &features : NULL };
    VK(create_device(d->gpu, &dci, NULL, &d->device));
    d->gdpa = (PFN_vkGetDeviceProcAddr)gipa(d->instance, "vkGetDeviceProcAddr");
    if (!d->gdpa) fail("no vkGetDeviceProcAddr");
    DEVICE((*d), vkGetDeviceQueue);
    vkGetDeviceQueue(d->device, d->family, 0, &d->queue);
}

static void close_device(struct device *d) {
    DEVICE((*d), vkDestroyDevice);
    vkDestroyDevice(d->device, NULL);
    INSTANCE((*d), vkDestroyInstance);
    vkDestroyInstance(d->instance, NULL);
    FreeLibrary(d->loader);
}

/* ---- topology: what Windows reports against NVIDIA's documented masks (Q10) ------------------------------------ */

static void probe_topology(void) {
    printf("native_arm64=%s pointer=%" PRIu64 " bits\n", dm_win_native_arm64() ? "yes" : "no",
           (uint64_t)(sizeof(void *) * 8));
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    printf("page=%lu allocation_granularity=%lu logical_processors=%lu\n", (unsigned long)si.dwPageSize,
           (unsigned long)si.dwAllocationGranularity, (unsigned long)si.dwNumberOfProcessors);
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &bytes);
    if (!bytes) fail("GetLogicalProcessorInformationEx sizing failed");
    unsigned char *raw = malloc(bytes);
    if (!raw) fail("processor information allocation failed");
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)raw, &bytes))
        fail("GetLogicalProcessorInformationEx failed");
    uint64_t masks[8] = {0};
    unsigned class_bits = 0, cores = 0;
    for (DWORD at = 0; at < bytes;) {
        const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e =
            (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(raw + at);
        if (!e->Size) break;
        at += e->Size;
        if (e->Relationship != RelationProcessorCore) continue;
        const unsigned cls = e->Processor.EfficiencyClass;
        ++cores;
        if (cls >= 8) continue;
        class_bits |= 1u << cls;
        for (WORD g = 0; g < e->Processor.GroupCount; ++g)
            masks[cls] |= (uint64_t)e->Processor.GroupMask[g].Mask;
    }
    free(raw);
    printf("cores=%u efficiency_classes=0x%x\n", cores, class_bits);
    for (unsigned c = 0; c < 8; ++c)
        if (class_bits & (1u << c))
            printf("  class %u mask=0x%05" PRIx64 " (%u logical processors)\n", c, masks[c], bits_set(masks[c]));
    // NVIDIA documents the 20-core N1X as E 0x07C1F and P 0xF83E0, interleaved E P E P in five-core clusters.
    printf("documented_n1x_20_core: E=0x07C1F P=0xF83E0; low_class_matches=%s high_class_matches=%s\n",
           masks[0] == 0x07C1F ? "yes" : "no", masks[1] == 0xF83E0 ? "yes" : "no");
}

/* ---- memory: heaps, types, import placement, budget (Q1, Q4) --------------------------------------------------- */

static PFN_vkGetMemoryHostPointerPropertiesEXT host_pointer_api(const struct device *d) {
    return (PFN_vkGetMemoryHostPointerPropertiesEXT)d->gdpa(d->device, "vkGetMemoryHostPointerPropertiesEXT");
}

static void print_types(const VkPhysicalDeviceMemoryProperties *memory) {
    puts("memory type flags: device_local=0x1 host_visible=0x2 host_coherent=0x4 host_cached=0x8");
    for (uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
        const uint32_t heap = memory->memoryTypes[i].heapIndex;
        printf("memory_type=%u flags=0x%x heap=%u heap_size=%.2f GiB\n", i, memory->memoryTypes[i].propertyFlags,
               heap, (double)memory->memoryHeaps[heap].size / (double)GIB);
    }
}

enum import_case { IMPORT_ALL, IMPORT_UNCACHED, IMPORT_CACHED, IMPORT_UNOFFERED };

static void probe_memory(enum import_case which) {
    struct device d;
    open_device(&d, BASIC_DEVICE);
    printf("memory_heaps=%u memory_types=%u\n", d.memory.memoryHeapCount, d.memory.memoryTypeCount);
    for (uint32_t h = 0; h < d.memory.memoryHeapCount; ++h)
        printf("heap=%u size=%.2f GiB flags=0x%x\n", h, (double)d.memory.memoryHeaps[h].size / (double)GIB,
               d.memory.memoryHeaps[h].flags);
    print_types(&d.memory);

    // One pool-sized buffer description, imported or allocated in each type that accepts it.
    const VkDeviceSize size = 16 * MIB;
    DEVICE(d, vkCreateBuffer);
    DEVICE(d, vkDestroyBuffer);
    DEVICE(d, vkGetBufferMemoryRequirements);
    DEVICE(d, vkAllocateMemory);
    DEVICE(d, vkFreeMemory);
    // A buffer with no import handle: its requirements cover every type the driver would place it in.
    // Allocated before any import is attempted, so a rejection here is about the type and nothing else.
    const VkBufferCreateInfo plain_ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
    VkBuffer plain = VK_NULL_HANDLE;
    VK(vkCreateBuffer(d.device, &plain_ci, NULL, &plain));
    VkMemoryRequirements plain_req;
    vkGetBufferMemoryRequirements(d.device, plain, &plain_req);
    printf("plain_buffer_type_bits=0x%x required=%" PRIu64 " bytes\n", plain_req.memoryTypeBits,
           (uint64_t)plain_req.size);
    for (uint32_t t = 0; t < d.memory.memoryTypeCount; ++t) {
        if (!(plain_req.memoryTypeBits & (UINT32_C(1) << t))) continue;
        const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = plain_req.size, .memoryTypeIndex = t };
        VkDeviceMemory m = VK_NULL_HANDLE;
        const double a = now_ms();
        const VkResult r = vkAllocateMemory(d.device, &info, NULL, &m);
        const double b = now_ms();
        if (r != VK_SUCCESS) { printf("alloc_type=%u rejected result=%d\n", t, (int)r); continue; }
        vkFreeMemory(d.device, m, NULL);
        printf("alloc_type=%u flags=0x%x size=%.1f MiB first_allocate_ms=%.3f\n", t,
               d.memory.memoryTypes[t].propertyFlags, (double)plain_req.size / (double)MIB, b - a);
    }
    if (!d.host_import) puts("import_query=extension not offered");
    else {
        const PFN_vkGetMemoryHostPointerPropertiesEXT get_pointer_props = host_pointer_api(&d);
        if (!get_pointer_props) fail("missing vkGetMemoryHostPointerPropertiesEXT");
        const VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
        VkBufferCreateInfo ci = plain_ci;
        ci.pNext = &ext;
        VkBuffer buffer;
        VK(vkCreateBuffer(d.device, &ci, NULL, &buffer));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(d.device, buffer, &req);
        const VkDeviceSize allocation = (req.size + d.import_alignment - 1) & ~(d.import_alignment - 1);
        void *host = VirtualAlloc(NULL, (SIZE_T)allocation, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!host || (uintptr_t)host % d.import_alignment) fail("aligned host allocation failed");
        memset(host, 0x5a, (size_t)allocation);
        VkMemoryHostPointerPropertiesEXT pointer = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
        const VkResult query = get_pointer_props(d.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                 host, &pointer);
        printf("import_query=%s accepted_type_bits=0x%x buffer_type_bits=0x%x required=%" PRIu64 " bytes\n",
               query == VK_SUCCESS ? "ok" : "failed", query == VK_SUCCESS ? pointer.memoryTypeBits : 0u,
               req.memoryTypeBits, (uint64_t)req.size);
        unsigned selected = 0;
        for (uint32_t t = 0; query == VK_SUCCESS && t < d.memory.memoryTypeCount; ++t) {
            if (!(req.memoryTypeBits & (UINT32_C(1) << t))) continue;
            const int offered = (pointer.memoryTypeBits & (UINT32_C(1) << t)) != 0;
            const VkMemoryPropertyFlags flags = d.memory.memoryTypes[t].propertyFlags;
            const VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            if (which == IMPORT_UNOFFERED && offered) continue;
            if (which == IMPORT_CACHED || which == IMPORT_UNCACHED) {
                if (!offered || (flags & coherent) != coherent ||
                    !!(flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != (which == IMPORT_CACHED)) continue;
            }
            ++selected;
            if (!offered) {
                printf("import_type=%u flags=0x%x offered=no skipped (not a valid import type)\n", t, flags);
                if (which != IMPORT_ALL) break;
                continue;
            }
            const VkImportMemoryHostPointerInfoEXT import = {
                .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host };
            const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
                .allocationSize = allocation, .memoryTypeIndex = t };
            VkDeviceMemory imported = VK_NULL_HANDLE;
            const VkResult r = vkAllocateMemory(d.device, &info, NULL, &imported);
            printf("import_type=%u flags=0x%x offered=%s result=%s (%d)\n", t,
                   d.memory.memoryTypes[t].propertyFlags,
                   (pointer.memoryTypeBits & (UINT32_C(1) << t)) ? "yes" : "no",
                   r == VK_SUCCESS ? "ok" : "rejected", (int)r);
            if (r == VK_SUCCESS) vkFreeMemory(d.device, imported, NULL);
            if (which != IMPORT_ALL) break;
        }
        if (query == VK_SUCCESS && !selected) puts("import_case=no matching memory type");
        vkDestroyBuffer(d.device, buffer, NULL);
        VirtualFree(host, 0, MEM_RELEASE);
    }
    vkDestroyBuffer(d.device, plain, NULL);
    // The same allocations again, after the import attempts: does an import leave the device short?
    for (uint32_t t = 0; t < d.memory.memoryTypeCount; ++t) {
        if (!(plain_req.memoryTypeBits & (UINT32_C(1) << t))) continue;
        const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = plain_req.size, .memoryTypeIndex = t };
        VkDeviceMemory m = VK_NULL_HANDLE;
        const VkResult r = vkAllocateMemory(d.device, &info, NULL, &m);
        if (r != VK_SUCCESS) { printf("alloc_after_import_type=%u rejected result=%d\n", t, (int)r); continue; }
        vkFreeMemory(d.device, m, NULL);
        printf("alloc_after_import_type=%u ok\n", t);
    }

    // What the driver says it can afford, before the game has asked for anything (Q4's starting point).
    PFN_vkEnumerateDeviceExtensionProperties extensions_api = (PFN_vkEnumerateDeviceExtensionProperties)
        d.gipa(d.instance, "vkEnumerateDeviceExtensionProperties");
    uint32_t count = 0;
    VK(extensions_api(d.gpu, NULL, &count, NULL));
    VkExtensionProperties *available = calloc(count ? count : 1, sizeof(*available));
    if (!available) fail("extension list allocation failed");
    VK(extensions_api(d.gpu, NULL, &count, available));
    int budget = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(available[i].extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) budget = 1;
    free(available);
    if (!budget) puts("memory_budget=extension not offered");
    else {
        PFN_vkGetPhysicalDeviceMemoryProperties2 properties2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)
            d.gipa(d.instance, "vkGetPhysicalDeviceMemoryProperties2");
        if (!properties2) fail("missing vkGetPhysicalDeviceMemoryProperties2");
        VkPhysicalDeviceMemoryBudgetPropertiesEXT usage = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
        VkPhysicalDeviceMemoryProperties2 p = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
            .pNext = &usage };
        properties2(d.gpu, &p);
        for (uint32_t h = 0; h < p.memoryProperties.memoryHeapCount; ++h)
            printf("budget_heap=%u usage=%.2f budget=%.2f GiB\n", h, (double)usage.heapUsage[h] / (double)GIB,
                   (double)usage.heapBudget[h] / (double)GIB);
    }
    close_device(&d);
}

/* ---- coherence: what a fence makes visible, per placement (Q3) ------------------------------------------------- */

struct probe_buffer { VkBuffer buffer; VkDeviceMemory memory; void *mapped; };

// The entry points the two helpers below need; a probe fills this with what it loaded for its device.
struct buffer_api {
    PFN_vkCreateBuffer create;
    PFN_vkDestroyBuffer destroy;
    PFN_vkGetBufferMemoryRequirements requirements;
    PFN_vkAllocateMemory allocate;
    PFN_vkFreeMemory release;
    PFN_vkBindBufferMemory bind;
    PFN_vkMapMemory map;
    PFN_vkUnmapMemory unmap;
};

static struct probe_buffer make_mapped(const struct buffer_api *api, VkDevice device, VkDeviceSize size,
                                       uint32_t type) {
    struct probe_buffer b = {0};
    const VkBufferCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VK(api->create(device, &ci, NULL, &b.buffer));
    VkMemoryRequirements req;
    api->requirements(device, b.buffer, &req);
    const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = type };
    VK(api->allocate(device, &info, NULL, &b.memory));
    VK(api->bind(device, b.buffer, b.memory, 0));
    VK(api->map(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped));
    return b;
}

static void drop_mapped(const struct buffer_api *api, VkDevice device, struct probe_buffer *b) {
    api->unmap(device, b->memory);
    api->destroy(device, b->buffer, NULL);
    api->release(device, b->memory, NULL);
}

static int all_words(const void *p, uint32_t words, uint32_t want) {
    for (uint32_t i = 0; i < words; ++i) if (((const uint32_t *)p)[i] != want) return 0;
    return 1;
}

static void probe_coherence(void) {
    struct device d;
    open_device(&d, HOST_IMPORT);
    DEVICE(d, vkCreateBuffer);
    DEVICE(d, vkDestroyBuffer);
    DEVICE(d, vkGetBufferMemoryRequirements);
    DEVICE(d, vkAllocateMemory);
    DEVICE(d, vkFreeMemory);
    DEVICE(d, vkBindBufferMemory);
    DEVICE(d, vkMapMemory);
    DEVICE(d, vkUnmapMemory);
    DEVICE(d, vkFlushMappedMemoryRanges);
    DEVICE(d, vkInvalidateMappedMemoryRanges);
    DEVICE(d, vkGetMemoryHostPointerPropertiesEXT);
    DEVICE(d, vkCmdCopyBuffer);
    DEVICE(d, vkCmdFillBuffer);
    DEVICE(d, vkCmdPipelineBarrier);
    DEVICE(d, vkCreateCommandPool);
    DEVICE(d, vkDestroyCommandPool);
    DEVICE(d, vkAllocateCommandBuffers);
    DEVICE(d, vkBeginCommandBuffer);
    DEVICE(d, vkEndCommandBuffer);
    DEVICE(d, vkCreateFence);
    DEVICE(d, vkDestroyFence);
    DEVICE(d, vkResetFences);
    DEVICE(d, vkQueueSubmit);
    DEVICE(d, vkWaitForFences);

    const VkDeviceSize size = 1 * MIB;
    const uint32_t words = (uint32_t)(size / 4);
    const uint32_t pattern = 0xA5A5A5A5u;
    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = d.family };
    VkCommandPool pool;
    VK(vkCreateCommandPool(d.device, &pci, NULL, &pool));
    const VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .commandBufferCount = 1 };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VK(vkAllocateCommandBuffers(d.device, &cai, &cmd));
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    VK(vkCreateFence(d.device, &fci, NULL, &fence));
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
        .pCommandBuffers = &cmd };
    const VkMemoryBarrier to_host = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
    const VkBufferCopy copy = { .size = size };

    const uint32_t coherent = coherent_type(&d.memory, UINT32_MAX);
    uint32_t noncoherent = UINT32_MAX;
    for (uint32_t i = 0; i < d.memory.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags f = d.memory.memoryTypes[i].propertyFlags;
        if ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            noncoherent = i;
            break;
        }
    }
    if (coherent == UINT32_MAX) fail("no host visible coherent memory type");
    printf("coherent_type=%u noncoherent_type=%d\n", coherent, noncoherent == UINT32_MAX ? -1 : (int)noncoherent);
    const struct buffer_api api = { vkCreateBuffer, vkDestroyBuffer, vkGetBufferMemoryRequirements,
        vkAllocateMemory, vkFreeMemory, vkBindBufferMemory, vkMapMemory, vkUnmapMemory };
    struct probe_buffer a = make_mapped(&api, d.device, size, coherent);
    struct probe_buffer b = make_mapped(&api, d.device, size, coherent);
    struct probe_buffer nc = {0}, ncr = {0};
    const int have_noncoherent = noncoherent != UINT32_MAX;
    if (have_noncoherent) {
        nc = make_mapped(&api, d.device, size, noncoherent);
        ncr = make_mapped(&api, d.device, size, noncoherent);
    } else {
        puts("every host visible memory type on this driver is coherent: no flush or invalidate is required by the API");
    }

    // 1. A CPU write through the mapping, copied by the GPU: no flush, no invalidate.
    memset(a.mapped, 0, (size_t)size);
    for (uint32_t i = 0; i < words; ++i) ((uint32_t *)a.mapped)[i] = pattern;
    VK(vkBeginCommandBuffer(cmd, &begin));
    vkCmdCopyBuffer(cmd, a.buffer, b.buffer, 1, &copy);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(cmd));
    VK(vkResetFences(d.device, 1, &fence));
    VK(vkQueueSubmit(d.queue, 1, &submit, fence));
    VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
    printf("coherent_cpu_write_to_gpu_no_flush=%s\n", all_words(b.mapped, words, pattern) ? "visible" : "not visible");

    if (have_noncoherent) {
        // 2. The non-coherent placement done correctly: flush first, invalidate before the CPU reads.
        memset(nc.mapped, 0, (size_t)size);
        for (uint32_t i = 0; i < words; ++i) ((uint32_t *)nc.mapped)[i] = pattern;
        const VkMappedMemoryRange nc_range = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = nc.memory,
            .offset = 0, .size = VK_WHOLE_SIZE };
        VK(vkFlushMappedMemoryRanges(d.device, 1, &nc_range));
        VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdCopyBuffer(cmd, nc.buffer, ncr.buffer, 1, &copy);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
        VK(vkEndCommandBuffer(cmd));
        VK(vkResetFences(d.device, 1, &fence));
        VK(vkQueueSubmit(d.queue, 1, &submit, fence));
        VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
        const VkMappedMemoryRange nc_read = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = ncr.memory,
            .offset = 0, .size = VK_WHOLE_SIZE };
        VK(vkInvalidateMappedMemoryRanges(d.device, 1, &nc_read));
        printf("noncoherent_flush_then_gpu_read=%s\n",
               all_words(ncr.mapped, words, pattern) ? "visible" : "not visible");
    }

    // 3. A GPU write, read by the CPU after the fence, with and without the invalidate the API would ask for.
    VK(vkBeginCommandBuffer(cmd, &begin));
    vkCmdFillBuffer(cmd, b.buffer, 0, size, pattern);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(cmd));
    memset(b.mapped, 0, (size_t)size);
    VK(vkResetFences(d.device, 1, &fence));
    VK(vkQueueSubmit(d.queue, 1, &submit, fence));
    VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
    printf("coherent_gpu_write_to_cpu_no_invalidate=%s\n", all_words(b.mapped, words, pattern) ? "visible" : "stale");

    if (have_noncoherent) {
        VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdFillBuffer(cmd, ncr.buffer, 0, size, pattern);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
        VK(vkEndCommandBuffer(cmd));
        VK(vkResetFences(d.device, 1, &fence));
        VK(vkQueueSubmit(d.queue, 1, &submit, fence));
        VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
        const VkMappedMemoryRange nc_read = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = ncr.memory,
            .offset = 0, .size = VK_WHOLE_SIZE };
        const int before = all_words(ncr.mapped, words, pattern);
        VK(vkInvalidateMappedMemoryRanges(d.device, 1, &nc_read));
        const int after = all_words(ncr.mapped, words, pattern);
        printf("noncoherent_gpu_write_to_cpu_before_invalidate=%s after_invalidate=%s\n",
               before ? "visible" : "stale", after ? "visible" : "stale");
    }

    // 4. An imported host allocation, the placement the pools actually use.
    void *host = VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!host) fail("host allocation for the import case failed");
    memset(host, 0, (size_t)size);
    const VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    const VkBufferCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer imported = VK_NULL_HANDLE;
    VK(vkCreateBuffer(d.device, &ici, NULL, &imported));
    VkMemoryRequirements ireq;
    vkGetBufferMemoryRequirements(d.device, imported, &ireq);
    VkMemoryHostPointerPropertiesEXT pointer = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    VK(vkGetMemoryHostPointerPropertiesEXT(d.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host,
                                           &pointer));
    const uint32_t itype = coherent_type(&d.memory, pointer.memoryTypeBits & ireq.memoryTypeBits);
    if (itype == UINT32_MAX) puts("import_coherence=no coherent type accepts the import");
    else {
        const VkImportMemoryHostPointerInfoEXT import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host };
        const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
            .allocationSize = size, .memoryTypeIndex = itype };
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VK(vkAllocateMemory(d.device, &info, NULL, &memory));
        VK(vkBindBufferMemory(d.device, imported, memory, 0));
        for (uint32_t i = 0; i < words; ++i) ((uint32_t *)host)[i] = pattern;
        VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdCopyBuffer(cmd, imported, b.buffer, 1, &copy);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
        VK(vkEndCommandBuffer(cmd));
        memset(b.mapped, 0, (size_t)size);
        VK(vkResetFences(d.device, 1, &fence));
        VK(vkQueueSubmit(d.queue, 1, &submit, fence));
        VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
        printf("import_cpu_write_to_gpu_no_flush=%s (type=%u)\n",
               all_words(b.mapped, words, pattern) ? "visible" : "not visible", itype);
        VK(vkBeginCommandBuffer(cmd, &begin));
        vkCmdFillBuffer(cmd, imported, 0, size, pattern ^ 0xFFFFFFFFu);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0, NULL);
        VK(vkEndCommandBuffer(cmd));
        VK(vkResetFences(d.device, 1, &fence));
        VK(vkQueueSubmit(d.queue, 1, &submit, fence));
        VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
        printf("import_gpu_write_to_cpu_no_invalidate=%s\n",
               all_words(host, words, pattern ^ 0xFFFFFFFFu) ? "visible" : "stale");
        vkFreeMemory(d.device, memory, NULL);
    }
    vkDestroyBuffer(d.device, imported, NULL);
    VirtualFree(host, 0, MEM_RELEASE);
    drop_mapped(&api, d.device, &a);
    drop_mapped(&api, d.device, &b);
    if (have_noncoherent) {
        drop_mapped(&api, d.device, &nc);
        drop_mapped(&api, d.device, &ncr);
    }
    vkDestroyFence(d.device, fence, NULL);
    vkDestroyCommandPool(d.device, pool, NULL);
    close_device(&d);
}

/* ---- alloc: an image's lifecycle per class (Q5) ---------------------------------------------------------------- */

static void probe_alloc(void) {
    struct device d;
    open_device(&d, BASIC_DEVICE);
    DEVICE(d, vkCreateImage);
    DEVICE(d, vkDestroyImage);
    DEVICE(d, vkGetImageMemoryRequirements);
    DEVICE(d, vkAllocateMemory);
    DEVICE(d, vkFreeMemory);
    DEVICE(d, vkBindImageMemory);
    const struct { const char *label; uint32_t w, h, layers; VkFormat format; VkImageUsageFlags usage; } classes[] = {
        { "D16 12288x12288 (the 288 MiB class)", 12288, 12288, 1, VK_FORMAT_D16_UNORM,
          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT },
        { "RGBA8 2048x2048 sampled", 2048, 2048, 1, VK_FORMAT_R8G8B8A8_UNORM,
          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT },
        { "R11G11B10F 1920x1080 render target", 1920, 1080, 1, VK_FORMAT_B10G11R11_UFLOAT_PACK32,
          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT },
    };
    enum { RUNS = 16 };
    double create[RUNS], allocate[RUNS], bind[RUNS], release[RUNS], destroy[RUNS];
    for (unsigned c = 0; c < sizeof(classes) / sizeof(classes[0]); ++c) {
        const VkImageCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = classes[c].format, .extent = { classes[c].w, classes[c].h, 1 }, .mipLevels = 1,
            .arrayLayers = classes[c].layers, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = classes[c].usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        for (unsigned r = 0; r < RUNS; ++r) {
            VkImage image = VK_NULL_HANDLE;
            double t = now_ms();
            VK(vkCreateImage(d.device, &ci, NULL, &image));
            double u = now_ms();
            create[r] = u - t;
            VkMemoryRequirements req;
            vkGetImageMemoryRequirements(d.device, image, &req);
            const uint32_t type = device_type(&d.memory, req.memoryTypeBits);
            if (type == UINT32_MAX) fail("no memory type accepts the image");
            const VkMemoryAllocateInfo info = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = req.size, .memoryTypeIndex = type };
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VK(vkAllocateMemory(d.device, &info, NULL, &memory));
            t = now_ms();
            allocate[r] = t - u;
            VK(vkBindImageMemory(d.device, image, memory, 0));
            u = now_ms();
            bind[r] = u - t;
            vkFreeMemory(d.device, memory, NULL);
            t = now_ms();
            release[r] = t - u;
            vkDestroyImage(d.device, image, NULL);
            u = now_ms();
            destroy[r] = u - t;
        }
        printf("class: %s\n", classes[c].label);
        report("vkCreateImage", create, RUNS);
        report("vkAllocateMemory", allocate, RUNS);
        report("vkBindImageMemory", bind, RUNS);
        report("vkFreeMemory", release, RUNS);
        report("vkDestroyImage", destroy, RUNS);
    }
    close_device(&d);
}

/* ---- submit: submission against fence latency (Q6) ------------------------------------------------------------ */

static void probe_submit(void) {
    struct device d;
    open_device(&d, BASIC_DEVICE);
    DEVICE(d, vkCreateCommandPool);
    DEVICE(d, vkDestroyCommandPool);
    DEVICE(d, vkAllocateCommandBuffers);
    DEVICE(d, vkBeginCommandBuffer);
    DEVICE(d, vkEndCommandBuffer);
    DEVICE(d, vkCreateFence);
    DEVICE(d, vkDestroyFence);
    DEVICE(d, vkResetFences);
    DEVICE(d, vkQueueSubmit);
    DEVICE(d, vkQueueWaitIdle);
    DEVICE(d, vkWaitForFences);
    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = d.family };
    VkCommandPool pool;
    VK(vkCreateCommandPool(d.device, &pci, NULL, &pool));
    enum { BATCH = 8 };
    const VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .commandBufferCount = BATCH };
    VkCommandBuffer cmds[BATCH];
    VK(vkAllocateCommandBuffers(d.device, &cai, cmds));
    const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT };
    for (unsigned i = 0; i < BATCH; ++i) {
        VK(vkBeginCommandBuffer(cmds[i], &begin));
        VK(vkEndCommandBuffer(cmds[i]));
    }
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    VK(vkCreateFence(d.device, &fci, NULL, &fence));
    enum { N = 200 };
    double with_wait[N], alone[N], batched[N / 8];
    const VkSubmitInfo one = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
        .pCommandBuffers = &cmds[0] };
    const VkSubmitInfo eight = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 8,
        .pCommandBuffers = cmds };
    for (unsigned i = 0; i < N; ++i) {
        VK(vkResetFences(d.device, 1, &fence));
        const double t = now_ms();
        VK(vkQueueSubmit(d.queue, 1, &one, fence));
        VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
        with_wait[i] = now_ms() - t;
    }
    for (unsigned i = 0; i < N; ++i) {
        const double t = now_ms();
        VK(vkQueueSubmit(d.queue, 1, &one, VK_NULL_HANDLE));
        alone[i] = now_ms() - t;
    }
    VK(vkQueueWaitIdle(d.queue));
    for (unsigned i = 0; i < N / 8; ++i) {
        VK(vkResetFences(d.device, 1, &fence));
        const double t = now_ms();
        VK(vkQueueSubmit(d.queue, 1, &eight, fence));
        VK(vkWaitForFences(d.device, 1, &fence, VK_TRUE, UINT64_MAX));
        batched[i] = (now_ms() - t) / 8.0;
    }
    puts("empty command buffers on one queue:");
    report("submit + fence wait (1 cmd)", with_wait, N);
    report("submit alone, no fence (1 cmd)", alone, N);
    report("submit + wait, per cmd in a batch of 8", batched, N / 8);
    vkDestroyFence(d.device, fence, NULL);
    vkDestroyCommandPool(d.device, pool, NULL);
    close_device(&d);
}

#include "n1x_sampled_reuse.inc"

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "sampled-reuse")) {
        if (!dm_win_native_arm64()) fail("not running as a native ARM64 process");
        probe_sampled_reuse(argv[2], 1024);
        probe_sampled_reuse(argv[2], 1536);
        return 0;
    }
    if (argc != 2) fail("usage: n1x_probe topology|memory|memory-reject|memory-import|memory-bad|coherence|alloc|submit or sampled-reuse <shader.spv>");
    if (!dm_win_native_arm64()) fail("not running as a native ARM64 process");
    const char *const mode = argv[1];
    if (!strcmp(mode, "topology")) probe_topology();
    else if (!strcmp(mode, "memory")) probe_memory(IMPORT_ALL);
    else if (!strcmp(mode, "memory-reject")) probe_memory(IMPORT_UNCACHED);
    else if (!strcmp(mode, "memory-import")) probe_memory(IMPORT_CACHED);
    else if (!strcmp(mode, "memory-bad")) probe_memory(IMPORT_UNOFFERED);
    else if (!strcmp(mode, "coherence")) probe_coherence();
    else if (!strcmp(mode, "alloc")) probe_alloc();
    else if (!strcmp(mode, "submit")) probe_submit();
    else fail("unknown mode");
    return 0;
}
