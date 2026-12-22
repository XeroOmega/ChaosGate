#include "vkcommon.h"
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "dx12.h"
#include "imgui.h"
#include "imgui_impl_vulkan.h"
#include "log.h"
#include "post.h"
#include "post_vk.h"
#include "memory.h"
#include "overlay.h"
#include "perf.h"
#include "renderer.h"
#include "texswap.h"
#include "shaderpatch.h"
#include "smoothfields.h"
#include "hudlayout.h"
#include "ultrawide.h"

namespace {
template <typename T> void* Key(T handle) { return *reinterpret_cast<void**>(handle); }

#define CG_INSTANCE_FUNCS(X) \
    X(DestroyInstance) X(CreateWin32SurfaceKHR) X(DestroySurfaceKHR) \
    X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceFormatProperties)

#define CG_DEVICE_FUNCS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(GetDeviceQueue2) X(DeviceWaitIdle) \
    X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) X(QueuePresentKHR) X(QueueSubmit) \
    X(CreateImageView) X(DestroyImageView) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(CreateRenderPass) X(DestroyRenderPass) X(CreateCommandPool) X(DestroyCommandPool) \
    X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdSetViewport) X(CmdSetScissor) X(CreateShaderModule) X(DestroyShaderModule) X(CreateGraphicsPipelines) X(DestroyPipeline) X(CmdBindPipeline) \
    X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(QueueWaitIdle)

#define CG_DECLARE(name) PFN_vk##name name = nullptr;

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    uint32_t apiVersion = VK_API_VERSION_1_0;
    CG_INSTANCE_FUNCS(CG_DECLARE)
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    InstanceData* inst = nullptr;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkSetDeviceLoaderData setLoaderData = nullptr;
    VkPhysicalDeviceProperties props{};
    // MoltenVK: extra swapchain usage turns off Metal's framebufferOnly, so the post filter adds none.
    bool portability = false;
    std::vector<VkQueueFamilyProperties> families;
    std::unordered_map<VkQueue, uint32_t> queueFamily;
    CG_DEVICE_FUNCS(CG_DECLARE)
    void* key = nullptr;
    // What the game would get for these without this layer's hook, resolved when it asks.
    std::atomic<PFN_vkBeginCommandBuffer> nextBegin{nullptr};
    std::atomic<PFN_vkEndCommandBuffer> nextEnd{nullptr};
};

struct SwapchainData {
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    DeviceData* dev = nullptr;
    HWND hwnd = nullptr;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage> images;

    bool ready = false;
    bool failed = false;
    uint32_t family = UINT32_MAX;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkCommandBuffer> cmds;
    std::vector<VkFence> fences;
    std::vector<VkSemaphore> semaphores;
    VkImageUsageFlags usage = 0;
    cg::post::vk::Swap* post = nullptr;
};

std::mutex g_mapLock;
std::unordered_map<void*, InstanceData*> g_instances;
std::unordered_map<void*, DeviceData*> g_devices;
std::unordered_map<VkSurfaceKHR, HWND> g_surfaces;
std::unordered_map<VkSwapchainKHR, SwapchainData*> g_swapchains;

InstanceData* FindInstance(void* key)
{
    std::lock_guard<std::mutex> lk(g_mapLock);
    auto it = g_instances.find(key);
    return it == g_instances.end() ? nullptr : it->second;
}

DeviceData* FindDevice(void* key)
{
    std::lock_guard<std::mutex> lk(g_mapLock);
    auto it = g_devices.find(key);
    return it == g_devices.end() ? nullptr : it->second;
}

// Last device seen by the command recording hooks, read without g_mapLock; cleared before the device is freed.
std::atomic<DeviceData*> g_recordDevice{nullptr};

DeviceData* RecordDevice(void* key)
{
    DeviceData* d = g_recordDevice.load(std::memory_order_acquire);
    if (d && d->key == key)
        return d;
    d = FindDevice(key);
    if (d)
        g_recordDevice.store(d, std::memory_order_release);
    return d;
}

SwapchainData* FindSwapchain(VkSwapchainKHR sc)
{
    std::lock_guard<std::mutex> lk(g_mapLock);
    auto it = g_swapchains.find(sc);
    return it == g_swapchains.end() ? nullptr : it->second;
}

const char* PresentModeName(VkPresentModeKHR m)
{
    switch (m) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
    case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo-relaxed";
    default: return "other";
    }
}

// ---------------------------------------------------------------- instance

