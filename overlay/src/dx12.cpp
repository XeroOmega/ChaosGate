#include "dx12.h"
#include "shaderpatch.h"
#include "hudlayout.h"
#include "ultrawide.h"

#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <atomic>
#include <new>
#include <cstdio>
#include <cstring>

#include "guard.h"
#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "log.h"
#include "memory.h"
#include "overlay.h"
#include "perf.h"
#include "post.h"
#include "post_dx12.h"
#include "renderer.h"
#include "safemem.h"
#include "texswap_dx12.h"
#include "textures_dx12.h"
#ifdef CG_EXT
#include "ext/dx12trace.h"
#endif

#define LOG_ONCE(msg)              \
    do {                           \
        static bool logged_ = false; \
        if (!logged_) {            \
            logged_ = true;        \
            Log(msg);              \
        }                          \
    } while (0)

namespace cg::dx12 {
namespace {

// COM vtable indices, fixed by the published interface order.
constexpr int kVtPresent = 8;         // IDXGISwapChain::Present
constexpr int kVtResizeBuffers = 13;  // IDXGISwapChain::ResizeBuffers
constexpr int kVtPresent1 = 22;       // IDXGISwapChain1::Present1
constexpr int kVtResizeBuffers1 = 39; // IDXGISwapChain3::ResizeBuffers1
constexpr int kVtExecute = 10;        // ID3D12CommandQueue::ExecuteCommandLists
constexpr int kVtQueueGetDesc = 18;   // ID3D12CommandQueue::GetDesc
constexpr int kVtCreateSc = 10;       // IDXGIFactory::CreateSwapChain
constexpr int kVtCreateScHwnd = 15;   // IDXGIFactory2::CreateSwapChainForHwnd
// Vtable copy for a queue whose vtable cannot be written: the implementation's own virtuals follow the COM entries. The
// entries before it are copied too: offset-to-top and type info, and with virtual bases their vbase and vcall offsets.
constexpr int kVtPrefixMax = 16;
constexpr int kVtPrefixMin = 2;
constexpr int kQueueVtCopy = 256;
// Late capture reads this much of the swapchain object, and of each object it points to when the first read finds none.
constexpr int kScanBytes = 0x200;
constexpr int kScanWords = kScanBytes / 8;
constexpr int kKnownVts = 4;
constexpr int kMaxScans = 4;
// Faulted reads one scan may take: each costs a signal round trip under Wine.
constexpr int kMaxScanFaults = 64;
// Presents a late-captured queue gets to run a command list before the swapchain is searched once more.
constexpr uint64_t kLateWatchFrames = 300;
constexpr int kPending = 4;

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using Resize1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*,
                                              IUnknown* const*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using CreateScFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateScHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                   const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);

using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
using CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using CompileFn = HRESULT(WINAPI*)(const void*, SIZE_T, const char*, const D3D_SHADER_MACRO*, ID3DInclude*, const char*,
                                   const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);

constexpr int kRing = 4;
// How long one frame waits for a replaced device's queue; while it is busy, later frames look again.
constexpr DWORD kDrainMs = 100;
constexpr UINT kSrvSlots = 512;
// Kept for ImGui's own textures when plugin images have used up the rest.
constexpr UINT kSrvReserve = 32;
constexpr const char* kLayerName = "VK_LAYER_CHAOSGATE_overlay";

struct VSlot {
    const char* name = "";
    void** slot = nullptr;
    void* hook = nullptr;
    void* volatile orig = nullptr;
    bool active = false;
    bool protectFailed = false;
};

HMODULE g_self = nullptr;
std::atomic<bool> g_disabled{false};
VSlot g_present, g_present1, g_resize, g_resize1, g_execute, g_createSc, g_createScHwnd;
// Set when the queue vtable cannot be written (CrossOver/D3DMetal maps it outside Wine's view): each queue the game makes
// a swapchain with is pointed at a copy of its vtable instead.
std::atomic<bool> g_queueCopies{false};
std::atomic<int> g_queueCopied{0};
// Original queue vtables: the dummy queue's and those of queues copied since.
std::atomic<void**> g_queueVts[kKnownVts] = {};
// The factory hooks go in before the dummy device. Queues the game makes swapchains with until the ExecuteCommandLists
// original is known are kept here with a reference.
SRWLOCK g_pendingLock = SRWLOCK_INIT;
IUnknown* g_pending[kPending] = {};
int g_pendingCount = 0;
bool g_factoryReady = false;
thread_local bool t_dummy = false;
SRWLOCK g_scanLock = SRWLOCK_INIT;
std::atomic<void*> g_lastScanned{nullptr};
void* g_scanned[kMaxScans] = {};
int g_scans = 0;
// The queue late capture hooked, until it runs a command list. One that never does is dropped once.
std::atomic<void*> g_lateQueue{nullptr};
std::atomic<bool> g_lateSeen{false};
std::atomic<uint64_t> g_lateAt{0};
std::atomic<int> g_lateDropped{0};
// The dummy queue, released once the hooks are in; its freed memory may still hold the queue vtable.
std::atomic<void*> g_dummyQueue{nullptr};

CreateFactory1Fn g_createFactory1 = nullptr;
CreateDeviceFn g_createDevice = nullptr;
CompileFn g_compile = nullptr;

// Guards the GPU state below. Taken by the present thread per frame and by ResizeBuffers; always before the overlay's locks.
SRWLOCK g_lock = SRWLOCK_INIT;
thread_local bool t_holds = false;
thread_local bool t_inPresent = false;

void Unlock()
{
    t_holds = false;
    ReleaseSRWLockExclusive(&g_lock);
}

// False once a fault switched the path off while this thread waited for the lock.
bool Lock()
{
    AcquireSRWLockExclusive(&g_lock);
    t_holds = true;
    if (!g_disabled.load())
        return true;
    Unlock();
    return false;
}

void Disable(const char* why)
{
    if (!g_disabled.exchange(true))
        Log("dx12: overlay disabled: %s. The game keeps running without it.", why);
}

const char* ModuleOf(const void* addr, char* buf, unsigned size)
{
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)addr, &m) || !m) {
        snprintf(buf, size, "?");
        return buf;
    }
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* base = path;
    for (DWORD i = 0; i < n; i++)
        if (path[i] == L'\\' || path[i] == L'/')
            base = path + i + 1;
    snprintf(buf, size, "%ls", n ? base : L"?");
    return buf;
}

// A fault leaves the overlay's std::mutex locks taken (no unwinding), so the overlay and every hook stop for the session.
// The flags are set before g_lock is released, so a thread waiting on it sees them.
template <class F>
bool Guard(const char* where, F f)
{
    unsigned long code = 0;
    void* addr = nullptr;
    if (RunGuarded([](void* p) { (*static_cast<F*>(p))(); }, &f, &code, &addr))
        return true;
    const bool quiet = InLog();
    const bool first = !g_disabled.exchange(true);
    overlay::Disable("exception in the DX12 path", !quiet);
    if (t_holds)
        Unlock();
    if (quiet || !first)
        return false;
    char mod[64];
    HMODULE base = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &base);
    Log("dx12: overlay disabled: exception 0x%08lX at %s+0x%llX in %s. The game keeps running without it.", code,
        ModuleOf(addr, mod, sizeof(mod)), (unsigned long long)((char*)addr - (char*)base), where);
    return false;
}

// orig is set before the hook becomes visible to other threads. Restored only by Unpatch; the module is pinned.
bool Patch(VSlot& s, const char* name, void** slot, void* hook)
{
    s.name = name;
    s.slot = slot;
    s.hook = hook;
    void* cur = *slot;
    if (cur == hook) {
        Log("dx12: hook %s already ours, skipped", name);
        return false;
    }
    DWORD old = 0;
#ifdef CG_TEST
    if (&s == &g_execute && GetEnvironmentVariableW(L"CHAOSGATE_DX12_TEST_QUEUECOPY", nullptr, 0)) {
        Log("dx12: hook %s: VirtualProtect failed (test)", name);
        s.protectFailed = true;
        return false;
    }
#endif
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        Log("dx12: hook %s: VirtualProtect failed (%lu)", name, GetLastError());
        s.protectFailed = true;
        return false;
    }
    s.orig = cur;
    void* prev = InterlockedCompareExchangePointer(slot, hook, cur);
    DWORD tmp = 0;
    VirtualProtect(slot, sizeof(void*), old, &tmp);
    if (prev != cur) {
        s.orig = nullptr;
        Log("dx12: hook %s: entry changed while patching, skipped", name);
        return false;
    }
    s.active = true;
    return true;
}

// Puts the original back only while the entry still holds this hook; a hook placed on top keeps calling through it.
void Unpatch(VSlot& s)
{
    if (!s.active)
        return;
    DWORD old = 0, tmp = 0;
    if (!VirtualProtect(s.slot, sizeof(void*), PAGE_READWRITE, &old))
        return;
    if (InterlockedCompareExchangePointer(s.slot, s.orig, s.hook) == s.hook)
        s.active = false;
    VirtualProtect(s.slot, sizeof(void*), old, &tmp);
}

const char* DetourHint(const void* fn)
{
    unsigned char b[6] = {};
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), fn, b, sizeof(b), &got) || got != sizeof(b))
        return " (code unreadable)";
    if (b[0] == 0xE9 || (b[0] == 0xFF && b[1] == 0x25))
        return " (starts with a jump: another overlay hooks it)";
    return "";
}

template <class T>
void SafeRelease(T*& p)
{
    if (p) {
        p->Release();
        p = nullptr;
    }
}

