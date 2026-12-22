#include "shaderpatch.h"

#include <cstring>
#include <string>

#include "log.h"
#include "smoothfields.h"
#include "ultrawide.h"

namespace cg::shaderpatch {
namespace {

const std::vector<VkPatch>& VkList()
{
    static const std::vector<VkPatch> list = [] {
        std::vector<VkPatch> l;
        try {
            ultrawide::AddVkPatches(l);
        } catch (...) {
            l.clear();
        }
        return l;
    }();
    return list;
}

const std::vector<DxPatch>& DxList()
{
    static const std::vector<DxPatch> list = [] {
        std::vector<DxPatch> l;
        try {
            ultrawide::AddDxPatches(l);
        } catch (...) {
            l.clear();
        }
        return l;
    }();
    return list;
}

template<class T>
struct alignas(void*) PipelinePart {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    T value;
};

size_t PipelinePartSize(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type)
{
    switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: return sizeof(PipelinePart<ID3D12RootSignature*>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return sizeof(PipelinePart<D3D12_SHADER_BYTECODE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: return sizeof(PipelinePart<D3D12_STREAM_OUTPUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: return sizeof(PipelinePart<D3D12_BLEND_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: return sizeof(PipelinePart<D3D12_RASTERIZER_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: return sizeof(PipelinePart<D3D12_DEPTH_STENCIL_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: return sizeof(PipelinePart<D3D12_DEPTH_STENCIL_DESC1>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: return sizeof(PipelinePart<D3D12_INPUT_LAYOUT_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: return sizeof(PipelinePart<D3D12_RT_FORMAT_ARRAY>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: return sizeof(PipelinePart<DXGI_SAMPLE_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: return sizeof(PipelinePart<D3D12_CACHED_PIPELINE_STATE>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: return sizeof(PipelinePart<D3D12_VIEW_INSTANCING_DESC>);
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: return sizeof(PipelinePart<UINT>);
    default: return 0;
    }
}

bool IsShaderPart(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type)
{
    switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: return true;
    default: return false;
    }
}

#ifdef CG_TEST
// Test builds keep the stock module in logs for offline checks; an existing file is kept.
void DumpStock(const char* name, uint64_t hash, const void* data, size_t size)
{
    std::wstring file = HomeDir() + L"\\logs\\shader-";
    for (const char* c = name; *c; ++c)
        file += *c == ' ' ? L'-' : wchar_t(static_cast<unsigned char>(*c));
    wchar_t tail[32];
    swprintf(tail, 32, L"-%016llx.bin", static_cast<unsigned long long>(hash));
    file += tail;
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    const bool ok = WriteFile(h, data, DWORD(size), &written, nullptr) && written == size;
    CloseHandle(h);
    if (!ok)
        DeleteFileW(file.c_str());
    else
        Log("shader patch: stock %s saved (%zu bytes)", name, size);
}
#endif

template<class Patch, class Code>
size_t ApplyAll(const std::vector<Patch>& list, size_t size, uint64_t hash, Code& code, const Patch** applied,
                size_t capacity)
{
    size_t n = 0;
#ifdef CG_TEST
    bool dumped = false;
#endif
    for (const Patch& p : list) {
        if (p.size != size || p.hash != hash)
            continue;
#ifdef CG_TEST
        if (!dumped)
            DumpStock(p.name, hash, code.data(), size);
        dumped = true;
#endif
        Code before = code;
        if (n < capacity && p.apply(code)) {
            applied[n++] = &p;
            continue;
        }
        code.swap(before);
        Log("shader patch: %s not applied", p.name);
        if (p.result)
            p.result(false);
    }
    return n;
}

template<class Patch>
void Report(const Patch* const* applied, size_t n, bool accepted, long code)
{
    for (size_t i = 0; i < n; ++i) {
        if (accepted)
            Log("shader patch: %s accepted", applied[i]->name);
        else
            Log("shader patch: %s refused (0x%08lX); original used", applied[i]->name, (unsigned long)code);
        if (applied[i]->result)
            applied[i]->result(accepted);
    }
}

constexpr size_t kMaxChain = 8;

} // namespace

uint64_t Fnv1a(const void* data, size_t size)
{
    uint64_t hash = 0xcbf29ce484222325ULL;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
    return hash;
}

bool VkWanted() { return !VkList().empty(); }
bool DxWanted() { return !DxList().empty(); }

VkResult CreateVk(PFN_vkCreateShaderModule next, VkDevice device, const VkShaderModuleCreateInfo* ci,
                  const VkAllocationCallbacks* alloc, VkShaderModule* out)
{
    if (!ci || !ci->pCode || ci->codeSize % sizeof(uint32_t))
        return next(device, ci, alloc, out);
    const auto& list = VkList();
    bool sized = false;
    for (const VkPatch& p : list)
        sized |= p.size == ci->codeSize;
    if (!sized && ci->codeSize != 3051 * 4 && ci->codeSize != 3093 * 4)
        return next(device, ci, alloc, out);
    const uint64_t hash = Fnv1a(ci->pCode, ci->codeSize);
    const bool isSf = (ci->codeSize == 3051 * 4 && hash == 0xf1bf00fe4bc1d827ULL) || (ci->codeSize == 3093 * 4 && hash == 0xb7d1ee3639a6b34cULL);

    const VkPatch* applied[kMaxChain];
    size_t n = 0;
    std::vector<uint32_t> code;
    try {
        code.assign(ci->pCode, ci->pCode + ci->codeSize / sizeof(uint32_t));
        n = ApplyAll(list, ci->codeSize, hash, code, applied, kMaxChain);
    } catch (...) {
        Log("shader patch: out of memory; original used");
        return next(device, ci, alloc, out);
    }
    if (!n) { VkResult r0 = next(device, ci, alloc, out); if (r0 == VK_SUCCESS && isSf) smoothfields::OnShaderModuleCreated(device, *out, ci->codeSize, hash); return r0; }

    VkShaderModuleCreateInfo patched = *ci;
    patched.pCode = code.data();
    patched.codeSize = code.size() * sizeof(uint32_t);
    const VkResult r = next(device, &patched, alloc, out);
    Report(applied, n, r == VK_SUCCESS, long(r));
    VkResult fr = (r == VK_SUCCESS) ? r : next(device, ci, alloc, out);
    if (fr == VK_SUCCESS && isSf) smoothfields::OnShaderModuleCreated(device, *out, ci->codeSize, hash);
    return fr;
}

HRESULT CreateDx(CreatePipelineFn next, ID3D12Device2* device, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID iid,
                 void** out)
{
    alignas(void*) unsigned char stream[4096];
    if (!desc || !desc->pPipelineStateSubobjectStream || desc->SizeInBytes > sizeof(stream))
        return next(device, desc, iid, out);
    const auto& list = DxList();
    std::memcpy(stream, desc->pPipelineStateSubobjectStream, desc->SizeInBytes);

    // Two shader stages at most are patched per pipeline; the buffers live until the create call returns.
    std::vector<unsigned char> buffers[2];
    const DxPatch* applied[kMaxChain];
    size_t n = 0, used = 0;
    bool cached = false;
    try {
        for (size_t offset = 0; offset < desc->SizeInBytes;) {
            const size_t remaining = desc->SizeInBytes - offset;
            if (remaining < sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE)) {
                Report(applied, n, false, long(S_FALSE));
                return next(device, desc, iid, out);
            }
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
            std::memcpy(&type, stream + offset, sizeof(type));
            const size_t step = PipelinePartSize(type);
            if (!step || step > remaining) {
                Report(applied, n, false, long(S_FALSE));
                return next(device, desc, iid, out);
            }
            if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) {
                PipelinePart<D3D12_CACHED_PIPELINE_STATE> part;
                std::memcpy(&part, stream + offset, sizeof(part));
                cached = part.value.CachedBlobSizeInBytes != 0;
            } else if (IsShaderPart(type) && used < 2) {
                PipelinePart<D3D12_SHADER_BYTECODE> part;
                std::memcpy(&part, stream + offset, sizeof(part));
                const auto& shader = part.value;
                bool sized = false;
                for (const DxPatch& p : list)
                    sized |= p.size == shader.BytecodeLength;
                if (sized && shader.pShaderBytecode) {
                    const uint64_t hash = Fnv1a(shader.pShaderBytecode, shader.BytecodeLength);
                    auto& buffer = buffers[used];
                    const auto* bytes = static_cast<const unsigned char*>(shader.pShaderBytecode);
                    buffer.assign(bytes, bytes + shader.BytecodeLength);
                    const size_t got = ApplyAll(list, shader.BytecodeLength, hash, buffer, applied + n, kMaxChain - n);
                    if (got) {
                        n += got;
                        ++used;
                        ::DxbcFixChecksum(buffer.data(), buffer.size());
                        part.value = {buffer.data(), buffer.size()};
                        std::memcpy(stream + offset, &part, sizeof(part));
                    }
                }
            }
            offset += step;
        }
    } catch (...) {
        Log("shader patch: out of memory; original used");
        return next(device, desc, iid, out);
    }
    if (!n)
        return next(device, desc, iid, out);
    if (cached) {
        Report(applied, n, false, long(S_FALSE));
        return next(device, desc, iid, out);
    }

    const D3D12_PIPELINE_STATE_STREAM_DESC patched{desc->SizeInBytes, stream};
    const HRESULT hr = next(device, &patched, iid, out);
    Report(applied, n, SUCCEEDED(hr), long(hr));
    return SUCCEEDED(hr) ? hr : next(device, desc, iid, out);
}

} // namespace cg::shaderpatch