VkLayerInstanceCreateInfo* FindInstanceChain(const VkInstanceCreateInfo* ci, VkLayerFunction fn)
{
    auto* p = (VkLayerInstanceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && p->function == fn))
        p = (VkLayerInstanceCreateInfo*)p->pNext;
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out)
{
    VkLayerInstanceCreateInfo* link = FindInstanceChain(ci, VK_LAYER_LINK_INFO);
    if (!link || !link->u.pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    auto create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(ci, alloc, out);
    if (r != VK_SUCCESS)
        return r;

    auto* d = new InstanceData();
    d->instance = *out;
    d->gipa = gipa;
    if (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion)
        d->apiVersion = ci->pApplicationInfo->apiVersion;
#define CG_LOAD(name) d->name = (PFN_vk##name)gipa(*out, "vk" #name);
    CG_INSTANCE_FUNCS(CG_LOAD)
#undef CG_LOAD
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_instances[Key(*out)] = d;
    }
    const char* app = ci->pApplicationInfo && ci->pApplicationInfo->pApplicationName ? ci->pApplicationInfo->pApplicationName : "?";
    const char* engine = ci->pApplicationInfo && ci->pApplicationInfo->pEngineName ? ci->pApplicationInfo->pEngineName : "?";
    cg::Log("vkCreateInstance app=%s engine=%s api=%u.%u extensions=%u", app, engine,
            VK_API_VERSION_MAJOR(d->apiVersion), VK_API_VERSION_MINOR(d->apiVersion), ci->enabledExtensionCount);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* alloc)
{
    InstanceData* d = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_instances.find(Key(instance));
        if (it != g_instances.end()) {
            d = it->second;
            g_instances.erase(it);
        }
    }
    if (!d)
        return;
    d->DestroyInstance(instance, alloc);
    cg::Log("vkDestroyInstance");
    delete d;
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR* ci,
                                                        const VkAllocationCallbacks* alloc, VkSurfaceKHR* out)
{
    InstanceData* d = FindInstance(Key(instance));
    if (!d || !d->CreateWin32SurfaceKHR)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->CreateWin32SurfaceKHR(instance, ci, alloc, out);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_surfaces[*out] = ci->hwnd;
    }
    if (r == VK_SUCCESS)
        cg::ultrawide::NoteWindow(cg::ultrawide::Vk, ci->hwnd);
    cg::Log("vkCreateWin32SurfaceKHR hwnd=%p result=%d", (void*)ci->hwnd, r);
    return r;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks* alloc)
{
    InstanceData* d = FindInstance(Key(instance));
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_surfaces.erase(surface);
    }
    if (d && d->DestroySurfaceKHR)
        d->DestroySurfaceKHR(instance, surface, alloc);
}

// ---------------------------------------------------------------- device

VkLayerDeviceCreateInfo* FindDeviceChain(const VkDeviceCreateInfo* ci, VkLayerFunction fn)
{
    auto* p = (VkLayerDeviceCreateInfo*)ci->pNext;
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == fn))
        p = (VkLayerDeviceCreateInfo*)p->pNext;
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* ci,
                                               const VkAllocationCallbacks* alloc, VkDevice* out)
{
    InstanceData* inst = FindInstance(Key(physical));
    VkLayerDeviceCreateInfo* link = FindDeviceChain(ci, VK_LAYER_LINK_INFO);
    if (!inst || !link || !link->u.pLayerInfo)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    auto create = (PFN_vkCreateDevice)gipa(inst->instance, "vkCreateDevice");
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(physical, ci, alloc, out);
    if (r != VK_SUCCESS)
        return r;

    auto* d = new DeviceData();
    d->device = *out;
    d->physical = physical;
    d->inst = inst;
    d->gdpa = gdpa;
    if (VkLayerDeviceCreateInfo* cb = FindDeviceChain(ci, VK_LOADER_DATA_CALLBACK))
        d->setLoaderData = cb->u.pfnSetDeviceLoaderData;
#define CG_LOAD(name) d->name = (PFN_vk##name)gdpa(*out, "vk" #name);
    CG_DEVICE_FUNCS(CG_LOAD)
#undef CG_LOAD
    inst->GetPhysicalDeviceProperties(physical, &d->props);
    d->portability = d->props.vendorID == 0x106B;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i)
        d->portability = d->portability || strcmp(ci->ppEnabledExtensionNames[i], "VK_KHR_portability_subset") == 0;
    uint32_t n = 0;
    inst->GetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
    d->families.resize(n);
    inst->GetPhysicalDeviceQueueFamilyProperties(physical, &n, d->families.data());
    VkPhysicalDeviceMemoryProperties memProps{};
    if (inst->GetPhysicalDeviceMemoryProperties)
        inst->GetPhysicalDeviceMemoryProperties(physical, &memProps);
    uint32_t blitFormats = 0;
    if (inst->GetPhysicalDeviceFormatProperties) {
        const VkFormat formats[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
        const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        for (uint32_t i = 0; i < 4; ++i) {
            VkFormatProperties fp{};
            inst->GetPhysicalDeviceFormatProperties(physical, formats[i], &fp);
            if ((fp.optimalTilingFeatures & blit) == blit)
                blitFormats |= 1u << i;
        }
    }
    cg::texswap::OnCreateDevice(Key(*out), *out, gdpa, d->setLoaderData, d->props, memProps, d->families.data(), n, blitFormats);
    d->key = Key(*out);
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        g_devices[Key(*out)] = d;
    }
    snprintf(cg::stats.gpuName, sizeof(cg::stats.gpuName), "%s", d->props.deviceName);
    cg::stats.driverVersion = d->props.driverVersion;
    cg::stats.deviceApi = d->props.apiVersion;
    cg::Log("vkCreateDevice gpu=\"%s\" api=%u.%u.%u families=%u loaderData=%d", d->props.deviceName,
            VK_API_VERSION_MAJOR(d->props.apiVersion), VK_API_VERSION_MINOR(d->props.apiVersion),
            VK_API_VERSION_PATCH(d->props.apiVersion), n, d->setLoaderData != nullptr);
    return VK_SUCCESS;
}