struct Gpu {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    ID3D12DescriptorHeap* srvHeap = nullptr;
    UINT rtvInc = 0, srvInc = 0;
    ID3D12CommandAllocator* alloc[kRing] = {};
    UINT64 slotFence[kRing] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fenceValue = 0;
    // Device change: the fence value the old queue must pass, and when the change was seen (0 = none).
    UINT64 drainAt = 0;
    ULONGLONG replacing = 0;
    ULONGLONG busyLogged = 0;
    HANDLE fenceEvent = nullptr;
    bool srvUsed[kSrvSlots] = {};
    UINT srvCount = 0;
    bool backend = false;
    DXGI_FORMAT backendFormat = DXGI_FORMAT_UNKNOWN;
    UINT64 draws = 0;
};
Gpu g_gpu;
int g_gpuFailures = 0;
bool g_deviceLost = false;
bool g_checkRemoved = false;

IDXGISwapChain* g_sc = nullptr; // identity only; no reference is held
IDXGISwapChain* g_ignoredSc = nullptr;
// An ignored address may come back as a game swapchain; it is looked at again after this many presents.
constexpr uint64_t kIgnoreRecheck = 300;
uint64_t g_ignoredAt = 0;
HWND g_scHwnd = nullptr;
DXGI_SWAP_CHAIN_DESC1 g_desc = {};

// Holds a reference, so the render thread never calls into a queue the game has released.
SRWLOCK g_queueLock = SRWLOCK_INIT;
std::atomic<ID3D12CommandQueue*> g_lastDirect{nullptr};
// The queue the overlay draws on (the game's present queue), compared only: g_gpu.queue holds the reference.
std::atomic<ID3D12CommandQueue*> g_gameQueue{nullptr};
// The device the game's swapchain presents with, compared only: a held reference would make D3D12CreateDevice hand the
// removed device back and keep the game from recovering.
std::atomic<ID3D12Device*> g_scDevice{nullptr};
bool g_slotStalled = false;
std::atomic<ID3D12CommandQueue*> g_otherQueues[8] = {};
std::atomic<int> g_otherCount{0};
std::atomic<int> g_directSeen{0};
int g_noQueueFrames = 0;

char g_adapter[160] = "?";
char g_featureLevel[16] = "?";
char g_swapText[96] = "?";
std::atomic<uint64_t> g_presents{0};
std::atomic<uint64_t> g_executes{0};
std::atomic<uint64_t> g_drawn{0};

const char* FormatName(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "B8G8R8A8_UNORM_SRGB";
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "R8G8B8A8_UNORM_SRGB";
    case DXGI_FORMAT_UNKNOWN: return "UNKNOWN (keep)";
    default: return "other";
    }
}

// Formats whose render target expects linear values: sRGB views and scRGB float.
bool IsLinear(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

const char* SwapEffectName(DXGI_SWAP_EFFECT e)
{
    switch (e) {
    case DXGI_SWAP_EFFECT_DISCARD: return "discard (blt)";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "sequential (blt)";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "flip sequential";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "flip discard";
    default: return "other";
    }
}

void FlagsText(UINT flags, char* out, size_t size)
{
    snprintf(out, size, "0x%X", flags);
    if (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)
        strncat(out, " tearing", size - strlen(out) - 1);
    if (flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)
        strncat(out, " waitable", size - strlen(out) - 1);
    if (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH)
        strncat(out, " mode-switch", size - strlen(out) - 1);
}

const char* LevelName(D3D_FEATURE_LEVEL l)
{
    switch ((int)l) {
    case 0xc200: return "12_2";
    case D3D_FEATURE_LEVEL_12_1: return "12_1";
    case D3D_FEATURE_LEVEL_12_0: return "12_0";
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    default: return "?";
    }
}

// The event is shared and auto-reset, so a wait that timed out can leave it set for a later one. Only the fence value
// counts as done.
bool WaitFence(UINT64 v, DWORD ms)
{
    if (v == 0 || !g_gpu.fence)
        return true;
    const ULONGLONG end = GetTickCount64() + ms;
    while (g_gpu.fence->GetCompletedValue() < v) {
        const ULONGLONG now = GetTickCount64();
        if (now >= end || FAILED(g_gpu.fence->SetEventOnCompletion(v, g_gpu.fenceEvent)))
            return false;
        WaitForSingleObject(g_gpu.fenceEvent, (DWORD)(end - now));
    }
    return true;
}

bool WaitIdle(DWORD ms) { return WaitFence(g_gpu.fenceValue, ms); }

// After one timeout the next frames only look, so a stuck queue costs one wait instead of one per frame.
bool WaitSlot(int slot)
{
    const bool done = WaitFence(g_gpu.slotFence[slot], g_slotStalled ? 0 : 1000);
    if (!done && !g_slotStalled)
        Log("dx12: overlay GPU work older than four frames is not finished; frames are skipped until it is");
    g_slotStalled = !done;
    return done;
}

void ClearLastDirect()
{
    AcquireSRWLockExclusive(&g_queueLock);
    ID3D12CommandQueue* q = g_lastDirect.exchange(nullptr);
    ReleaseSRWLockExclusive(&g_queueLock);
    if (q)
        q->Release();
}

ID3D12CommandQueue* TakeLastDirect()
{
    AcquireSRWLockExclusive(&g_queueLock);
    ID3D12CommandQueue* q = g_lastDirect.load();
    if (q)
        q->AddRef();
    ReleaseSRWLockExclusive(&g_queueLock);
    return q;
}

textures::dx12::Target TexTarget() { return {g_gpu.device, g_gpu.queue, IsLinear(g_gpu.backendFormat)}; }

// Overlay render locks held. Plugin images go first: the backend's shutdown frees ImGui's textures through SrvFree.
bool ShutdownBackendLocked()
{
    textures::dx12::ReleaseGpu();
    if (!g_gpu.backend)
        return true;
    ImGui_ImplDX12_Shutdown();
    g_gpu.backend = false;
    return overlay::ResetWindowBackend();
}

// Outside a frame, with g_lock held.
void ReleaseGpu()
{
    overlay::WithRenderLocks([] { ShutdownBackendLocked(); });
    ::cg::post::dx12::Release();
    SafeRelease(g_gpu.list);
    for (auto& a : g_gpu.alloc)
        SafeRelease(a);
    SafeRelease(g_gpu.rtvHeap);
    SafeRelease(g_gpu.srvHeap);
    SafeRelease(g_gpu.fence);
    if (g_gpu.fenceEvent) {
        CloseHandle(g_gpu.fenceEvent);
        g_gpu.fenceEvent = nullptr;
    }
    g_gameQueue = nullptr;
    SafeRelease(g_gpu.queue);
    g_scDevice.store(nullptr, std::memory_order_release);
    SafeRelease(g_gpu.device);
    g_gpu = Gpu{};
    ClearLastDirect();
    g_noQueueFrames = 0;
    g_slotStalled = false;
    g_ignoredSc = nullptr;
}

// g_lock held. A fence signalled on the game's queue passes only after every list queued there before it, the game's own
// lists included. The signal is made once per device change; false while that work is still running after ms.
bool OldQueueDone(DWORD ms)
{
    if (!g_gpu.fence || !g_gpu.queue || g_gpu.device->GetDeviceRemovedReason() != S_OK)
        return true;
    if (!g_gpu.drainAt) {
        if (FAILED(g_gpu.queue->Signal(g_gpu.fence, g_gpu.fenceValue + 1)))
            return false;
        g_gpu.drainAt = ++g_gpu.fenceValue;
    }
    return WaitFence(g_gpu.drainAt, ms);
}

// g_lock held. The old device lives on, so its queue may still run lists that read overlay buffers or layer copies and
// pages. Until it has, the overlay draws nothing and keeps every object on that device. True once they are released.
bool ReplaceDevice()
{
    if (!g_gpu.replacing) {
        Log("dx12: swapchain device changed; rebuilding overlay resources");
        // Texture swap must not take the old device back while this runs.
        g_scDevice.store(nullptr, std::memory_order_release);
        g_gpu.replacing = GetTickCount64();
        if (!OldQueueDone(kDrainMs)) {
            Log("dx12: old device's queue still busy after %u ms; the overlay draws nothing until it is done", (unsigned)kDrainMs);
            return false;
        }
    } else if (!OldQueueDone(0)) {
        const ULONGLONG waited = GetTickCount64() - g_gpu.replacing;
        if (waited / 10000 != g_gpu.busyLogged) {
            g_gpu.busyLogged = waited / 10000;
            Log("dx12: old device's queue still busy after %llu s; the overlay still draws nothing", waited / 1000);
        }
        return false;
    }
    Log("dx12: old device's queue finished its work in %llu ms; releasing the overlay's objects on it",
        GetTickCount64() - g_gpu.replacing);
    texswap::d3d::DeviceLost(kDrainMs);
    ReleaseGpu();
    return true;
}

bool CheckRemoved(const char* where)
{
    if (!g_gpu.device)
        return false;
    const HRESULT r = g_gpu.device->GetDeviceRemovedReason();
    if (r == S_OK)
        return false;
    Log("dx12: device removed (%s, reason 0x%08lX); overlay stops drawing and releases its GPU objects", where, (unsigned long)r);
    ReleaseGpu();
    texswap::d3d::DeviceLost(0);
    g_deviceLost = true;
    g_sc = nullptr;
    g_ignoredSc = nullptr;
    return true;
}

UINT SlotOf(D3D12_CPU_DESCRIPTOR_HANDLE cpu)
{
    if (!g_gpu.srvHeap || g_gpu.srvInc == 0)
        return kSrvSlots;
    const SIZE_T base = g_gpu.srvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    if (cpu.ptr < base)
        return kSrvSlots;
    const SIZE_T i = (cpu.ptr - base) / g_gpu.srvInc;
    return i < kSrvSlots ? (UINT)i : kSrvSlots;
}

void BackendSrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
{
    if (SrvAlloc(cpu, gpu, false))
        return;
    // The backend has no failure path: the last slot is shared, which shows a wrong image rather than faulting.
    LOG_ONCE("dx12: SRV heap full; an ImGui texture shares the last slot");
    *cpu = g_gpu.srvHeap->GetCPUDescriptorHandleForHeapStart();
    *gpu = g_gpu.srvHeap->GetGPUDescriptorHandleForHeapStart();
    cpu->ptr += (SIZE_T)(kSrvSlots - 1) * g_gpu.srvInc;
    gpu->ptr += (UINT64)(kSrvSlots - 1) * g_gpu.srvInc;
}

void BackendSrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) { SrvFree(cpu); }

