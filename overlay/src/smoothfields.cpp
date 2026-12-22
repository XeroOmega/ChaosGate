#include "smoothfields.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>
#include "log.h"
#include "ultrawide.h"
namespace cg::smoothfields {
namespace {
#include "smoothfields_spirv.inc"
uint32_t Bits(float f) { uint32_t u; std::memcpy(&u, &f, sizeof(u)); return u; }
std::atomic<bool> g_enabled{false};
std::atomic<int> g_taps{4};
std::atomic<float> g_spread{1.0f};
std::atomic<uint32_t> g_gen{1};
std::once_flag g_initOnce;
void InitFromIni() {
    const auto ini = HomeDir() + L"\\overlay.ini";
    g_enabled = GetPrivateProfileIntW(L"smoothfields", L"enabled", 0, ini.c_str()) == 1;
    g_taps = std::clamp<int>(GetPrivateProfileIntW(L"smoothfields", L"taps", 4, ini.c_str()), 2, 8);
    wchar_t t[32] = {}; GetPrivateProfileStringW(L"smoothfields", L"softness", L"1", t, 32, ini.c_str());
    float s = std::wcstof(t, nullptr);
    g_spread = !std::isfinite(s) ? 1.0f : s < 0.5f ? 0.0f : std::clamp(s, 1.0f, 3.0f);
}
struct SavedStage {
    VkShaderStageFlagBits stage; VkShaderModule module; std::string name;
    bool hasSpec = false; std::vector<VkSpecializationMapEntry> mapEntries; std::vector<uint8_t> specData;
};
struct SavedPipeline {
    VkDevice device = VK_NULL_HANDLE; bool restricted = false; uint32_t builtGen = 0;
    VkPipeline smooth = VK_NULL_HANDLE; std::vector<VkPipeline> retired;
    VkPipelineCreateFlags flags = 0; std::vector<SavedStage> stages;
    VkPipelineVertexInputStateCreateInfo vi{};
    std::vector<VkVertexInputBindingDescription> viBindings;
    std::vector<VkVertexInputAttributeDescription> viAttrs;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    bool hasTess = false; VkPipelineTessellationStateCreateInfo tess{};
    bool hasVp = false; VkPipelineViewportStateCreateInfo vp{}; std::vector<VkViewport> viewports; std::vector<VkRect2D> scissors;
    VkPipelineRasterizationStateCreateInfo rast{};
    bool hasMs = false; VkPipelineMultisampleStateCreateInfo ms{}; std::vector<VkSampleMask> sampleMasks;
    bool hasDs = false; VkPipelineDepthStencilStateCreateInfo ds{};
    bool hasCb = false; VkPipelineColorBlendStateCreateInfo cb{}; std::vector<VkPipelineColorBlendAttachmentState> cbAttachments;
    bool hasDyn = false; VkPipelineDynamicStateCreateInfo dyn{}; std::vector<VkDynamicState> dynStates;
    bool hasDynRender = false; std::vector<VkFormat> colorFormats; VkFormat depthFormat = VK_FORMAT_UNDEFINED, stencilFormat = VK_FORMAT_UNDEFINED; uint32_t viewMask = 0;
    VkPipelineLayout layout = VK_NULL_HANDLE; VkRenderPass renderPass = VK_NULL_HANDLE; uint32_t subpass = 0;
};
std::mutex g_lock; std::unordered_map<uint64_t, bool> g_modules; std::unordered_map<uint64_t, SavedPipeline> g_pipelines;
template<size_t N>
void BuildSpirv(std::vector<uint32_t>& code, const uint32_t (&w)[N], size_t kAt, size_t bAt, size_t tAt, size_t sAt) {
    float k = 1; const bool r = ultrawide::VkSceneRemap(k);
    code.assign(std::begin(w), std::end(w));
    code[kAt] = Bits(r ? k : 1.0f); code[bAt] = Bits(r ? (1.0f - k) / 2 : 0.0f);
    code[tAt] = Bits(float(g_taps)); code[sAt] = Bits(g_spread);
}
VkPipeline BuildSmoothed(SavedPipeline& sp, PFN_vkCreateShaderModule cm, PFN_vkDestroyShaderModule dm, PFN_vkCreateGraphicsPipelines cp) {
    if (!cm || !dm || !cp) return VK_NULL_HANDLE;
    std::vector<uint32_t> code;
    if (sp.restricted) BuildSpirv(code, smoothRestrict, smoothRestrictK, smoothRestrictB, smoothRestrictTaps, smoothRestrictSpread);
    else BuildSpirv(code, smoothUnchecked, smoothUncheckedK, smoothUncheckedB, smoothUncheckedTaps, smoothUncheckedSpread);
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = code.size() * sizeof(uint32_t); smci.pCode = code.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    if (cm(sp.device, &smci, nullptr, &mod) != VK_SUCCESS || !mod) return VK_NULL_HANDLE;
    std::vector<VkSpecializationInfo> specs(sp.stages.size());
    std::vector<VkPipelineShaderStageCreateInfo> stages(sp.stages.size());
    for (size_t i = 0; i < sp.stages.size(); ++i) {
        auto& st = stages[i]; st = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = sp.stages[i].stage; st.module = (st.stage == VK_SHADER_STAGE_FRAGMENT_BIT) ? mod : sp.stages[i].module; st.pName = sp.stages[i].name.c_str();
        if (sp.stages[i].hasSpec) { specs[i] = {uint32_t(sp.stages[i].mapEntries.size()), sp.stages[i].mapEntries.data(), sp.stages[i].specData.size(), sp.stages[i].specData.data()}; st.pSpecializationInfo = &specs[i]; }
    }
    auto vi = sp.vi; vi.vertexBindingDescriptionCount = uint32_t(sp.viBindings.size()); vi.pVertexBindingDescriptions = sp.viBindings.data(); vi.vertexAttributeDescriptionCount = uint32_t(sp.viAttrs.size()); vi.pVertexAttributeDescriptions = sp.viAttrs.data();
    auto vp = sp.vp; if (sp.hasVp) { vp.viewportCount = uint32_t(sp.viewports.size()); vp.pViewports = sp.viewports.empty() ? nullptr : sp.viewports.data(); vp.scissorCount = uint32_t(sp.scissors.size()); vp.pScissors = sp.scissors.empty() ? nullptr : sp.scissors.data(); }
    auto ms = sp.ms; if (sp.hasMs) ms.pSampleMask = sp.sampleMasks.empty() ? nullptr : sp.sampleMasks.data();
    auto cb = sp.cb; if (sp.hasCb) { cb.attachmentCount = uint32_t(sp.cbAttachments.size()); cb.pAttachments = sp.cbAttachments.data(); }
    auto dyn = sp.dyn; if (sp.hasDyn) { dyn.dynamicStateCount = uint32_t(sp.dynStates.size()); dyn.pDynamicStates = sp.dynStates.data(); }
    VkPipelineRenderingCreateInfo dr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    if (sp.hasDynRender) { dr.viewMask = sp.viewMask; dr.colorAttachmentCount = uint32_t(sp.colorFormats.size()); dr.pColorAttachmentFormats = sp.colorFormats.data(); dr.depthAttachmentFormat = sp.depthFormat; dr.stencilAttachmentFormat = sp.stencilFormat; }
    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, sp.hasDynRender ? &dr : nullptr, sp.flags & ~VK_PIPELINE_CREATE_DERIVATIVE_BIT, uint32_t(stages.size()), stages.data(), &vi, &sp.ia, sp.hasTess ? &sp.tess : nullptr, sp.hasVp ? &vp : nullptr, &sp.rast, sp.hasMs ? &ms : nullptr, sp.hasDs ? &sp.ds : nullptr, sp.hasCb ? &cb : nullptr, sp.hasDyn ? &dyn : nullptr, sp.layout, sp.renderPass, sp.subpass};
    VkPipeline out = VK_NULL_HANDLE;
    const VkResult res = cp(sp.device, VK_NULL_HANDLE, 1, &gpci, nullptr, &out);
    dm(sp.device, mod, nullptr);
    return res == VK_SUCCESS ? out : VK_NULL_HANDLE;
}
} // namespace
bool Enabled() { std::call_once(g_initOnce, InitFromIni); return g_enabled; }
void ReadIniSettings() { std::call_once(g_initOnce, InitFromIni); InitFromIni(); ++g_gen; }
void SetSettings(bool en, int taps, float soft) {
    std::call_once(g_initOnce, InitFromIni);
    int ct = std::clamp(taps, 2, 8);
    float cs = !std::isfinite(soft) ? 1.0f : soft < 0.5f ? 0.0f : std::clamp(soft, 1.0f, 3.0f);
    if (g_enabled.exchange(en) != en || g_taps.exchange(ct) != ct || g_spread.exchange(cs) != cs) {
        ++g_gen; Log("smoothfields: %s (softness %.2f, taps %d)", en ? "on" : "off", cs, ct);
    }
}
void OnShaderModuleCreated(VkDevice, VkShaderModule mod, size_t sz, uint64_t h) {
    if (!mod) return;
    bool r = (sz == 3093 * 4 && h == 0xb7d1ee3639a6b34cULL);
    if (!r && !(sz == 3051 * 4 && h == 0xf1bf00fe4bc1d827ULL)) return;
    std::lock_guard<std::mutex> lk(g_lock); g_modules[uint64_t(mod)] = r;
}
void OnCreateGraphicsPipelines(VkDevice dev, PFN_vkCreateShaderModule cm, PFN_vkDestroyShaderModule dm, PFN_vkCreateGraphicsPipelines cp, PFN_vkDestroyPipeline, uint32_t cnt, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks*, const VkPipeline* pipes) {
    if (!infos || !pipes) return;
    std::lock_guard<std::mutex> lk(g_lock);
    for (uint32_t i = 0; i < cnt; ++i) {
        if (!pipes[i]) continue;
        const auto& ci = infos[i]; bool ok = false, r = false;
        for (uint32_t s = 0; s < ci.stageCount; ++s)
            if (ci.pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
                auto it = g_modules.find(uint64_t(ci.pStages[s].module));
                if (it != g_modules.end()) { ok = true; r = it->second; break; }
            }
        if (!ok) continue;
        SavedPipeline sp; sp.device = dev; sp.restricted = r; sp.flags = ci.flags; sp.layout = ci.layout; sp.renderPass = ci.renderPass; sp.subpass = ci.subpass;
        for (uint32_t s = 0; s < ci.stageCount; ++s) {
            SavedStage st{ci.pStages[s].stage, ci.pStages[s].module, ci.pStages[s].pName ? ci.pStages[s].pName : "main"};
            if (auto* spc = ci.pStages[s].pSpecializationInfo) {
                st.hasSpec = true;
                if (spc->pMapEntries && spc->mapEntryCount) st.mapEntries.assign(spc->pMapEntries, spc->pMapEntries + spc->mapEntryCount);
                if (spc->pData && spc->dataSize) { auto* b = static_cast<const uint8_t*>(spc->pData); st.specData.assign(b, b + spc->dataSize); }
            }
            sp.stages.push_back(std::move(st));
        }
        if (ci.pVertexInputState) { sp.vi = *ci.pVertexInputState; sp.vi.pNext = nullptr; if (sp.vi.pVertexBindingDescriptions && sp.vi.vertexBindingDescriptionCount) sp.viBindings.assign(sp.vi.pVertexBindingDescriptions, sp.vi.pVertexBindingDescriptions + sp.vi.vertexBindingDescriptionCount); if (sp.vi.pVertexAttributeDescriptions && sp.vi.vertexAttributeDescriptionCount) sp.viAttrs.assign(sp.vi.pVertexAttributeDescriptions, sp.vi.pVertexAttributeDescriptions + sp.vi.vertexAttributeDescriptionCount); }
        if (ci.pInputAssemblyState) { sp.ia = *ci.pInputAssemblyState; sp.ia.pNext = nullptr; }
        if (ci.pTessellationState) { sp.hasTess = true; sp.tess = *ci.pTessellationState; sp.tess.pNext = nullptr; }
        if (ci.pViewportState) { sp.hasVp = true; sp.vp = *ci.pViewportState; sp.vp.pNext = nullptr; if (sp.vp.pViewports && sp.vp.viewportCount) sp.viewports.assign(sp.vp.pViewports, sp.vp.pViewports + sp.vp.viewportCount); if (sp.vp.pScissors && sp.vp.scissorCount) sp.scissors.assign(sp.vp.pScissors, sp.vp.pScissors + sp.vp.scissorCount); }
        if (ci.pRasterizationState) { sp.rast = *ci.pRasterizationState; sp.rast.pNext = nullptr; }
        if (ci.pMultisampleState) { sp.hasMs = true; sp.ms = *ci.pMultisampleState; sp.ms.pNext = nullptr; if (sp.ms.pSampleMask) sp.sampleMasks.assign(sp.ms.pSampleMask, sp.ms.pSampleMask + std::max(1u, (uint32_t(sp.ms.rasterizationSamples) + 31) / 32)); }
        if (ci.pDepthStencilState) { sp.hasDs = true; sp.ds = *ci.pDepthStencilState; sp.ds.pNext = nullptr; }
        if (ci.pColorBlendState) { sp.hasCb = true; sp.cb = *ci.pColorBlendState; sp.cb.pNext = nullptr; if (sp.cb.pAttachments && sp.cb.attachmentCount) sp.cbAttachments.assign(sp.cb.pAttachments, sp.cb.pAttachments + sp.cb.attachmentCount); }
        if (ci.pDynamicState) { sp.hasDyn = true; sp.dyn = *ci.pDynamicState; sp.dyn.pNext = nullptr; if (sp.dyn.pDynamicStates && sp.dyn.dynamicStateCount) sp.dynStates.assign(sp.dyn.pDynamicStates, sp.dyn.pDynamicStates + sp.dyn.dynamicStateCount); }
        for (auto* e = static_cast<const VkBaseInStructure*>(ci.pNext); e; e = e->pNext)
            if (e->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) { auto* dr = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(e); sp.hasDynRender = true; sp.viewMask = dr->viewMask; sp.depthFormat = dr->depthAttachmentFormat; sp.stencilFormat = dr->stencilAttachmentFormat; if (dr->pColorAttachmentFormats && dr->colorAttachmentCount) sp.colorFormats.assign(dr->pColorAttachmentFormats, dr->pColorAttachmentFormats + dr->colorAttachmentCount); break; }
        if (Enabled()) { sp.builtGen = g_gen; sp.smooth = BuildSmoothed(sp, cm, dm, cp); }
        g_pipelines[uint64_t(pipes[i])] = std::move(sp);
    }
}
VkPipeline ResolvePipeline(VkDevice, PFN_vkCreateShaderModule cm, PFN_vkDestroyShaderModule dm, PFN_vkCreateGraphicsPipelines cp, PFN_vkDestroyPipeline, VkPipeline stock) {
    if (!Enabled() || !stock) return stock;
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_pipelines.find(uint64_t(stock));
    if (it == g_pipelines.end()) return stock;
    auto& sp = it->second; uint32_t gen = g_gen;
    if (!sp.smooth || sp.builtGen != gen) {
        VkPipeline ns = BuildSmoothed(sp, cm, dm, cp);
        if (ns) { if (sp.smooth) sp.retired.push_back(sp.smooth); sp.smooth = ns; sp.builtGen = gen; }
    }
    return sp.smooth ? sp.smooth : stock;
}
void OnDestroyPipeline(VkDevice dev, PFN_vkDestroyPipeline dp, VkPipeline p) {
    if (!p) return; std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_pipelines.find(uint64_t(p)); if (it == g_pipelines.end()) return;
    if (dp) { if (it->second.smooth) dp(dev, it->second.smooth, nullptr); for (auto o : it->second.retired) dp(dev, o, nullptr); }
    g_pipelines.erase(it);
}
void OnDeviceDestroyed(VkDevice dev, PFN_vkDestroyPipeline dp) {
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto it = g_pipelines.begin(); it != g_pipelines.end();) {
        if (it->second.device == dev) {
            if (dp) { if (it->second.smooth) dp(dev, it->second.smooth, nullptr); for (auto o : it->second.retired) dp(dev, o, nullptr); }
            it = g_pipelines.erase(it);
        } else ++it;
    }
}
} // namespace cg::smoothfields