void DestroySwapchainResources(SwapchainData* s);

VKAPI_ATTR void VKAPI_CALL CG_DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc)
{
    DeviceData* d = nullptr;
    std::vector<SwapchainData*> orphans;
    if (DeviceData* live = FindDevice(Key(device)))
        cg::post::vk::WaitCompile(live);
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_devices.find(Key(device));
        if (it != g_devices.end()) {
            d = it->second;
            g_devices.erase(it);
        }
        for (auto it2 = g_swapchains.begin(); it2 != g_swapchains.end();) {
            if (it2->second->dev == d) {
                orphans.push_back(it2->second);
                it2 = g_swapchains.erase(it2);
            } else {
                ++it2;
            }
        }
    }
    if (!d)
        return;
    d->DeviceWaitIdle(device);
    cg::post::vk::DeviceGone(d);
    cg::overlay::OnDeviceDestroyed(d);
    cg::texswap::OnDestroyDevice(Key(device));
    for (SwapchainData* s : orphans) {
        DestroySwapchainResources(s);
        delete s;
    }
    d->DestroyDevice(device, alloc);
    cg::Log("vkDestroyDevice presents=%llu overlay_frames=%llu", (unsigned long long)cg::stats.presents.load(),
            (unsigned long long)cg::stats.overlayFrames.load());
    DeviceData* recording = d;
    g_recordDevice.compare_exchange_strong(recording, nullptr);
    delete d;
}

VKAPI_ATTR void VKAPI_CALL CG_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return;
    d->GetDeviceQueue(device, family, index, queue);
    if (*queue) {
        {
            std::lock_guard<std::mutex> lk(g_mapLock);
            d->queueFamily[*queue] = family;
        }
        cg::texswap::OnGetQueue(Key(device), *queue, family);
    }
}

VKAPI_ATTR void VKAPI_CALL CG_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d || !d->GetDeviceQueue2)
        return;
    d->GetDeviceQueue2(device, info, queue);
    if (*queue) {
        {
            std::lock_guard<std::mutex> lk(g_mapLock);
            d->queueFamily[*queue] = info->queueFamilyIndex;
        }
        cg::texswap::OnGetQueue(Key(device), *queue, info->queueFamilyIndex);
    }
}

// ---------------------------------------------------------------- swapchain

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                                                     const VkAllocationCallbacks* alloc, VkSwapchainKHR* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;

    // Transfer source lets the post filter copy the finished frame, sampled lets its Lottes grid read it without a copy.
    // Only what the surface and format support is added; without them only the filter is unavailable or slower.
    VkSwapchainCreateInfoKHR patched = *ci;
    patched.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkImageUsageFlags extra = 0;
#ifdef CG_TEST
    const bool plainUsage = GetEnvironmentVariableA("CHAOSGATE_TEST_PLAIN_USAGE", nullptr, 0) != 0;
#else
    const bool plainUsage = false;
#endif
    auto caps = d->inst ? (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)d->inst->gipa(d->inst->instance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR")
                        : nullptr;
    VkSurfaceCapabilitiesKHR sc{};
    if (!d->portability && !plainUsage && caps && d->inst->GetPhysicalDeviceFormatProperties &&
        caps(d->physical, ci->surface, &sc) == VK_SUCCESS) {
        VkFormatProperties fp{};
        d->inst->GetPhysicalDeviceFormatProperties(d->physical, ci->imageFormat, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)
            extra |= sc.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
            extra |= sc.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    patched.imageUsage |= extra;
    VkResult r = d->CreateSwapchainKHR(device, &patched, alloc, out);
    // A failed create retires oldSwapchain, so only a first swapchain may be retried as the game asked for it.
    if (r != VK_SUCCESS && patched.imageUsage != ci->imageUsage && ci->oldSwapchain == VK_NULL_HANDLE) {
        cg::Log("vkCreateSwapchainKHR with usage 0x%X failed result=%d; retrying with the game's 0x%X", patched.imageUsage, r,
                ci->imageUsage);
        patched.imageUsage = ci->imageUsage;
        r = d->CreateSwapchainKHR(device, ci, alloc, out);
    }
    if (r != VK_SUCCESS) {
        cg::Log("vkCreateSwapchainKHR failed result=%d", r);
        return r;
    }

    cg::post::BackendReset();
    auto* s = new SwapchainData();
    s->handle = *out;
    s->dev = d;
    s->format = ci->imageFormat;
    s->extent = ci->imageExtent;
    s->presentMode = ci->presentMode;
    s->usage = patched.imageUsage;
    uint32_t n = 0;
    d->GetSwapchainImagesKHR(device, *out, &n, nullptr);
    s->images.resize(n);
    d->GetSwapchainImagesKHR(device, *out, &n, s->images.data());
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_surfaces.find(ci->surface);
        s->hwnd = it == g_surfaces.end() ? nullptr : it->second;
        g_swapchains[*out] = s;
    }
    cg::stats.swapchainsCreated++;
    cg::stats.swapWidth = s->extent.width;
    cg::stats.swapHeight = s->extent.height;
    cg::ultrawide::NoteSwapchain(cg::ultrawide::Vk, s->extent.width, s->extent.height);
    cg::stats.swapFormat = s->format;
    cg::stats.swapImages = n;
    cg::stats.presentMode = PresentModeName(s->presentMode);
    cg::Log("vkCreateSwapchainKHR %ux%u format=%d images=%u usage=0x%x mode=%s flags=0x%x hwnd=%p", s->extent.width,
            s->extent.height, s->format, n, patched.imageUsage, PresentModeName(s->presentMode), ci->flags, (void*)s->hwnd);
    return VK_SUCCESS;
}