bool CreateGpuObjects()
{
    ID3D12Device* d = g_gpu.device;
    D3D12_DESCRIPTOR_HEAP_DESC rd = {};
    rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rd.NumDescriptors = kRing;
    if (FAILED(d->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_gpu.rtvHeap))))
        return false;
    D3D12_DESCRIPTOR_HEAP_DESC sd = {};
    sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    sd.NumDescriptors = kSrvSlots;
    sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(d->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g_gpu.srvHeap))))
        return false;
    g_gpu.rtvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_gpu.srvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (auto& a : g_gpu.alloc)
        if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
            return false;
    if (FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_gpu.alloc[0], nullptr, IID_PPV_ARGS(&g_gpu.list))))
        return false;
    g_gpu.list->Close();
    if (FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_gpu.fence))))
        return false;
    g_gpu.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return g_gpu.fenceEvent != nullptr;
}

void ToUtf8(const wchar_t* w, char* out, int size)
{
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, out, size, nullptr, nullptr) <= 0)
        snprintf(out, size, "?");
}

void CollectDeviceInfo(IDXGISwapChain* sc)
{
    snprintf(g_adapter, sizeof(g_adapter), "?");
    unsigned vendor = 0;
    unsigned long long vramMb = 0;
    IDXGIFactory4* f = nullptr;
    if (SUCCEEDED(sc->GetParent(IID_PPV_ARGS(&f))) && f) {
        const LUID luid = g_gpu.device->GetAdapterLuid();
        IDXGIAdapter1* a = nullptr;
        if (SUCCEEDED(f->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a))) && a) {
            DXGI_ADAPTER_DESC1 d = {};
            if (SUCCEEDED(a->GetDesc1(&d))) {
                ToUtf8(d.Description, g_adapter, sizeof(g_adapter));
                vendor = d.VendorId;
                vramMb = (unsigned long long)(d.DedicatedVideoMemory >> 20);
            }
            a->Release();
        }
        f->Release();
    }
    const D3D_FEATURE_LEVEL levels[] = {(D3D_FEATURE_LEVEL)0xc200, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                                        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D12_FEATURE_DATA_FEATURE_LEVELS fl = {};
    fl.NumFeatureLevels = (UINT)(sizeof(levels) / sizeof(levels[0]));
    fl.pFeatureLevelsRequested = levels;
    if (SUCCEEDED(g_gpu.device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
        snprintf(g_featureLevel, sizeof(g_featureLevel), "%s", LevelName(fl.MaxSupportedFeatureLevel));
    snprintf(stats.gpuName, sizeof(stats.gpuName), "%s", g_adapter);
    Log("dx12: device: adapter \"%s\" (vendor 0x%04X, %llu MB dedicated), max feature level %s", g_adapter, vendor, vramMb,
        g_featureLevel);
}

bool ReadSwapchain(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC1* d, HWND* hwnd)
{
    IDXGISwapChain1* s1 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&s1))) || !s1)
        return false;
    const bool ok = SUCCEEDED(s1->GetDesc1(d)) && SUCCEEDED(s1->GetHwnd(hwnd)) && *hwnd;
    s1->Release();
    return ok;
}

// Overlay render locks held.
bool EnsureBackend(DXGI_FORMAT fmt)
{
    if (g_gpu.backend && g_gpu.backendFormat == fmt)
        return true;
    if (g_gpu.backend) {
        if (!WaitIdle(2000)) {
            LOG_ONCE("dx12: overlay GPU work not finished before a format change; frames are skipped until it is");
            return false;
        }
        if (!ShutdownBackendLocked())
            return false;
        Log("dx12: back buffer format changed to %s; ImGui DX12 backend re-created", FormatName(fmt));
    }
    ImGui_ImplDX12_InitInfo ii;
    ii.Device = g_gpu.device;
    ii.CommandQueue = g_gpu.queue;
    ii.NumFramesInFlight = kRing;
    ii.RTVFormat = fmt;
    ii.DSVFormat = DXGI_FORMAT_UNKNOWN;
    ii.SrvDescriptorHeap = g_gpu.srvHeap;
    ii.SrvDescriptorAllocFn = &BackendSrvAlloc;
    ii.SrvDescriptorFreeFn = &BackendSrvFree;
    if (!ImGui_ImplDX12_Init(&ii)) {
        overlay::Disable("ImGui_ImplDX12_Init failed");
        return false;
    }
    if (!ImGui_ImplDX12_CreateDeviceObjects()) {
        ImGui_ImplDX12_Shutdown();
        overlay::ResetWindowBackend();
        overlay::Disable("ImGui DX12 pipeline creation failed (is d3dcompiler_47.dll missing?)");
        return false;
    }
    g_gpu.backend = true;
    g_gpu.backendFormat = fmt;
    g_gpu.draws = 0;
    Log("dx12: ImGui DX12 backend ready (%s, %d frames in flight)", FormatName(fmt), kRing);
    return true;
}

struct PostSplit {
    const ::cg::post::dx12::Target* pt;
    ID3D12Resource* bb;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    int slot;
};

// Record leaves the back buffer as a bound render target; the backend's reset callback restores its own state.
void RunPostSplit(void* p)
{
    const PostSplit& c = *static_cast<const PostSplit*>(p);
    ::cg::post::dx12::Record(*c.pt, g_gpu.list, c.bb, c.rtv, c.slot);
}

// Render lock held, ImGui lock not held; the draw data stays valid until the next frame.
bool SubmitFrame(IDXGISwapChain* sc, ImDrawData* dd)
{
    const int slot = (int)(g_gpu.draws % kRing);
    const int64_t waitStart = perf::Now();
    const bool waited = WaitSlot(slot);
    perf::submitWait.Add(perf::Since(waitStart));
    if (!waited) {
        g_checkRemoved = true;
        return false;
    }
    ::cg::post::dx12::SlotDone(slot);
    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) {
        LOG_ONCE("dx12: swapchain has no IDXGISwapChain3; overlay frame skipped");
        return false;
    }
    const UINT index = sc3->GetCurrentBackBufferIndex();
    sc3->Release();
    // Fetched per frame and released after submit, so the game's ResizeBuffers never fails on overlay references.
    ID3D12Resource* bb = nullptr;
    if (FAILED(sc->GetBuffer(index, IID_PPV_ARGS(&bb))) || !bb) {
        LOG_ONCE("dx12: GetBuffer failed; overlay frame skipped");
        return false;
    }
    const DXGI_FORMAT fmt = g_gpu.backendFormat;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_gpu.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += (SIZE_T)slot * g_gpu.rtvInc;
    D3D12_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = fmt;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_gpu.device->CreateRenderTargetView(bb, &rd, rtv);

    ID3D12CommandAllocator* a = g_gpu.alloc[slot];
    if (FAILED(a->Reset()) || FAILED(g_gpu.list->Reset(a, nullptr))) {
        bb->Release();
        LOG_ONCE("dx12: command list reset failed; overlay frame skipped");
        g_checkRemoved = true;
        return false;
    }
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = bb;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_gpu.list->ResourceBarrier(1, &barrier);
    g_gpu.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_RESOURCE_DESC bd = bb->GetDesc();
    const ::cg::post::dx12::Target pt{g_gpu.device, g_gpu.queue, fmt, (UINT)bd.Width, bd.Height, kRing, &WaitIdle, g_gpu.srvHeap};
    ::cg::post::dx12::BindHeaps(pt, g_gpu.list);
    const bool postOver = ::cg::post::Current().p.overlay != 0;
    if (!postOver)
        ::cg::post::dx12::Record(pt, g_gpu.list, bb, rtv, slot);
    PostSplit split{&pt, bb, rtv, slot};
    if (postOver)
        overlay::BeginPostSplit(&RunPostSplit, &split);
    ImGui_ImplDX12_RenderDrawData(dd, g_gpu.list);
    const bool splitDone = postOver && overlay::EndPostSplit();
    if (postOver && !splitDone)
        ::cg::post::dx12::Record(pt, g_gpu.list, bb, rtv, slot);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g_gpu.list->ResourceBarrier(1, &barrier);
    // The backend advanced its own frame index inside RenderDrawData; the ring follows it either way.
    g_gpu.draws++;
    if (FAILED(g_gpu.list->Close())) {
        bb->Release();
        LOG_ONCE("dx12: command list close failed; overlay frame skipped");
        g_checkRemoved = true;
        return false;
    }
    ID3D12CommandList* lists[] = {g_gpu.list};
    g_gpu.queue->ExecuteCommandLists(1, lists);
    g_gpu.queue->Signal(g_gpu.fence, ++g_gpu.fenceValue);
    g_gpu.slotFence[slot] = g_gpu.fenceValue;
    bb->Release();
    if (g_drawn.fetch_add(1) == 0)
        Log("dx12: first overlay frame drawn (%ux%u, back buffer %u)", g_desc.Width, g_desc.Height, index);
    return true;
}

