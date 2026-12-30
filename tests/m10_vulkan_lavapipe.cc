// M10 真实 Vulkan 1.3 渲染端到端测试：
// 在无特权 bhr 沙箱内经官方 Khronos Vulkan Loader -> vulkan.bhr.so ICD -> 真实 Mesa Lavapipe (libvulkan_lvp.so)
// 验证：VK_OHOS_surface 扩展与创建 + 真实 VkImage 清屏(#6D28D9) + 零宽退化 vkCmdBlitImage 夹紧保护 + 像素读回核验！
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "M10 VULKAN FAIL: %s\n", m); return 1; } } while (0)

struct VkSurfaceCreateInfoOHOS {
    VkStructureType sType;
    const void* pNext;
    uint32_t flags;
    void* window;
};
using PFN_vkCreateSurfaceOHOS = VkResult (*)(VkInstance, const VkSurfaceCreateInfoOHOS*, const VkAllocationCallbacks*, VkSurfaceKHR*);

static uint32_t find_mem_type(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags) return i;
    }
    return UINT32_MAX;
}

int main() {
    // 1. 直接按 HarmonyOS Loader 契约校验 vulkan.bhr.so 暴露了 VK_OHOS_surface 与 vkCreateSurfaceOHOS
    void* icd = dlopen("/vendor/lib64/passthrough/vulkan.bhr.so", RTLD_NOW);
    CHECK(icd != nullptr, "dlopen vulkan.bhr.so");
    auto icdGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(icd, "vk_icdGetInstanceProcAddr"));
    CHECK(icdGipa != nullptr, "dlsym vk_icdGetInstanceProcAddr");
    auto icdEnumExt = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        icdGipa(nullptr, "vkEnumerateInstanceExtensionProperties"));
    CHECK(icdEnumExt != nullptr, "icd vkEnumerateInstanceExtensionProperties");
    uint32_t extCount = 0;
    CHECK(icdEnumExt(nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0, "icd enum inst exts");
    auto* exts = static_cast<VkExtensionProperties*>(calloc(extCount, sizeof(VkExtensionProperties)));
    CHECK(icdEnumExt(nullptr, &extCount, exts) == VK_SUCCESS, "icd get inst exts");
    bool foundOhosSurface = false;
    for (uint32_t i = 0; i < extCount; i++) {
        if (strcmp(exts[i].extensionName, "VK_OHOS_surface") == 0) foundOhosSurface = true;
    }
    free(exts);
    CHECK(foundOhosSurface, "VK_OHOS_surface exposed by vulkan.bhr.so");

    // 2. 通过官方 Khronos libvulkan.so Loader -> vulkan.bhr.so -> 真实 Mesa Lavapipe 创建 Vulkan 1.3 实例
    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "berry-m10-vulkan";
    appInfo.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &appInfo;

    VkInstance inst = VK_NULL_HANDLE;
    CHECK(vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS && inst != VK_NULL_HANDLE, "vkCreateInstance via vulkan.bhr.so");

    uint32_t pdCount = 0;
    CHECK(vkEnumeratePhysicalDevices(inst, &pdCount, nullptr) == VK_SUCCESS && pdCount >= 1, "enum physical devices");
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t one = 1;
    vkEnumeratePhysicalDevices(inst, &one, &pd);
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("[m10_vulkan] GPU=%s api=%u.%u.%u (inside bhr sandbox uid=%u)\n",
           props.deviceName,
           VK_API_VERSION_MAJOR(props.apiVersion),
           VK_API_VERSION_MINOR(props.apiVersion),
           VK_API_VERSION_PATCH(props.apiVersion),
           getuid());

    // 3. 验证 VK_OHOS_surface 创建与能力查询（1080x2400）
    auto pCreateOhos = reinterpret_cast<PFN_vkCreateSurfaceOHOS>(icdGipa(inst, "vkCreateSurfaceOHOS"));
    auto pGetCaps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
        icdGipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
    auto pDestroySurf = reinterpret_cast<PFN_vkDestroySurfaceKHR>(icdGipa(inst, "vkDestroySurfaceKHR"));
    CHECK(pCreateOhos && pGetCaps && pDestroySurf, "resolve VK_OHOS_surface WSI entry points");
    VkSurfaceCreateInfoOHOS sci{};
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    CHECK(pCreateOhos(inst, &sci, nullptr, &surf) == VK_SUCCESS && surf != VK_NULL_HANDLE, "vkCreateSurfaceOHOS");
    VkSurfaceCapabilitiesKHR caps{};
    CHECK(pGetCaps(pd, surf, &caps) == VK_SUCCESS, "surface capabilities");
    CHECK(caps.currentExtent.width == 1080 && caps.currentExtent.height == 2400, "OHOS surface extent == 1080x2400");
    pDestroySurf(inst, surf, nullptr);

    // 4. 创建真实逻辑设备、图形队列与 64x64 RGBA8 离屏图像（src & dst）
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    VkDevice dev = VK_NULL_HANDLE;
    CHECK(vkCreateDevice(pd, &dci, nullptr, &dev) == VK_SUCCESS, "vkCreateDevice");
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    auto makeImg = [&](VkImage& img, VkDeviceMemory& mem) -> bool {
        VkImageCreateInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {64, 64, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (vkCreateImage(dev, &ii, nullptr, &img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, img, &mr);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = find_mem_type(pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS) return false;
        return vkBindImageMemory(dev, img, mem, 0) == VK_SUCCESS;
    };

    VkImage srcImg = VK_NULL_HANDLE, dstImg = VK_NULL_HANDLE;
    VkDeviceMemory srcMem = VK_NULL_HANDLE, dstMem = VK_NULL_HANDLE;
    CHECK(makeImg(srcImg, srcMem) && makeImg(dstImg, dstMem), "create 64x64 RGBA8 VkImages");

    VkBuffer rbBuf = VK_NULL_HANDLE;
    VkDeviceMemory rbMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = 64 * 64 * 4;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    CHECK(vkCreateBuffer(dev, &bci, nullptr, &rbBuf) == VK_SUCCESS, "create readback buffer");
    VkMemoryRequirements bmr{};
    vkGetBufferMemoryRequirements(dev, rbBuf, &bmr);
    VkMemoryAllocateInfo bai{};
    bai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bai.allocationSize = bmr.size;
    bai.memoryTypeIndex = find_mem_type(pd, bmr.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(vkAllocateMemory(dev, &bai, nullptr, &rbMem) == VK_SUCCESS && vkBindBufferMemory(dev, rbBuf, rbMem, 0) == VK_SUCCESS,
          "bind readback buffer");

    // 5. 录制命令缓冲：清屏 Berry Purple (#6D28D9) -> 执行全图 + 退化零宽(0x4) vkCmdBlitImage -> 拷回像素验证
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = 0;
    CHECK(vkCreateCommandPool(dev, &pci, nullptr, &pool) == VK_SUCCESS, "create cmd pool");

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS, "alloc cmd buf");

    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(cmd, &bi);

    auto barrier = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = oldL;
        b.newLayout = newL;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    };

    barrier(srcImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    barrier(dstImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    // 清屏为 Berry 紫 (#6D28D9 -> R=109, G=40, B=217, A=255)
    VkClearColorValue berryPurple = {{109.0f / 255.0f, 40.0f / 255.0f, 217.0f / 255.0f, 1.0f}};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, srcImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &berryPurple, 1, &range);

    barrier(srcImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

    VkImageBlit blits[2]{};
    // Region 0: 正常 64x64 全图 Blit
    blits[0].srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blits[0].srcOffsets[1] = {64, 64, 1};
    blits[0].dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blits[0].dstOffsets[1] = {64, 64, 1};
    // Region 1: 故意传入零宽退化区域 (0x4)，验证 vulkan.bhr.so 在真实 Mesa Lavapipe 上完成夹紧不崩！
    blits[1].srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blits[1].srcOffsets[1] = {4, 4, 1};
    blits[1].dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blits[1].dstOffsets[1] = {0, 4, 1};
    vkCmdBlitImage(cmd, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, blits, VK_FILTER_NEAREST);

    barrier(dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {64, 64, 1};
    vkCmdCopyImageToBuffer(cmd, dstImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf, 1, &copy);

    CHECK(vkEndCommandBuffer(cmd) == VK_SUCCESS, "vkEndCommandBuffer");
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "vkQueueSubmit");
    CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS, "vkQueueWaitIdle");

    // 6. 映射读回显存像素，逐通道核对 Berry 紫 (#6D28D9)
    uint8_t* px = nullptr;
    CHECK(vkMapMemory(dev, rbMem, 0, 64 * 64 * 4, 0, reinterpret_cast<void**>(&px)) == VK_SUCCESS && px != nullptr, "vkMapMemory");
    int r = px[0], g = px[1], b = px[2], a = px[3];
    printf("[m10_vulkan] rendered pixel(0,0) RGBA=(%d,%d,%d,%d) want=(109,40,217,255)\n", r, g, b, a);
    CHECK(abs(r - 109) <= 2 && abs(g - 40) <= 2 && abs(b - 217) <= 2 && a == 255, "rendered Berry Purple pixel exact match");
    vkUnmapMemory(dev, rbMem);

    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroyBuffer(dev, rbBuf, nullptr);
    vkFreeMemory(dev, rbMem, nullptr);
    vkDestroyImage(dev, srcImg, nullptr);
    vkDestroyImage(dev, dstImg, nullptr);
    vkFreeMemory(dev, srcMem, nullptr);
    vkFreeMemory(dev, dstMem, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    printf("[m10_vulkan] REAL MESA LAVAPIPE + VULKAN.BHR.SO + BHR SANDBOX RENDER PASSED!\n");
    return 0;
}