void DestroySwapchainResources(SwapchainData* s)
{
    DeviceData* d = s->dev;
    VkDevice dev = d->device;
    std::vector<VkFence> live;
    for (VkFence f : s->fences)
        if (f != VK_NULL_HANDLE)
            live.push_back(f);
    if (!live.empty())
        d->WaitForFences(dev, (uint32_t)live.size(), live.data(), VK_TRUE, 2000000000ull);
    cg::post::vk::Destroy(s->post);
    for (VkFence f : s->fences) d->DestroyFence(dev, f, nullptr);
    for (VkSemaphore x : s->semaphores) d->DestroySemaphore(dev, x, nullptr);
    for (VkFramebuffer fb : s->framebuffers) d->DestroyFramebuffer(dev, fb, nullptr);
    for (VkImageView v : s->views) d->DestroyImageView(dev, v, nullptr);
    if (s->pool) d->DestroyCommandPool(dev, s->pool, nullptr);
    if (s->renderPass) d->DestroyRenderPass(dev, s->renderPass, nullptr);
    s->fences.clear();
    s->semaphores.clear();
    s->framebuffers.clear();
    s->views.clear();
    s->cmds.clear();
    s->pool = VK_NULL_HANDLE;
    s->renderPass = VK_NULL_HANDLE;
    s->ready = false;
}

VKAPI_ATTR void VKAPI_CALL CG_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* alloc)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return;
    SwapchainData* s = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = g_swapchains.find(swapchain);
        if (it != g_swapchains.end()) {
            s = it->second;
            g_swapchains.erase(it);
        }
    }
    if (s) {
        DestroySwapchainResources(s);
        delete s;
    }
    d->DestroySwapchainKHR(device, swapchain, alloc);
}