struct Renderer final : overlay::Dx12Renderer {
    IDXGISwapChain* sc = nullptr;
    bool Bind() override { return EnsureBackend(g_desc.Format); }
    void BeforeBuild() override
    {
#ifdef CG_TEST
        // Harness control: a fault with every lock held, after 300 presents.
        static const bool fault = GetEnvironmentVariableW(L"CHAOSGATE_TEST_DX12_FAULT", nullptr, 0) > 0;
        if (fault && g_presents.load() >= 300)
            *static_cast<volatile int*>(nullptr) = 0;
#endif
        textures::dx12::Process(TexTarget());
    }
    void NewFrame() override { ImGui_ImplDX12_NewFrame(); }
    void AfterRender() override { textures::dx12::ProcessImGui(TexTarget(), kRing); }
    bool Submit(ImDrawData* dd) override { return SubmitFrame(sc, dd); }
};

// g_lock held.
void Render(IDXGISwapChain* sc)
{
    if (sc == g_ignoredSc && g_presents.load() - g_ignoredAt < kIgnoreRecheck)
        return;
    g_ignoredSc = nullptr;
    ID3D12Device* dev = nullptr;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev))) || !dev) {
        LOG_ONCE("dx12: a swapchain without a D3D12 device presents (D3D11?); ignored");
        g_ignoredSc = sc;
        g_ignoredAt = g_presents.load();
        return;
    }
    if (g_gpu.device && g_gpu.device != dev && !ReplaceDevice()) {
        dev->Release();
        return;
    }
    if (!g_gpu.device) {
        if (dev->GetDeviceRemovedReason() != S_OK) {
            dev->Release();
            return;
        }
        g_gpu.device = dev;
        g_scDevice.store(dev, std::memory_order_release);
        if (g_deviceLost) {
            Log("dx12: healthy device after removal; overlay re-initialising");
            g_deviceLost = false;
        }
        CollectDeviceInfo(sc);
#ifdef CG_EXT
        if (ext::dx12trace::On())
            ext::dx12trace::OnDevice(dev);
#endif
        if (!CreateGpuObjects()) {
            ReleaseGpu();
            if (++g_gpuFailures >= 3)
                Disable("could not create overlay GPU objects");
            else
                Log("dx12: could not create overlay GPU objects; will retry");
            return;
        }
    } else {
        dev->Release();
    }

    // Read every frame: a swapchain the game re-created can come back at the same address.
    DXGI_SWAP_CHAIN_DESC1 d = {};
    HWND h = nullptr;
    if (!ReadSwapchain(sc, &d, &h)) {
        LOG_ONCE("dx12: swapchain description unreadable; overlay frame skipped");
        return;
    }
    const bool bind = sc != g_sc || h != g_scHwnd;
    if (bind) {
        if (g_sc && h != g_scHwnd && IsWindow(g_scHwnd)) {
            LOG_ONCE("dx12: a second swapchain on another window presents; only the first window gets the overlay");
            g_ignoredSc = sc;
            g_ignoredAt = g_presents.load();
            return;
        }
        Log(g_sc ? "dx12: new swapchain on the game window" : "dx12: swapchain bound");
        g_sc = sc;
        g_scHwnd = h;
        stats.swapchainsCreated++;
        char cls[64] = "";
        GetClassNameA(h, cls, sizeof(cls));
        Log("dx12: window class \"%s\", window thread %lu, render thread %lu", cls, GetWindowThreadProcessId(h, nullptr),
            GetCurrentThreadId());
    }
    if (bind || d.Width != g_desc.Width || d.Height != g_desc.Height || d.Format != g_desc.Format || d.BufferCount != g_desc.BufferCount
        || d.Flags != g_desc.Flags || d.SwapEffect != g_desc.SwapEffect) {
        g_desc = d;
        char flags[64];
        FlagsText(d.Flags, flags, sizeof(flags));
        snprintf(g_swapText, sizeof(g_swapText), "%s, flags %s", SwapEffectName(d.SwapEffect), flags);
        stats.swapWidth = d.Width;
        stats.swapHeight = d.Height;
        ultrawide::NoteSwapchain(ultrawide::Dx, d.Width, d.Height);
        stats.swapFormat = (int)d.Format;
        stats.swapImages = d.BufferCount;
        stats.presentMode = SwapEffectName(d.SwapEffect);
        Log("dx12: swapchain: %ux%u %s, %u buffers, %s, scaling %d, alpha %d, flags %s", d.Width, d.Height, FormatName(d.Format),
            d.BufferCount, SwapEffectName(d.SwapEffect), (int)d.Scaling, (int)d.AlphaMode, flags);
    }

    if (!g_gpu.queue) {
        ID3D12CommandQueue* q = TakeLastDirect();
        if (!q) {
            if (++g_noQueueFrames == 600) {
                if (!g_queueCopies.load())
                    Log("dx12: no direct command queue captured after 600 frames; the queue hook is not reached (wrapped by a layer?)");
                else if (!g_queueCopied.load())
                    Log("dx12: no direct command queue captured after 600 frames; no swapchain queue was hooked through a vtable copy");
                else
                    Log("dx12: no direct command queue captured after 600 frames, with %d queue(s) hooked through a vtable copy",
                        g_queueCopied.load());
            }
            return;
        }
        ID3D12Device* qd = nullptr;
        const bool same = SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&qd))) && qd == g_gpu.device;
        if (qd)
            qd->Release();
        if (!same) {
            q->Release();
            ClearLastDirect();
            return;
        }
        g_gpu.queue = q;
        g_gameQueue = q;
        Log("dx12: game direct queue captured (%d direct queue(s) seen)", g_directSeen.load());
    }

    overlay::Dx12Frame frame{g_scHwnd, g_desc.Width, g_desc.Height, g_desc.BufferCount, FormatName(g_desc.Format), g_swapText,
                             g_featureLevel, IsLinear(g_desc.Format)};
    Renderer r;
    r.sc = sc;
    g_checkRemoved = false;
    overlay::RenderFrameDx12(frame, r);
    if (g_checkRemoved)
        CheckRemoved("overlay frame");
}

void LateCapture(IDXGISwapChain* sc, const char* at);
void ResizeQueues(UINT count, IUnknown* const* queues);

void OnPresent(IDXGISwapChain* sc, const char* via)
{
    if (ultrawide::Enabled())
        ultrawide::PublishChat(ultrawide::Dx);
    LateCapture(sc, via);
    stats.presents++;
    perf::MinuteTick();
    memory::NewFrame();
    if (g_presents.fetch_add(1) == 0)
        Log("dx12: first Present seen (via %s); render thread %lu", via, GetCurrentThreadId());
    if (overlay::Disabled() || !Lock())
        return;
    Render(sc);
    Unlock();
}

void AfterPresent(IDXGISwapChain* sc, HRESULT hr)
{
    static volatile LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 5)
        Log("dx12: Present returned 0x%08lX", (unsigned long)hr);
    if (hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET && hr != DXGI_ERROR_DEVICE_HUNG)
        return;
    if (!Lock())
        return;
    if (sc == g_sc)
        CheckRemoved("Present failed");
    Unlock();
}

HRESULT STDMETHODCALLTYPE HkPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    const PresentFn orig = (PresentFn)g_present.orig;
    if (!(flags & DXGI_PRESENT_TEST) && !t_inPresent && !g_disabled.load()) {
        t_inPresent = true;
        Guard("Present", [sc] { OnPresent(sc, "Present"); });
        t_inPresent = false;
    }
    const HRESULT hr = orig(sc, sync, flags);
    if (FAILED(hr) && !g_disabled.load())
        Guard("Present result", [sc, hr] { AfterPresent(sc, hr); });
    return hr;
}

HRESULT STDMETHODCALLTYPE HkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
{
    const Present1Fn orig = (Present1Fn)g_present1.orig;
    if (!(flags & DXGI_PRESENT_TEST) && !t_inPresent && !g_disabled.load()) {
        t_inPresent = true;
        Guard("Present1", [sc] { OnPresent(sc, "Present1"); });
        t_inPresent = false;
    }
    const HRESULT hr = orig(sc, sync, flags, params);
    if (FAILED(hr) && !g_disabled.load())
        Guard("Present1 result", [sc, hr] { AfterPresent(sc, hr); });
    return hr;
}

// A resize from inside an overlay frame (a window message the game handles synchronously) must not take g_lock again.
void BeforeResize(IDXGISwapChain* sc)
{
    if (t_holds || !Lock())
        return;
    if (sc == g_sc && g_gpu.device && !WaitIdle(2000))
        Log("dx12: overlay GPU work not finished before ResizeBuffers (2 s timeout)");
    Unlock();
}

void AfterResize(IDXGISwapChain* sc, const char* name, HRESULT hr, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    static volatile LONG n = 0;
    const LONG i = InterlockedIncrement(&n);
    if (i <= 30 || i % 100 == 0) {
        BOOL fs = FALSE;
        sc->GetFullscreenState(&fs, nullptr);
        Log("dx12: %s(%u buffers, %ux%u, %s, flags 0x%X) -> 0x%08lX, exclusive fullscreen %s (#%ld)", name, count, w, h,
            FormatName(fmt), flags, (unsigned long)hr, fs ? "yes" : "no", (long)i);
    }
}