bool CreateSwapchainResources(SwapchainData* s, uint32_t family)
{
    DeviceData* d = s->dev;
    VkDevice dev = d->device;
    s->family = family;

    VkAttachmentDescription att{};
    att.format = s->format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // Write access: the post filter and the overlay begin this pass one right after the other.
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // Chains the final layout transition into the post filter's barriers, which all wait on this stage.
    deps[1].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = 0;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 1;
    rp.pAttachments = &att;
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 2;
    rp.pDependencies = deps;
    if (d->CreateRenderPass(dev, &rp, nullptr, &s->renderPass) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    if (d->CreateCommandPool(dev, &pci, nullptr, &s->pool) != VK_SUCCESS)
        return false;

    const uint32_t n = (uint32_t)s->images.size();
    s->views.resize(n, VK_NULL_HANDLE);
    s->framebuffers.resize(n, VK_NULL_HANDLE);
    s->cmds.resize(n, VK_NULL_HANDLE);
    s->fences.resize(n, VK_NULL_HANDLE);
    s->semaphores.resize(n, VK_NULL_HANDLE);

    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = s->pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = n;
    if (d->AllocateCommandBuffers(dev, &cai, s->cmds.data()) != VK_SUCCESS)
        return false;
    for (VkCommandBuffer cb : s->cmds) {
        if (d->setLoaderData && d->setLoaderData(dev, cb) != VK_SUCCESS)
            return false;
    }

    for (uint32_t i = 0; i < n; ++i) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = s->images[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = s->format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (d->CreateImageView(dev, &vci, nullptr, &s->views[i]) != VK_SUCCESS)
            return false;
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = s->renderPass;
        fci.attachmentCount = 1;
        fci.pAttachments = &s->views[i];
        fci.width = s->extent.width;
        fci.height = s->extent.height;
        fci.layers = 1;
        if (d->CreateFramebuffer(dev, &fci, nullptr, &s->framebuffers[i]) != VK_SUCCESS)
            return false;
        VkFenceCreateInfo fe{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fe.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (d->CreateFence(dev, &fe, nullptr, &s->fences[i]) != VK_SUCCESS)
            return false;
        VkSemaphoreCreateInfo se{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (d->CreateSemaphore(dev, &se, nullptr, &s->semaphores[i]) != VK_SUCCESS)
            return false;
    }
    s->ready = true;
    return true;
}

bool EnsureSwapchainResources(SwapchainData* s, uint32_t family)
{
    if (s->failed)
        return false;
    if (s->ready && s->family == family)
        return true;
    if (s->ready)
        DestroySwapchainResources(s);
    if (!CreateSwapchainResources(s, family)) {
        cg::Log("overlay: could not create swapchain resources; overlay disabled for this swapchain");
        DestroySwapchainResources(s);
        s->failed = true;
        return false;
    }
    return true;
}

struct PostSplit {
    DeviceData* d;
    SwapchainData* s;
    const cg::post::vk::Target* pt;
    VkCommandBuffer cmd;
    uint32_t index;
    const VkRenderPassBeginInfo* rbi;
};

// Inside the overlay's pass: the filter runs between two instances of it, with the image in the present layout.
void RunPostSplit(void* p)
{
    const PostSplit& c = *static_cast<const PostSplit*>(p);
    c.d->CmdEndRenderPass(c.cmd);
    cg::post::vk::Record(c.s->post, *c.pt, c.cmd, c.index, c.s->images[c.index], c.s->framebuffers[c.index]);
    c.d->CmdBeginRenderPass(c.cmd, c.rbi, VK_SUBPASS_CONTENTS_INLINE);
}

// Returns the semaphore the present must wait on instead of the app's, or null to present unchanged.
VkSemaphore RenderOverlay(DeviceData* d, VkQueue queue, SwapchainData* s, uint32_t index, const VkPresentInfoKHR* info)
{
    uint32_t family = UINT32_MAX;
    {
        std::lock_guard<std::mutex> lk(g_mapLock);
        auto it = d->queueFamily.find(queue);
        if (it != d->queueFamily.end())
            family = it->second;
    }
    if (family == UINT32_MAX || family >= d->families.size() || !(d->families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
        return VK_NULL_HANDLE;
    if (!s->hwnd || index >= s->images.size())
        return VK_NULL_HANDLE;
    if (!EnsureSwapchainResources(s, family))
        return VK_NULL_HANDLE;

    cg::overlay::FrameTarget target{};
    target.instance = d->inst->instance;
    target.apiVersion = d->inst->apiVersion;
    target.physical = d->physical;
    target.device = d->device;
    target.deviceKey = d;
    target.queue = queue;
    target.family = family;
    target.renderPass = s->renderPass;
    target.format = s->format;
    target.hwnd = s->hwnd;
    target.width = s->extent.width;
    target.height = s->extent.height;
    target.imageCount = (uint32_t)s->images.size();

    VkDevice dev = d->device;
    VkCommandBuffer cmd = s->cmds[index];
    VkFence fence = s->fences[index];

    return cg::overlay::RenderFrame(target, [&](ImDrawData* dd) -> VkSemaphore {
        {
            cg::perf::Scoped waited{cg::perf::submitWait};
            if (d->WaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS)
                return VK_NULL_HANDLE;
        }
        // A reset fence with no submit behind it would stall the next frame; replace it with a signaled one.
        auto renewFence = [&]() {
            VkFenceCreateInfo fe{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            fe.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            d->DestroyFence(dev, fence, nullptr);
            s->fences[index] = VK_NULL_HANDLE;
            if (d->CreateFence(dev, &fe, nullptr, &s->fences[index]) != VK_SUCCESS) {
                s->fences[index] = VK_NULL_HANDLE;
                s->failed = true;
            }
        };
        d->ResetFences(dev, 1, &fence);
        d->ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (d->BeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
            cg::Log("overlay: vkBeginCommandBuffer failed");
            renewFence();
            return VK_NULL_HANDLE;
        }
        const cg::post::vk::Target pt{d, dev, d->physical, family, s->renderPass, s->format, s->extent, (uint32_t)s->images.size(), s->usage,
                                      s->views.data(), s->fences.data(), d->inst->instance, queue};
        const bool postOver = cg::post::Current().p.overlay != 0;
        if (!postOver)
            cg::post::vk::Record(s->post, pt, cmd, index, s->images[index], s->framebuffers[index]);
        VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rbi.renderPass = s->renderPass;
        rbi.framebuffer = s->framebuffers[index];
        rbi.renderArea.extent = s->extent;
        PostSplit split{d, s, &pt, cmd, index, &rbi};
        if (postOver)
            cg::overlay::BeginPostSplit(&RunPostSplit, &split);
        d->CmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        // Textures were uploaded by textures::ProcessImGui before any viewport rendered.
        ImGui_ImplVulkan_RenderDrawData(dd, cmd);
        d->CmdEndRenderPass(cmd);
        const bool splitDone = postOver && cg::overlay::EndPostSplit();
        if (postOver && !splitDone)
            cg::post::vk::Record(s->post, pt, cmd, index, s->images[index], s->framebuffers[index]);
        if (d->EndCommandBuffer(cmd) != VK_SUCCESS) {
            cg::Log("overlay: vkEndCommandBuffer failed");
            cg::post::vk::Disarm(s->post, index);
            renewFence();
            return VK_NULL_HANDLE;
        }

        std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = info->waitSemaphoreCount;
        si.pWaitSemaphores = info->pWaitSemaphores;
        si.pWaitDstStageMask = stages.data();
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &s->semaphores[index];
        VkResult r = d->QueueSubmit(queue, 1, &si, fence);
        if (r != VK_SUCCESS) {
            cg::Log("overlay: vkQueueSubmit failed result=%d", r);
            cg::post::vk::Disarm(s->post, index);
            renewFence();
            return VK_NULL_HANDLE;
        }
        return s->semaphores[index];
    });
}

VKAPI_ATTR VkResult VKAPI_CALL CG_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info)
{
    DeviceData* d = FindDevice(Key(queue));
    if (!d)
        return VK_ERROR_DEVICE_LOST;
    if (cg::ultrawide::Enabled())
        cg::ultrawide::PublishChat(cg::ultrawide::Vk);
    cg::stats.presents++;
    cg::perf::MinuteTick();
    cg::memory::NewFrame();
    // A loader that skipped vkNegotiateLoaderLayerInterfaceVersion leaves the process unclaimed until the first present.
    if (cg::renderer::Active() == cg::renderer::None)
        cg::renderer::Claim(cg::renderer::Vulkan);
    if (info->swapchainCount == 1 && !cg::overlay::Disabled() && cg::renderer::Active() == cg::renderer::Vulkan) {
        SwapchainData* s = FindSwapchain(info->pSwapchains[0]);
        if (s && s->dev == d) {
            VkSemaphore wait = RenderOverlay(d, queue, s, info->pImageIndices[0], info);
            if (wait != VK_NULL_HANDLE) {
                VkPresentInfoKHR patched = *info;
                patched.waitSemaphoreCount = 1;
                patched.pWaitSemaphores = &wait;
                return d->QueuePresentKHR(queue, &patched);
            }
        }
    }
    return d->QueuePresentKHR(queue, info);
}

// ---------------------------------------------------------------- dispatch

PFN_vkVoidFunction DeviceHook(const char* name);

#define CG_HOOK(fn) if (!strcmp(name, "vk" #fn)) return (PFN_vkVoidFunction)&CG_##fn;

PFN_vkVoidFunction InstanceHook(const char* name)
{
    CG_HOOK(CreateInstance)
    CG_HOOK(DestroyInstance)
    CG_HOOK(CreateDevice)
    CG_HOOK(CreateWin32SurfaceKHR)
    CG_HOOK(DestroySurfaceKHR)
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL CG_GetDeviceProcAddr(VkDevice device, const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL CG_GetInstanceProcAddr(VkInstance instance, const char* name)
{
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)&CG_GetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)&CG_GetDeviceProcAddr;
    if (PFN_vkVoidFunction f = InstanceHook(name))
        return f;
    if (PFN_vkVoidFunction f = DeviceHook(name))
        return f;
    if (!instance)
        return nullptr;
    InstanceData* d = FindInstance(Key(instance));
    return d ? d->gipa(instance, name) : nullptr;
}

bool IsHudViewport(const VkViewport& v)
{
    return v.x == 0 && v.y == 3584 && v.width == 4096 && v.height == -3584 && v.minDepth == 0 && v.maxDepth == 1;
}

VKAPI_ATTR VkResult VKAPI_CALL CG_BeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* info)
{
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    cg::ultrawide::HudReset(cmd);
    cg::hudlayout::Reset(cmd);
    const auto next = d->nextBegin.load(std::memory_order_relaxed);
    return (next ? next : d->BeginCommandBuffer)(cmd, info);
}

VKAPI_ATTR VkResult VKAPI_CALL CG_EndCommandBuffer(VkCommandBuffer cmd)
{
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    cg::ultrawide::HudReset(cmd);
    cg::hudlayout::Reset(cmd);
    const auto next = d->nextEnd.load(std::memory_order_relaxed);
    return (next ? next : d->EndCommandBuffer)(cmd);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetViewport(VkCommandBuffer cmd, uint32_t first, uint32_t count,
                                            const VkViewport* viewports)
{
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    if (cg::ultrawide::Enabled() && first == 0 && count && viewports)
        cg::ultrawide::HudViewport(cmd, count == 1 && IsHudViewport(viewports[0]));
    if (cg::ultrawide::Enabled() && cg::ultrawide::Armed(cg::ultrawide::Vk)) {
        if (first == 0)
            cg::hudlayout::UltrawideViewportSet(cmd);
    } else if (first == 0 && count == 1 && viewports) {
        const VkViewport& v = viewports[0];
        cg::hudlayout::Viewport moved;
        if (cg::hudlayout::OnViewport(cmd, {v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth}, IsHudViewport(v), moved)) {
            const VkViewport out{moved.x, moved.y, moved.width, moved.height, moved.minDepth, moved.maxDepth};
            d->CmdSetViewport(cmd, 0, 1, &out);
            return;
        }
    } else if (first == 0) {
        cg::hudlayout::Reset(cmd);
    }
    d->CmdSetViewport(cmd, first, count, viewports);
}

VKAPI_ATTR void VKAPI_CALL CG_CmdSetScissor(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkRect2D* rects)
{
    DeviceData* d = RecordDevice(Key(cmd));
    if (!d)
        return;
    if (!cg::ultrawide::Enabled() || !cg::ultrawide::Armed(cg::ultrawide::Vk)) {
        cg::hudlayout::ScissorOut moved;
        if (first == 0 && count == 1 && rects &&
            cg::hudlayout::OnScissor(cmd, rects->offset.x, rects->offset.y, rects->offset.x + int32_t(rects->extent.width),
                                     rects->offset.y + int32_t(rects->extent.height), moved)) {
            if (moved.setViewport) {
                const VkViewport viewport{moved.viewport.x, moved.viewport.y, moved.viewport.width, moved.viewport.height,
                                          moved.viewport.minDepth, moved.viewport.maxDepth};
                d->CmdSetViewport(cmd, 0, 1, &viewport);
            }
            if (moved.remap) {
                const VkRect2D rect{{moved.left, moved.top},
                                    {uint32_t(moved.right - moved.left), uint32_t(moved.bottom - moved.top)}};
                d->CmdSetScissor(cmd, 0, 1, &rect);
                return;
            }
        }
        d->CmdSetScissor(cmd, first, count, rects);
        return;
    }
    if (!(first == 0 && count == 1 && rects)) {
        d->CmdSetScissor(cmd, first, count, rects);
        return;
    }
    const int32_t left = rects->offset.x, top = rects->offset.y;
    const int32_t right = left + int32_t(rects->extent.width), bottom = top + int32_t(rects->extent.height);
    cg::ultrawide::HudScissor hud{};
    if (!cg::ultrawide::Scissor(cg::ultrawide::Vk, cmd, left, top, right, bottom, hud))
        hud = {};
    // HUD layout moves groups from where ultrawide put them.
    cg::hudlayout::ScissorOut moved;
    const cg::hudlayout::UltrawideIn uw{hud.setViewport, hud.remap, hud.left, hud.right};
    if (!cg::hudlayout::OnUltrawideScissor(cg::ultrawide::Vk, cmd, left, top, right, bottom, uw, 3584, -3584, moved))
        moved = {};
    if (moved.setViewport) {
        const VkViewport viewport{moved.viewport.x, moved.viewport.y, moved.viewport.width, moved.viewport.height,
                                  moved.viewport.minDepth, moved.viewport.maxDepth};
        d->CmdSetViewport(cmd, 0, 1, &viewport);
    } else if (hud.setViewport) {
        const VkViewport viewport{hud.viewportX, 3584, 4096, -3584, 0, 1};
        d->CmdSetViewport(cmd, 0, 1, &viewport);
    }
    if (moved.remap) {
        const VkRect2D rect{{moved.left, moved.top}, {uint32_t(moved.right - moved.left), uint32_t(moved.bottom - moved.top)}};
        d->CmdSetScissor(cmd, 0, 1, &rect);
        return;
    }
    if (hud.remap) {
        VkRect2D rect = *rects;
        rect.offset.x = hud.left;
        rect.extent.width = uint32_t(hud.right - hud.left);
        d->CmdSetScissor(cmd, 0, 1, &rect);
        return;
    }
    d->CmdSetScissor(cmd, first, count, rects);
}

VKAPI_ATTR VkResult VKAPI_CALL CG_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* i, const VkAllocationCallbacks* a, VkPipeline* o) { auto* dev = FindDevice(Key(d)); if (!dev || !dev->CreateGraphicsPipelines) return VK_ERROR_INITIALIZATION_FAILED; VkResult res = dev->CreateGraphicsPipelines(d, c, n, i, a, o); if (res == VK_SUCCESS) cg::smoothfields::OnCreateGraphicsPipelines(d, dev->CreateShaderModule, dev->DestroyShaderModule, dev->CreateGraphicsPipelines, dev->DestroyPipeline, n, i, a, o); return res; }
VKAPI_ATTR void VKAPI_CALL CG_DestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks* a) { auto* dev = FindDevice(Key(d)); if (!dev || !dev->DestroyPipeline) return; cg::smoothfields::OnDestroyPipeline(d, dev->DestroyPipeline, p); dev->DestroyPipeline(d, p, a); }
VKAPI_ATTR void VKAPI_CALL CG_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { auto* dev = RecordDevice(Key(cb)); if (!dev || !dev->CmdBindPipeline) return; if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) p = cg::smoothfields::ResolvePipeline(dev->device, dev->CreateShaderModule, dev->DestroyShaderModule, dev->CreateGraphicsPipelines, dev->DestroyPipeline, p); dev->CmdBindPipeline(cb, bp, p); }
VKAPI_ATTR VkResult VKAPI_CALL CG_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* ci,
                                                    const VkAllocationCallbacks* alloc, VkShaderModule* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d || !d->CreateShaderModule)
        return VK_ERROR_INITIALIZATION_FAILED;
    return cg::shaderpatch::CreateVk(d->CreateShaderModule, device, ci, alloc, out);
}