HRESULT STDMETHODCALLTYPE HkResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags)
{
    const ResizeFn orig = (ResizeFn)g_resize.orig;
    if (!g_disabled.load())
        Guard("ResizeBuffers", [sc] { BeforeResize(sc); });
    const HRESULT hr = orig(sc, count, w, h, fmt, flags);
    if (!g_disabled.load())
        Guard("ResizeBuffers result", [=] {
            AfterResize(sc, "ResizeBuffers", hr, count, w, h, fmt, flags);
            if (SUCCEEDED(hr))
                LateCapture(sc, "ResizeBuffers");
        });
    return hr;
}

HRESULT STDMETHODCALLTYPE HkResizeBuffers1(IDXGISwapChain3* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags,
                                           const UINT* masks, IUnknown* const* queues)
{
    const Resize1Fn orig = (Resize1Fn)g_resize1.orig;
    if (!g_disabled.load())
        Guard("ResizeBuffers1", [sc] { BeforeResize(sc); });
    const HRESULT hr = orig(sc, count, w, h, fmt, flags, masks, queues);
    if (!g_disabled.load())
        Guard("ResizeBuffers1 result", [=] {
            AfterResize(sc, "ResizeBuffers1", hr, count, w, h, fmt, flags);
            if (SUCCEEDED(hr)) {
                ResizeQueues(count, queues);
                LateCapture(sc, "ResizeBuffers1");
            }
        });
    return hr;
}

bool QueueDeviceRemoved(ID3D12CommandQueue* q)
{
    ID3D12Device* d = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&d))) || !d)
        return false;
    const bool removed = d->GetDeviceRemovedReason() != S_OK;
    d->Release();
    return removed;
}

void NoteQueue(ID3D12CommandQueue* q)
{
    const int known = g_otherCount.load();
    for (int i = 0; i < known && i < 8; i++)
        if (g_otherQueues[i].load() == q)
            return;
    const D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
    if (d.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (q == g_lateQueue.load(std::memory_order_relaxed))
            g_lateSeen.store(true, std::memory_order_relaxed);
        // Held, a queue of a removed device would keep that device from being made again.
        if (QueueDeviceRemoved(q))
            return;
        q->AddRef();
        AcquireSRWLockExclusive(&g_queueLock);
        ID3D12CommandQueue* old = g_lastDirect.exchange(q);
        ReleaseSRWLockExclusive(&g_queueLock);
        if (old)
            old->Release();
        const int seen = g_directSeen.fetch_add(1) + 1;
        if (seen <= 8)
            Log("dx12: direct queue seen (#%d, priority %d)", seen, d.Priority);
        return;
    }
    const int slot = g_otherCount.fetch_add(1);
    if (slot < 8) {
        g_otherQueues[slot].store(q);
        Log("dx12: non-direct queue seen (type %d)", (int)d.Type);
    }
}

void STDMETHODCALLTYPE HkExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    const ExecuteFn orig = (ExecuteFn)g_execute.orig;
    g_executes.fetch_add(1, std::memory_order_relaxed);
    // Overlay submits run inside a held frame; a guard here could release that frame's lock.
    if (!t_holds && !g_disabled.load(std::memory_order_relaxed) && q != g_lastDirect.load(std::memory_order_relaxed))
        Guard("ExecuteCommandLists", [q] { NoteQueue(q); });
    if (!t_holds)
        texswap::d3d::BeforeExecute(q, orig, n, lists);
#ifdef CG_EXT
    if (ext::dx12trace::On())
        ext::dx12trace::OnExecute(q, n, lists, t_holds);
#endif
    orig(q, n, lists);
    // A client that stops presenting once its device is lost (wgpu) is seen here, so the device is released for its next one.
    if (!t_holds && !g_disabled.load(std::memory_order_relaxed) && q == g_gameQueue.load(std::memory_order_relaxed) &&
        QueueDeviceRemoved(q))
        Guard("ExecuteCommandLists", [] {
            if (Lock()) {
                CheckRemoved("ExecuteCommandLists");
                Unlock();
            }
        });
}

bool KnownQueueVt(uint64_t v)
{
    for (auto& k : g_queueVts)
        if (v && (uint64_t)k.load(std::memory_order_acquire) == v)
            return true;
    return false;
}

void AddQueueVt(void** vt)
{
    for (auto& k : g_queueVts) {
        void** cur = k.load(std::memory_order_acquire);
        if (cur == vt)
            return;
        if (!cur && k.compare_exchange_strong(cur, vt))
            return;
        if (cur == vt)
            return;
    }
}

// Committed pages marked guard or no-access are never touched: reading a stack guard page would use it up. Wine does not
// report memory mapped outside its view as committed, so there the rest is read under SEH, within a fault budget, and a
// page that faulted is not read again. On Windows memory that is not committed always faults and is skipped.
struct ReadCache {
    struct Region {
        uint64_t start = 0, end = 0;
        bool ok = false;
        bool committed = false;
    } r[32];
    int next = 0;
    int reads = 0;
    int faults = 0;
};

bool ReadWord(ReadCache& c, uint64_t a, uint64_t* out)
{
    if (a < 0x10000 || a > 0x7FFFFFFEFFFFull || (a & 7))
        return false;
    const ReadCache::Region* hit = nullptr;
    for (const auto& r : c.r)
        if (a >= r.start && a < r.end && (!hit || !r.ok))
            hit = &r;
    bool ok = false, committed = false;
    if (hit) {
        ok = hit->ok;
        committed = hit->committed;
    } else {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((LPCVOID)a, &mbi, sizeof(mbi)))
            return false;
        committed = mbi.State == MEM_COMMIT;
        ok = committed ? !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) : RunningUnderWine();
        c.r[c.next++ % 32] = {(uint64_t)mbi.BaseAddress, (uint64_t)mbi.BaseAddress + mbi.RegionSize, ok, committed};
    }
    if (!ok || (!committed && c.faults >= kMaxScanFaults))
        return false;
    c.reads++;
    if (safemem::Copy(out, (const void*)a, sizeof(*out)))
        return true;
    const uint64_t page = a & ~0xFFFull;
    c.r[c.next++ % 32] = {page, page + 0x1000, false, committed};
    if (++c.faults == kMaxScanFaults) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            Log("dx12: queue search: %d reads faulted; memory not reported as committed is skipped for the rest of it",
                kMaxScanFaults);
        }
    }
    return false;
}

int ReadBlock(ReadCache& c, uint64_t base, uint64_t* w)
{
    int n = 0;
    while (n < kScanWords && ReadWord(c, base + (uint64_t)n * 8, &w[n]))
        n++;
    return n;
}

// The queue object stays writable where its vtable is not. Plain loads only: QueryInterface can deadlock on D3DMetal.
// The copy is never freed: the game calls through it for the queue's lifetime. True when the queue is hooked.
bool CopyQueueVtable(IUnknown* obj)
{
    if (!obj || g_disabled.load(std::memory_order_relaxed) || !g_queueCopies.load(std::memory_order_acquire))
        return false;
    void*** at = reinterpret_cast<void***>(obj);
    void** vt = *at;
    const uint64_t base = (uint64_t)vt;
    uint64_t words[kVtPrefixMax + kQueueVtCopy];
    uint64_t* const w = words + kVtPrefixMax; // w[i] holds vt[i]
    ReadCache c;
    for (int i = -kVtPrefixMin; i <= kVtExecute; i++)
        if (!ReadWord(c, base + (int64_t)i * 8, &w[i])) {
            Log("dx12: swapchain made with %p, whose vtable %p cannot be read; left alone", (void*)obj, (void*)vt);
            return false;
        }
    if (w[kVtExecute] == (uint64_t)&HkExecute)
        return true;
    if (w[kVtExecute] != (uint64_t)g_execute.orig) {
        Log("dx12: swapchain made with %p, whose ExecuteCommandLists entry %p is not the D3D12 queue's %p; left alone",
            (void*)obj, (void*)w[kVtExecute], g_execute.orig);
        return false;
    }
    int prefix = kVtPrefixMax;
    for (int i = -kVtPrefixMax; i < -kVtPrefixMin; i++)
        if (!ReadWord(c, base + (int64_t)i * 8, &w[i])) {
            prefix = kVtPrefixMin;
            break;
        }
    int n = kVtExecute + 1;
    while (n < kQueueVtCopy && ReadWord(c, base + (uint64_t)n * 8, &w[n]))
        n++;
    void** block = new (std::nothrow) void*[prefix + n];
    if (!block)
        return false;
    memcpy(block, w - prefix, sizeof(void*) * (prefix + n));
    void** copy = block + prefix;
    copy[kVtExecute] = (void*)&HkExecute;
    if (InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(at), copy, vt) != vt) {
        delete[] block;
        return false;
    }
    AddQueueVt(vt);
    g_queueCopied.fetch_add(1, std::memory_order_relaxed);
    Log("dx12: queue %p hooked through a copy of its vtable (%d entries, %d before it)", (void*)obj, n, prefix);
    return true;
}

// A swapchain's queue, seen by the factory hooks. Until the hooks are complete it is kept for later.
void OnFactoryQueue(IUnknown* dev)
{
    if (!dev || t_dummy || g_disabled.load(std::memory_order_relaxed))
        return;
    AcquireSRWLockExclusive(&g_pendingLock);
    const bool ready = g_factoryReady;
    bool kept = false;
    if (!ready && g_pendingCount < kPending) {
        dev->AddRef();
        g_pending[g_pendingCount++] = dev;
        kept = true;
    }
    ReleaseSRWLockExclusive(&g_pendingLock);
    if (ready)
        CopyQueueVtable(dev);
    else
        Log(kept ? "dx12: a swapchain was made while the hooks went in; its queue is kept until they are in"
                 : "dx12: a swapchain was made while the hooks went in; too many, its queue is left to late capture");
}

void TakePending(bool copy)
{
    IUnknown* list[kPending] = {};
    AcquireSRWLockExclusive(&g_pendingLock);
    g_factoryReady = true;
    const int n = g_pendingCount;
    for (int i = 0; i < n; i++)
        list[i] = g_pending[i];
    g_pendingCount = 0;
    ReleaseSRWLockExclusive(&g_pendingLock);
    for (int i = 0; i < n; i++) {
        if (copy)
            CopyQueueVtable(list[i]);
        list[i]->Release();
    }
}

// GetDesc through the queue's own vtable, as NoteQueue calls it. Only for a queue the swapchain holds: RunGuarded catches
// faults in this module only. -1 when the entry is unreadable.
int QueueType(ReadCache& c, uint64_t obj, uint64_t vptr)
{
    uint64_t fn = 0;
    if (!ReadWord(c, vptr + kVtQueueGetDesc * 8, &fn) || !fn)
        return -1;
    struct Ctx {
        ID3D12CommandQueue* q;
        int type;
    } ctx{reinterpret_cast<ID3D12CommandQueue*>(obj), -1};
    if (!RunGuarded([](void* p) {
            auto* x = static_cast<Ctx*>(p);
            x->type = (int)x->q->GetDesc().Type;
        }, &ctx, nullptr, nullptr))
        return -1;
    return ctx.type;
}

struct ScanHit {
    void* obj;
    int off;
    int inner; // -1 when the pointer is in the swapchain object itself
};

struct Scan {
    ReadCache cache;
    ScanHit hits[4];
    int distinct = 0;
    // Known queues of another type; a swapchain presents only on a direct queue.
    void* other[4] = {};
    int others = 0;
    int descCalls = 0;

    // A word that points at an object whose first entry is a known queue vtable. Only a hit in the swapchain object itself
    // is called: one a pointer deeper may be freed memory.
    void Look(uint64_t word, int off, int inner)
    {
        uint64_t vptr = 0;
        if ((void*)word == g_dummyQueue.load(std::memory_order_relaxed) || !ReadWord(cache, word, &vptr) ||
            !KnownQueueVt(vptr))
            return;
        for (int i = 0; i < distinct && i < 4; i++)
            if (hits[i].obj == (void*)word)
                return;
        for (int i = 0; i < others && i < 4; i++)
            if (other[i] == (void*)word)
                return;
        if (inner < 0) {
            descCalls++;
            if (QueueType(cache, word, vptr) != D3D12_COMMAND_LIST_TYPE_DIRECT) {
                if (others < 4)
                    other[others] = (void*)word;
                others++;
                return;
            }
        }
        if (distinct < 4)
            hits[distinct] = {(void*)word, off, inner};
        distinct++;
    }
};

void ScanSwapchain(IDXGISwapChain* sc, Scan& s)
{
    uint64_t outer[kScanWords];
    const int n = ReadBlock(s.cache, (uint64_t)sc, outer);
    for (int i = 0; i < n; i++)
        s.Look(outer[i], i * 8, -1);
    if (s.distinct || s.others)
        return;
    // Not in the object itself: an implementation may keep it in a state object it points to. Taken only when it is the
    // one candidate; one that never runs is dropped by LateWatch.
    uint64_t inner[kScanWords];
    for (int i = 0; i < n; i++) {
        if (outer[i] == (uint64_t)sc)
            continue;
        const int m = ReadBlock(s.cache, outer[i], inner);
        for (int j = 0; j < m; j++)
            s.Look(inner[j], i * 8, j * 8);
    }
}