// Chains to texswap's hook when it has one, as the game would have.
void ResolveRecordingChain(VkDevice device, const char* name)
{
    const bool begin = !strcmp(name, "vkBeginCommandBuffer");
    if (!device || (!begin && strcmp(name, "vkEndCommandBuffer")))
        return;
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return;
    PFN_vkVoidFunction hook = cg::texswap::DeviceHook(name, Key(device));
    if (begin)
        d->nextBegin.store(hook ? reinterpret_cast<PFN_vkBeginCommandBuffer>(hook) : d->BeginCommandBuffer);
    else
        d->nextEnd.store(hook ? reinterpret_cast<PFN_vkEndCommandBuffer>(hook) : d->EndCommandBuffer);
}

PFN_vkVoidFunction DeviceHook(const char* name)
{
    CG_HOOK(DestroyDevice)
    CG_HOOK(GetDeviceQueue)
    CG_HOOK(GetDeviceQueue2)
    CG_HOOK(CreateSwapchainKHR)
    CG_HOOK(DestroySwapchainKHR)
    CG_HOOK(QueuePresentKHR)
    CG_HOOK(CreateShaderModule)
    CG_HOOK(CreateGraphicsPipelines)
    CG_HOOK(DestroyPipeline)
    CG_HOOK(CmdBindPipeline)
    if (cg::ultrawide::Enabled() || cg::hudlayout::Enabled()) {
        if (!cg::ultrawide::Enabled() && !strcmp(name, "vkCmdSetScissor"))
            cg::hudlayout::HooksInstalled();
        CG_HOOK(BeginCommandBuffer)
        CG_HOOK(EndCommandBuffer)
        CG_HOOK(CmdSetViewport)
        CG_HOOK(CmdSetScissor)
    }
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL CG_GetDeviceProcAddr(VkDevice device, const char* name)
{
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)&CG_GetDeviceProcAddr;
    if (PFN_vkVoidFunction f = DeviceHook(name)) {
        ResolveRecordingChain(device, name);
        return f;
    }
    if (!device)
        return nullptr;
    if (PFN_vkVoidFunction f = cg::texswap::DeviceHook(name, Key(device)))
        return f;
    DeviceData* d = FindDevice(Key(device));
    return d ? d->gdpa(device, name) : nullptr;
}