#ifdef CG_TEST
// Harness controls: a second queue of the given type on the found queue's device, offered next to it or alone.
ID3D12CommandQueue* TestQueue(ID3D12CommandQueue* found, D3D12_COMMAND_LIST_TYPE type)
{
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* q = nullptr;
    if (SUCCEEDED(found->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
        D3D12_COMMAND_QUEUE_DESC d = {};
        d.Type = type;
        dev->CreateCommandQueue(&d, IID_PPV_ARGS(&q));
        dev->Release();
    }
    if (q)
        Log("dx12: test: type %d queue %p planted, vtable %s", (int)type, (void*)q,
            *reinterpret_cast<void**>(q) == *reinterpret_cast<void**>(found) ? "the found queue's" : "another");
    return q;
}

ID3D12CommandQueue* TestPlant(Scan& s)
{
    if (!s.distinct)
        return nullptr;
    auto* found = static_cast<ID3D12CommandQueue*>(s.hits[0].obj);
    if (GetEnvironmentVariableW(L"CHAOSGATE_DX12_TEST_LATE_DEEPER", nullptr, 0)) {
        Scan outer, deeper, dummy;
        outer.Look((uint64_t)found, 0, -1);
        deeper.Look((uint64_t)found, 0, 0);
        void* const dq = g_dummyQueue.load(std::memory_order_relaxed);
        dummy.Look((uint64_t)dq, 0, 0);
        Log("dx12: test: found queue outside %d/%d GetDesc, deeper %d/%d GetDesc; dummy queue %p deeper %d/%d GetDesc",
            outer.distinct, outer.descCalls, deeper.distinct, deeper.descCalls, dq, dummy.distinct, dummy.descCalls);
        return nullptr;
    }
    ID3D12CommandQueue* q = nullptr;
    if (GetEnvironmentVariableW(L"CHAOSGATE_DX12_TEST_LATE_DOUBLE", nullptr, 0)) {
        q = TestQueue(found, D3D12_COMMAND_LIST_TYPE_DIRECT);
    } else {
        wchar_t mode[8] = L"";
        const DWORD len = GetEnvironmentVariableW(L"CHAOSGATE_DX12_TEST_LATE_COMPUTE", mode, 8);
        if (len == 0 || len >= 8)
            return nullptr;
        q = TestQueue(found, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        if (q && !wcscmp(mode, L"only")) {
            s.distinct = 0;
            s.others = 0;
        }
    }
    if (q)
        s.Look((uint64_t)q, kScanBytes - 8, -1);
    return q;
}
#endif

void LateHook(const Scan& s, const char* at)
{
    if (s.distinct == 1) {
        const ScanHit& h = s.hits[0];
        if (h.inner < 0)
            Log("dx12: late capture at %s: queue %p found at swapchain+0x%X", at, h.obj, h.off);
        else
            Log("dx12: late capture at %s: queue %p found at swapchain+0x%X -> +0x%X", at, h.obj, h.off, h.inner);
        // Watched from before the copy, so its first ExecuteCommandLists is seen.
        g_lateSeen.store(false, std::memory_order_relaxed);
        g_lateAt.store(g_presents.load(std::memory_order_relaxed), std::memory_order_relaxed);
        g_lateQueue.store(h.obj, std::memory_order_release);
        if (!CopyQueueVtable(static_cast<IUnknown*>(h.obj)))
            g_lateQueue.store(nullptr, std::memory_order_relaxed);
        return;
    }
    if (!s.distinct) {
        Log("dx12: late capture at %s: no direct queue in the swapchain's first 0x%X bytes or one pointer deeper; nothing hooked",
            at, kScanBytes);
        return;
    }
    char where[96] = "";
    for (int i = 0; i < s.distinct && i < 4; i++) {
        char part[24];
        if (s.hits[i].inner < 0)
            snprintf(part, sizeof(part), "%s+0x%X", i ? ", " : "", s.hits[i].off);
        else
            snprintf(part, sizeof(part), "%s+0x%X -> +0x%X", i ? ", " : "", s.hits[i].off, s.hits[i].inner);
        strncat(where, part, sizeof(where) - strlen(where) - 1);
    }
    Log("dx12: late capture at %s: %d different %s in the swapchain (%s); nothing hooked", at, s.distinct,
        s.hits[0].inner < 0 ? "direct queues" : "queues", where);
}

// A late-captured queue that never runs a command list is not the one the game renders with.
void LateWatch()
{
    void* q = g_lateQueue.load(std::memory_order_acquire);
    if (!q)
        return;
    bool seen = g_lateSeen.load(std::memory_order_relaxed) || g_gameQueue.load(std::memory_order_relaxed) == q;
#ifdef CG_TEST
    static const bool unseen = GetEnvironmentVariableW(L"CHAOSGATE_DX12_TEST_LATE_UNSEEN", nullptr, 0) > 0;
    seen = seen && !unseen;
#endif
    if (seen) {
        g_lateQueue.compare_exchange_strong(q, nullptr);
        return;
    }
    if (g_presents.load(std::memory_order_relaxed) - g_lateAt.load(std::memory_order_relaxed) < kLateWatchFrames ||
        !g_lateQueue.compare_exchange_strong(q, nullptr))
        return;
    if (g_lateDropped.load() > 0) {
        Log("dx12: late capture: queue %p ran no command list in %llu presents; no further search", q,
            (unsigned long long)kLateWatchFrames);
        return;
    }
    Log("dx12: late capture: queue %p ran no command list in %llu presents; the swapchain is searched once more", q,
        (unsigned long long)kLateWatchFrames);
    AcquireSRWLockExclusive(&g_scanLock);
    g_scans = 0;
    g_lastScanned.store(nullptr, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_scanLock);
    g_lateDropped.fetch_add(1);
}

// The game's swapchain existed before the factory hooks: its queue is looked for in the swapchain object, by vtable.
void LateCapture(IDXGISwapChain* sc, const char* at)
{
    if (!g_queueCopies.load(std::memory_order_acquire) || !g_execute.orig)
        return;
    if (g_queueCopied.load(std::memory_order_relaxed) > g_lateDropped.load(std::memory_order_relaxed)) {
        LateWatch();
        return;
    }
    if (g_lastScanned.load(std::memory_order_relaxed) == sc)
        return;
    AcquireSRWLockExclusive(&g_scanLock);
    bool seen = g_scans >= kMaxScans;
    for (int i = 0; i < g_scans && !seen; i++)
        seen = g_scanned[i] == sc;
    if (!seen)
        g_scanned[g_scans++] = sc;
    g_lastScanned.store(sc, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_scanLock);
    if (seen || g_queueCopied.load(std::memory_order_relaxed) > g_lateDropped.load(std::memory_order_relaxed))
        return;
    Scan s;
    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceCounter(&t0);
    ScanSwapchain(sc, s);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&freq);
    Log("dx12: late capture scan: %.3f ms, %d words read, %d faulted, %d queue(s) of another type skipped",
        (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart, s.cache.reads, s.cache.faults, s.others);
#ifdef CG_TEST
    ID3D12CommandQueue* planted = TestPlant(s);
    LateHook(s, at);
    if (planted)
        planted->Release();
#else
    LateHook(s, at);
#endif
}

void ResizeQueues(UINT count, IUnknown* const* queues)
{
    if (!queues || !g_queueCopies.load(std::memory_order_acquire) || !g_execute.orig)
        return;
    ReadCache c;
    const UINT n = count ? (count < DXGI_MAX_SWAP_CHAIN_BUFFERS ? count : DXGI_MAX_SWAP_CHAIN_BUFFERS) : 1;
    for (UINT i = 0; i < n; i++) {
        uint64_t q = 0, vptr = 0;
        if (ReadWord(c, (uint64_t)&queues[i], &q) && ReadWord(c, q, &vptr) && KnownQueueVt(vptr))
            CopyQueueVtable(reinterpret_cast<IUnknown*>(q));
    }
}

// The copy is made after the original call: the implementation may check the queue's vtable while it builds the swapchain.
HRESULT STDMETHODCALLTYPE HkCreateSc(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out)
{
    const HRESULT hr = ((CreateScFn)g_createSc.orig)(f, dev, d, out);
    if (SUCCEEDED(hr))
        Guard("CreateSwapChain", [dev] { OnFactoryQueue(dev); });
    if (SUCCEEDED(hr) && out && *out && ultrawide::Enabled()) {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED((*out)->GetDesc(&desc))) {
            ultrawide::NoteWindow(ultrawide::Dx, desc.OutputWindow);
            ultrawide::NoteSwapchain(ultrawide::Dx, desc.BufferDesc.Width, desc.BufferDesc.Height);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HkCreateScHwnd(IDXGIFactory2* f, IUnknown* dev, HWND hw, const DXGI_SWAP_CHAIN_DESC1* d,
                                         const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out)
{
    const HRESULT hr = ((CreateScHwndFn)g_createScHwnd.orig)(f, dev, hw, d, fs, o, out);
    if (SUCCEEDED(hr))
        Guard("CreateSwapChainForHwnd", [dev] { OnFactoryQueue(dev); });
    if (SUCCEEDED(hr) && out && *out && ultrawide::Enabled()) {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        ultrawide::NoteWindow(ultrawide::Dx, hw);
        if (SUCCEEDED((*out)->GetDesc1(&desc)))
            ultrawide::NoteSwapchain(ultrawide::Dx, desc.Width, desc.Height);
    }
    return hr;
}

void LogEnvironment()
{
    wchar_t exe[MAX_PATH] = L"";
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* base = exe;
    for (DWORD i = 0; i < n; i++)
        if (exe[i] == L'\\' || exe[i] == L'/')
            base = exe + i + 1;
    Log("dx12: overlay loaded by injection into %ls, pid %lu", base, GetCurrentProcessId());

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    auto rtlGetVersion = ntdll ? (RtlGetVersionFn)(void*)GetProcAddress(ntdll, "RtlGetVersion") : nullptr;
    OSVERSIONINFOW vi = {};
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (rtlGetVersion && rtlGetVersion(&vi) == 0)
        Log("dx12: Windows %lu.%lu build %lu", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
    using WineVersionFn = const char*(__cdecl*)();
    auto wine = ntdll ? (WineVersionFn)(void*)GetProcAddress(ntdll, "wine_get_version") : nullptr;
    if (wine)
        Log("dx12: running under Wine/Proton %s", wine());

    static const wchar_t* const kModules[] = {
        L"vulkan-1.dll", L"opengl32.dll", L"d3d11.dll", L"d3d12.dll", L"D3D12Core.dll", L"dxgi.dll", L"GameOverlayRenderer64.dll",
        L"DiscordHook64.dll", L"RTSSHooks64.dll", L"graphics-hook64.dll", L"ReShade64.dll"};
    char list[512] = "";
    for (const wchar_t* m : kModules) {
        if (!GetModuleHandleW(m))
            continue;
        char part[48];
        snprintf(part, sizeof(part), "%s%ls", list[0] ? ", " : "", m);
        strncat(list, part, sizeof(list) - strlen(list) - 1);
    }
    Log("dx12: modules present: %s", list[0] ? list : "none of interest");
    wchar_t sys[MAX_PATH] = L"", dxgi[MAX_PATH] = L"";
    HMODULE dx = GetModuleHandleW(L"dxgi.dll");
    if (dx && GetSystemDirectoryW(sys, MAX_PATH) && GetModuleFileNameW(dx, dxgi, MAX_PATH)) {
        const size_t sl = wcslen(sys);
        const bool system = _wcsnicmp(dxgi, sys, sl) == 0;
        Log("dx12: dxgi.dll is %s", system ? "the system copy" : "NOT the system copy (a proxy such as ReShade, DXVK or Special K)");
    }
}

// Graphics DLLs are resolved here, never imported, so the Vulkan layer path loads none of them.
HMODULE LoadSystemDll(const wchar_t* name)
{
    HMODULE m = GetModuleHandleW(name);
    return m ? m : LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

bool ResolveImports()
{
    HMODULE dxgi = LoadSystemDll(L"dxgi.dll");
    HMODULE d3d12 = LoadSystemDll(L"d3d12.dll");
    HMODULE compiler = LoadSystemDll(L"d3dcompiler_47.dll");
    g_createFactory1 = dxgi ? (CreateFactory1Fn)(void*)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    g_createDevice = d3d12 ? (CreateDeviceFn)(void*)GetProcAddress(d3d12, "D3D12CreateDevice") : nullptr;
    g_compile = compiler ? (CompileFn)(void*)GetProcAddress(compiler, "D3DCompile") : nullptr;
    if (g_createFactory1 && g_createDevice && g_compile)
        return true;
    Log("dx12: missing system graphics DLLs (dxgi %s, d3d12 %s, d3dcompiler_47 %s)", g_createFactory1 ? "ok" : "missing",
        g_createDevice ? "ok" : "missing", g_compile ? "ok" : "missing");
    return false;
}

#include "ultrawide_dx12_hook.inc"

bool InstallHooks()
{
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = g_self;
    wc.lpszClassName = L"chaosgate_dx12_dummy";
    RegisterClassExW(&wc);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, g_self, nullptr);
    if (!hw) {
        Log("dx12: dummy window failed (%lu)", GetLastError());
        return false;
    }
    IDXGIFactory4* factory = nullptr;
    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    IDXGISwapChain3* sc3 = nullptr;
    void** scVt = nullptr;
    void** sc3Vt = nullptr;
    void** qVt = nullptr;
    void** fVt = nullptr;
    bool warp = false;
    bool c = false, ch = false;
    HRESULT hr = g_createFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        // In before the dummy device, which is slow to make on D3DMetal: a swapchain the game makes meanwhile is seen.
        fVt = *reinterpret_cast<void***>(factory);
        c = Patch(g_createSc, "CreateSwapChain", &fVt[kVtCreateSc], (void*)&HkCreateSc);
        ch = Patch(g_createScHwnd, "CreateSwapChainForHwnd", &fVt[kVtCreateScHwnd], (void*)&HkCreateScHwnd);
#ifdef CG_TEST
        wchar_t ms[16] = L"";
        const DWORD len = GetEnvironmentVariableW(L"CHAOSGATE_DX12_TEST_DUMMYDELAY", ms, 16);
        if (len > 0 && len < 16)
            Sleep((DWORD)_wtoi(ms));
#endif
        t_dummy = true;
        hr = g_createDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
        if (FAILED(hr)) {
            IDXGIAdapter* w = nullptr;
            if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&w)))) {
                hr = g_createDevice(w, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
                warp = SUCCEEDED(hr);
                w->Release();
            }
        }
    }
    if (SUCCEEDED(hr)) {
        InstallShaderPatchHook(dev);
        InstallUltrawideHudHook(dev);
    }
    if (SUCCEEDED(hr)) {
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
        if (SUCCEEDED(hr))
            g_dummyQueue.store(queue, std::memory_order_relaxed);
    }
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = 64;
        sd.Height = 64;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Scaling = DXGI_SCALING_STRETCH;
        hr = factory->CreateSwapChainForHwnd(queue, hw, &sd, nullptr, nullptr, &sc1);
    }
    t_dummy = false;
    if (SUCCEEDED(hr)) {
        scVt = *reinterpret_cast<void***>(sc1);
        qVt = *reinterpret_cast<void***>(queue);
        if (SUCCEEDED(sc1->QueryInterface(IID_PPV_ARGS(&sc3))) && sc3)
            sc3Vt = *reinterpret_cast<void***>(sc3);
    } else {
        Log("dx12: dummy D3D12 swapchain failed (0x%08lX)", (unsigned long)hr);
    }
#ifdef CG_EXT
    if (scVt && qVt)
        ext::dx12trace::Install(dev);
#endif
    if (scVt && qVt)
        texswap::d3d::Install(dev);
    SafeRelease(sc3);
    SafeRelease(sc1);
    SafeRelease(queue);
    SafeRelease(dev);
    SafeRelease(factory);
    DestroyWindow(hw);
    UnregisterClassW(wc.lpszClassName, g_self);
    if (!scVt || !qVt) {
        Unpatch(g_createSc);
        Unpatch(g_createScHwnd);
        TakePending(false);
        return false;
    }
    if (warp)
        Log("dx12: dummy device used WARP (no hardware D3D12 device on the default adapter)");
    if (sc3Vt && sc3Vt != scVt) {
        Log("dx12: IDXGISwapChain3 has its own vtable; hooking that one");
        scVt = sc3Vt;
    }

    char m1[64], m2[64];
    Log("dx12: swapchain vtable in %s, queue vtable in %s", ModuleOf(scVt, m1, sizeof(m1)), ModuleOf(qVt, m2, sizeof(m2)));
    Log("dx12: Present code in %s%s", ModuleOf(scVt[kVtPresent], m1, sizeof(m1)), DetourHint(scVt[kVtPresent]));
    Log("dx12: ExecuteCommandLists code in %s%s", ModuleOf(qVt[kVtExecute], m1, sizeof(m1)), DetourHint(qVt[kVtExecute]));

    bool e = Patch(g_execute, "ExecuteCommandLists", &qVt[kVtExecute], (void*)&HkExecute);
    if (!e && g_execute.protectFailed) {
        g_execute.orig = qVt[kVtExecute];
        AddQueueVt(qVt);
        g_queueCopies.store(true, std::memory_order_release);
        e = c && ch;
        Log("dx12: ExecuteCommandLists is hooked per queue through a vtable copy, made when the game creates its swapchain "
            "(CreateSwapChain %s, CreateSwapChainForHwnd %s); a swapchain made before is searched at its first Present",
            c ? "ok" : "FAILED", ch ? "ok" : "FAILED");
        TakePending(true);
    } else {
        Unpatch(g_createSc);
        Unpatch(g_createScHwnd);
        TakePending(false);
    }
    const bool r = Patch(g_resize, "ResizeBuffers", &scVt[kVtResizeBuffers], (void*)&HkResizeBuffers);
    const bool r1 = sc3Vt && Patch(g_resize1, "ResizeBuffers1", &scVt[kVtResizeBuffers1], (void*)&HkResizeBuffers1);
    const bool p1 = Patch(g_present1, "Present1", &scVt[kVtPresent1], (void*)&HkPresent1);
    const bool p = Patch(g_present, "Present", &scVt[kVtPresent], (void*)&HkPresent);
    Log("dx12: hooks: ExecuteCommandLists %s, ResizeBuffers %s, ResizeBuffers1 %s, Present1 %s, Present %s", e ? "ok" : "FAILED",
        r ? "ok" : "FAILED", r1 ? "ok" : "FAILED", p1 ? "ok" : "FAILED", p ? "ok" : "FAILED");
    return e && (p || p1);
}

bool LayerRequested()
{
    char buf[1024];
    const DWORD n = GetEnvironmentVariableA("VK_INSTANCE_LAYERS", buf, sizeof(buf));
    return n > 0 && n < sizeof(buf) && strstr(buf, kLayerName) != nullptr;
}

// Named per process by ChaosGate.Dx12Loader.exe: the request before it loads this DLL, the ready event once the
// DX12 entry has its hooks. The loader reports a load without the ready event as inactive.
void ObjectName(wchar_t* out, size_t n, const wchar_t* kind)
{
    swprintf(out, n, L"Local\\ChaosGateDx12%ls.%lu", kind, GetCurrentProcessId());
}

bool g_byRequest = false;

// Kept open for the process lifetime.
void SignalLoader(const wchar_t* kind)
{
    wchar_t name[64];
    ObjectName(name, 64, kind);
    if (HANDLE e = CreateEventW(nullptr, TRUE, FALSE, name))
        SetEvent(e);
}

DWORD WINAPI InitThread(void*)
{
    // The dummy device can take long under Proton or D3DMetal; the loader keeps waiting once this is set.
    SignalLoader(L"Started");
    LogEnvironment();
    Log(g_byRequest ? "dx12: started by the ChaosGate DX12 loader" : "dx12: started by CHAOSGATE_RENDERER=dx12");
    if (LayerRequested()) {
        Log("dx12: the Vulkan layer is requested for this process (VK_INSTANCE_LAYERS); the DX12 entry stays inert");
        SignalLoader(L"Inert");
        return 0;
    }
    if (!renderer::Claim(renderer::Dx12)) {
        Log("dx12: the Vulkan layer is active in this process; the DX12 entry stays inert");
        SignalLoader(L"Inert");
        return 0;
    }
    Log("dx12: renderer path DX12; the Vulkan layer is not used in this process");
    overlay::SetDx12Mode();
    bool ok = false;
#ifdef CG_TEST
    const bool noHooks = GetEnvironmentVariableW(L"CHAOSGATE_DX12_TEST_NOHOOKS", nullptr, 0) != 0;
#else
    constexpr bool noHooks = false;
#endif
    if (!noHooks && ResolveImports())
        Guard("hook install", [&ok] { ok = InstallHooks(); });
    if (!ok) {
        Disable("hooks not installed");
        // Releases the queues kept by the factory hooks; after a fault InstallHooks may not have reached it.
        Unpatch(g_createSc);
        Unpatch(g_createScHwnd);
        TakePending(false);
        SignalLoader(L"Failed");
        return 0;
    }
    Log("dx12: ready; the overlay binds at the game's next Present");
    SignalLoader(L"Ready");
    for (int i = 0; i < 300 && !g_disabled.load(); i++)
        Sleep(100);
    if (g_disabled.load())
        return 0;
    if (g_queueCopies.load() && g_queueCopied.load() == 0)
        Log("dx12: after 30 s: no queue hooked through a vtable copy; late capture found none (see above), or the game made "
            "its swapchain through CreateSwapChainForCoreWindow/ForComposition");
    if (g_presents.load() == 0) {
        if (g_executes.load() > 0)
            Log("dx12: after 30 s: D3D12 work seen but no Present reached the hook (swapchain made by another layer?)");
        else if (GetModuleHandleW(L"vulkan-1.dll"))
            Log("dx12: after 30 s: no D3D12 activity and vulkan-1.dll is loaded; the game most likely renders with Vulkan. Set the renderer to DX12.");
        else
            Log("dx12: after 30 s: no D3D12 activity at all");
    } else if (g_drawn.load() == 0) {
        Log("dx12: after 30 s: Present seen but no overlay frame drawn (see the lines above)");
    }
    return 0;
}

} // namespace

bool SrvAlloc(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu, bool plugin)
{
    if (!g_gpu.srvHeap)
        return false;
    // The last slot is the backend's shared fallback.
    const UINT limit = kSrvSlots - 1;
    if (plugin && g_gpu.srvCount >= limit - kSrvReserve)
        return false;
    for (UINT i = 0; i < limit; i++) {
        if (g_gpu.srvUsed[i])
            continue;
        g_gpu.srvUsed[i] = true;
        g_gpu.srvCount++;
        *cpu = g_gpu.srvHeap->GetCPUDescriptorHandleForHeapStart();
        *gpu = g_gpu.srvHeap->GetGPUDescriptorHandleForHeapStart();
        cpu->ptr += (SIZE_T)i * g_gpu.srvInc;
        gpu->ptr += (UINT64)i * g_gpu.srvInc;
        return true;
    }
    return false;
}

bool InOverlayFrame() { return t_holds; }

ID3D12CommandQueue* GameQueue() { return g_gameQueue.load(std::memory_order_relaxed); }

ID3D12Device* SwapchainDevice() { return g_scDevice.load(std::memory_order_acquire); }

void SrvFree(D3D12_CPU_DESCRIPTOR_HANDLE cpu)
{
    const UINT i = SlotOf(cpu);
    if (i < kSrvSlots - 1 && g_gpu.srvUsed[i]) {
        g_gpu.srvUsed[i] = false;
        g_gpu.srvCount--;
    }
}

void OnAttach(HMODULE self)
{
    wchar_t mode[16] = L"";
    const DWORD n = GetEnvironmentVariableW(L"CHAOSGATE_RENDERER", mode, 16);
    const bool env = n > 0 && n < 16 && _wcsicmp(mode, L"dx12") == 0;
    if (!env) {
        wchar_t request[64];
        ObjectName(request, 64, L"Request");
        HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, request);
        if (!h)
            return;
        CloseHandle(h);
        g_byRequest = true;
    }
    g_self = self;
    HANDLE t = CreateThread(nullptr, 0, &InitThread, nullptr, 0, nullptr);
    if (t)
        CloseHandle(t);
}

} // namespace cg::dx12

// imgui_impl_dx12.cpp is compiled with these names in place of the DLL imports.
extern "C" HRESULT WINAPI cg_CreateDXGIFactory1(REFIID riid, void** factory)
{
    return cg::dx12::g_createFactory1 ? cg::dx12::g_createFactory1(riid, factory) : E_NOTIMPL;
}

extern "C" HRESULT WINAPI cg_D3DCompile(const void* data, SIZE_T size, const char* name, const D3D_SHADER_MACRO* defines,
                                        ID3DInclude* include, const char* entry, const char* target, UINT flags1, UINT flags2,
                                        ID3DBlob** code, ID3DBlob** errors)
{
    return cg::dx12::g_compile ? cg::dx12::g_compile(data, size, name, defines, include, entry, target, flags1, flags2, code, errors)
                               : E_NOTIMPL;
}