#undef CG_HOOK

// ImGui's Vulkan backend allocates its own command buffers; they need the loader's dispatch pointer.
VKAPI_ATTR VkResult VKAPI_CALL Wrapped_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* out)
{
    DeviceData* d = FindDevice(Key(device));
    if (!d)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = d->AllocateCommandBuffers(device, info, out);
    if (r == VK_SUCCESS && d->setLoaderData) {
        for (uint32_t i = 0; i < info->commandBufferCount; ++i)
            d->setLoaderData(device, out[i]);
    }
    return r;
}

// Counts the backend's texture-upload queue waits.
VKAPI_ATTR VkResult VKAPI_CALL Counted_QueueWaitIdle(VkQueue queue)
{
    DeviceData* d = FindDevice(Key(queue));
    if (!d || !d->QueueWaitIdle)
        return VK_ERROR_DEVICE_LOST;
    cg::perf::queueWaits.fetch_add(1, std::memory_order_relaxed);
    cg::perf::queueWaitsTotal.fetch_add(1, std::memory_order_relaxed);
    return d->QueueWaitIdle(queue);
}

} // namespace

namespace cg::overlay {

PFN_vkVoidFunction BackendLoader(const char* name, void* user)
{
    auto* d = static_cast<DeviceData*>(user);
    if (!strcmp(name, "vkAllocateCommandBuffers"))
        return (PFN_vkVoidFunction)&Wrapped_AllocateCommandBuffers;
    if (!strcmp(name, "vkQueueWaitIdle"))
        return (PFN_vkVoidFunction)&Counted_QueueWaitIdle;
    static const char* const instancePrefixes[] = {"vkGetPhysicalDevice", "vkEnumeratePhysicalDevice", "vkEnumerateDevice",
                                                   "vkDestroySurface", "vkDestroyInstance", "vkCreateDevice"};
    for (const char* prefix : instancePrefixes)
        if (!strncmp(name, prefix, strlen(prefix)))
            return d->inst->gipa(d->inst->instance, name);
    if (PFN_vkVoidFunction f = d->gdpa(d->device, name))
        return f;
    return d->inst->gipa(d->inst->instance, name);
}

namespace {
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL PresetDeviceProc(VkDevice device, const char* name)
{
    DeviceData* d = device && name ? FindDevice(Key(device)) : nullptr;
    return d ? BackendLoader(name, d) : nullptr;
}
} // namespace

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL PresetInstanceProc(VkInstance instance, const char* name)
{
    if (!name)
        return nullptr;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)&PresetDeviceProc;
    InstanceData* i = nullptr;
    if (instance)
        i = FindInstance(Key(instance));
    else {
        std::lock_guard<std::mutex> lk(g_mapLock);
        if (!g_instances.empty())
            i = g_instances.begin()->second;
    }
    return i ? i->gipa(instance, name) : nullptr;
}

VkResult CreateSurface(void* deviceKey, HWND hwnd, VkSurfaceKHR* out)
{
    auto* d = static_cast<DeviceData*>(deviceKey);
    if (!d || !d->inst->CreateWin32SurfaceKHR)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkWin32SurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    ci.hinstance = GetModuleHandleW(nullptr);
    ci.hwnd = hwnd;
    return d->inst->CreateWin32SurfaceKHR(d->inst->instance, &ci, nullptr, out);
}

void WaitDeviceIdle(void* deviceKey)
{
    auto* d = static_cast<DeviceData*>(deviceKey);
    d->DeviceWaitIdle(d->device);
}

} // namespace cg::overlay

extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* p)
{
    if (!p || p->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || p->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    p->loaderLayerInterfaceVersion = 2;
    p->pfnGetInstanceProcAddr = &CG_GetInstanceProcAddr;
    p->pfnGetDeviceProcAddr = &CG_GetDeviceProcAddr;
    p->pfnGetPhysicalDeviceProcAddr = nullptr;
    cg::Log("layer negotiated (interface 2)");
    if (!cg::renderer::Claim(cg::renderer::Vulkan))
        cg::Log("the DX12 overlay is active in this process; the Vulkan layer only passes calls through");
    return VK_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        // The loader unloads layers on vkDestroyInstance; the window subclass must outlive that.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        cg::dx12::OnAttach(self);
    } else if (reason == DLL_THREAD_ATTACH) {
        // Thread attach stays on: new threads get the root breakpoints from memory.cpp's worker.
        cg::memory::OnThreadAttach();
    }
    return TRUE;
}
