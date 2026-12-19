#include "overlay.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>

#include <imm.h>

#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_vulkan.h"
#include "imgui_impl_win32.h"
#include "clipboard.h"
#include "codewrite.h"
#include "crt.h"
#include "graphics.h"
#include "log.h"
#include "login.h"
#include "perf.h"
#include "post.h"
#include "host.h"
#include "textures.h"
#include "hudlayout.h"
#include "ultrawide.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace cg::overlay {
namespace {

constexpr const char* kVersion = "0.8.4";

// g_imgui guards the ImGui context (window thread feeds input, render thread builds frames).
// g_render serialises the render thread's GPU work, which runs without g_imgui held.
std::recursive_mutex g_imgui;
std::mutex g_render;
thread_local bool t_inFrame = false;
std::atomic<bool> g_wantMouse{false};
std::atomic<bool> g_wantKeyboard{false};
std::atomic<bool> g_visible{false};
std::atomic<bool> g_disabled{false};
std::atomic<bool> g_dx12{false};

bool g_context = false;
HWND g_hwnd = nullptr;
WNDPROC g_origProc = nullptr;
bool g_backend = false;
void* g_backendDevice = nullptr;
VkFormat g_backendFormat = VK_FORMAT_UNDEFINED;
VkQueue g_backendQueue = VK_NULL_HANDLE;
UINT g_toggleKey = VK_INSERT;
ImFont* g_fonts[3] = {};
unsigned g_loginDelayMs = 1500;
std::string g_iniPath;
std::string g_clientPath;
std::string g_clientVersion;
double g_shownAt = -1.0;
bool g_showDemo = false;
std::atomic<bool> g_diagnostics{false};

bool g_styleLinear = false;
DWORD g_windowThread = 0;
int g_textInput = -1;
bool g_autoLogin = false;
bool g_viewports = false;
VkFormat g_viewportFormat = VK_FORMAT_UNDEFINED;
int g_viewportCount = 1;
double g_nextViewportCheck = 0.0;
bool g_rescueWindows = false;
bool g_autoDone = false;
uint64_t g_managedUs = 0;
std::atomic<bool> g_userTyped{false};
ULONGLONG g_textInputSince = 0;
constexpr ULONGLONG kAutoLoginSettleMs = 1000;

// Wine reports no IME, so winit never attaches or detaches one and Wine's ImmGetContext always returns a context.
// There the client is told an IME exists and its calls are recorded, not passed on: -1 until it makes one, then 0 or 1.
std::atomic<int> g_imeAllowed{-1};
using AssocExFn = BOOL(WINAPI*)(HWND, HIMC, DWORD);
using MetricsFn = int(WINAPI*)(int);
AssocExFn g_assocEx = nullptr;
MetricsFn g_metrics = nullptr;
bool g_imeReal = false;

BOOL WINAPI HkAssociateContextEx(HWND hwnd, HIMC imc, DWORD flags)
{
    if (hwnd && hwnd == g_hwnd)
        g_imeAllowed = (imc || (flags & IACE_DEFAULT)) ? 1 : 0;
    return g_imeReal ? g_assocEx(hwnd, imc, flags) : TRUE;
}

int WINAPI HkGetSystemMetrics(int index)
{
    return index == SM_IMMENABLED && !g_imeReal ? 1 : g_metrics(index);
}

// Swaps every matching entry in the client's import table; returns how many.
int SwapImport(const char* dll, const char* name, void* hook)
{
    auto base = (uint8_t*)GetModuleHandleW(nullptr);
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return 0;
    int swapped = 0;
    for (auto d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; ++d) {
        if (_stricmp((const char*)(base + d->Name), dll) != 0 || !d->OriginalFirstThunk)
            continue;
        auto names = (IMAGE_THUNK_DATA*)(base + d->OriginalFirstThunk);
        auto slots = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
                continue;
            auto byName = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)byName->Name, name) != 0)
                continue;
            if (!codewrite::WritePointer((void**)&slots->u1.Function, hook))
                continue;
            ++swapped;
        }
    }
    return swapped;
}

void HookImeUnderWine()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    if (!RunningUnderWine())
        return;
    g_metrics = &GetSystemMetrics;
    g_imeReal = GetSystemMetrics(SM_IMMENABLED) != 0;
    g_assocEx = (AssocExFn)GetProcAddress(GetModuleHandleW(L"imm32.dll"), "ImmAssociateContextEx");
    const int assoc = g_assocEx ? SwapImport("imm32.dll", "ImmAssociateContextEx", (void*)&HkAssociateContextEx) : 0;
    if (!assoc) {
        Log("text input: Wine, the client's ImmAssociateContextEx import was not found; chat state stays unknown");
        return;
    }
    const int metrics = g_imeReal ? 0 : SwapImport("user32.dll", "GetSystemMetrics", (void*)&HkGetSystemMetrics);
    if (!g_imeReal && !metrics)
        Log("text input: Wine, GetSystemMetrics import not found; chat state stays unknown");
    else
        Log("text input: Wine%s, following the client's IME calls (%d+%d imports)", g_imeReal ? " with an IME" : "", assoc, metrics);
}

// winit leaves IME detached from the window until the game asks for text input.
void ProbeTextInput()
{
    if (!g_hwnd || GetCurrentThreadId() != g_windowThread)
        return;
    int on = g_imeAllowed;
    if (on < 0) {
        HIMC imc = ImmGetContext(g_hwnd);
        on = imc != nullptr;
        if (imc)
            ImmReleaseContext(g_hwnd, imc);
    }
    if (on != g_textInput) {
        g_textInput = on;
        g_textInputSince = GetTickCount64();
        Log("text input %s", on ? "on" : "off");
    }
}

// The client opens on the login box with text input on; it turns off once logged in.
void MaybeAutoLogin()
{
    if (!g_autoLogin || g_autoDone || g_textInput != 1)
        return;
    if (g_userTyped) {
        g_autoDone = true;
        Log("auto login: skipped, keys were pressed at the login box");
        return;
    }
    if (!login::Available()) {
        g_autoDone = true;
        return;
    }
    if (GetTickCount64() - g_textInputSince < kAutoLoginSettleMs || GetForegroundWindow() != g_hwnd)
        return;
    g_autoDone = true;
    Log("auto login: login box ready");
    login::Start(g_hwnd, g_loginDelayMs, g_toggleKey);
}

ImFont* AddFont(ImGuiIO& io, const char* file, float size)
{
    std::string path = std::string("C:\\Windows\\Fonts\\") + file;
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return nullptr;
    return io.Fonts->AddFontFromFileTTF(path.c_str(), size);
}

bool IsSrgb(VkFormat f)
{
    return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB || f == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

// ImGui colours are authored in sRGB; an sRGB swapchain expects linear values and re-encodes them.
void MatchStyle(bool want)
{
    if (want == g_styleLinear)
        return;
    const float e = want ? 2.2f : 1.0f / 2.2f;
    for (ImVec4& c : ImGui::GetStyle().Colors) {
        c.x = powf(c.x, e);
        c.y = powf(c.y, e);
        c.z = powf(c.z, e);
    }
    g_styleLinear = want;
}

struct FrameScope {
    FrameScope() { t_inFrame = true; }
    ~FrameScope() { t_inFrame = false; }
};

void CheckVk(VkResult r)
{
    if (r != VK_SUCCESS)
        Log("ImGui Vulkan backend: VkResult %d", r);
}

void ReadClientInfo()
{
    wchar_t path[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    // File name only: the full path can hold the Windows user name.
    std::wstring full(path, n);
    const size_t slash = full.find_last_of(L"\\/");
    g_clientPath = ToUtf8(slash == std::wstring::npos ? full : full.substr(slash + 1));
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(path, &handle);
    if (!size)
        return;
    std::string buf(size, '\0');
    if (!GetFileVersionInfoW(path, 0, size, buf.data()))
        return;
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (VerQueryValueW(buf.data(), L"\\", (void**)&ffi, &len) && ffi) {
        char v[64];
        snprintf(v, sizeof(v), "%u.%u.%u.%u", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                 HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
        g_clientVersion = v;
    }
}

void ReadConfig()
{
    std::wstring ini = HomeDir() + L"\\overlay.ini";
    wchar_t buf[32];
    GetPrivateProfileStringW(L"overlay", L"toggle_key", L"0x2D", buf, 32, ini.c_str());
    unsigned long key = wcstoul(buf, nullptr, 0);
    if (key > 0 && key < 256)
        g_toggleKey = (UINT)key;
    GetPrivateProfileStringW(L"overlay", L"login_delay_ms", L"1500", buf, 32, ini.c_str());
    unsigned long delay = wcstoul(buf, nullptr, 0);
    if (delay >= 200 && delay <= 10000)
        g_loginDelayMs = (unsigned)delay;
    wchar_t autoLogin[8] = L"";
    GetEnvironmentVariableW(L"CHAOSGATE_AUTO_LOGIN", autoLogin, 8);
    g_autoLogin = autoLogin[0] == L'1';
    g_viewports = !g_dx12 && GetPrivateProfileIntW(L"overlay", L"multi_viewport", 0, ini.c_str()) == 1;
}

// The ini is parsed again only when its write time or size changed.
bool ViewportSetting()
{
    static const std::wstring ini = HomeDir() + L"\\overlay.ini";
    static FILETIME seenTime{};
    static DWORD seenSize = 0;
    static bool seen = false, value = false;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(ini.c_str(), GetFileExInfoStandard, &fa)) {
        if (seen && CompareFileTime(&fa.ftLastWriteTime, &seenTime) == 0 && fa.nFileSizeLow == seenSize)
            return value;
        seen = true;
        seenTime = fa.ftLastWriteTime;
        seenSize = fa.nFileSizeLow;
    } else {
        seen = false;
    }
    value = GetPrivateProfileIntW(L"overlay", L"multi_viewport", 0, ini.c_str()) == 1;
    return value;
}

int CreateViewportSurface(ImGuiViewport* vp, ImU64, const void*, ImU64* out)
{
    return (int)CreateSurface(g_backendDevice, (HWND)vp->PlatformHandleRaw, (VkSurfaceKHR*)out);
}

// Overlay windows outside the game belong to the present thread, which has no message loop of its own.
void PumpViewportMessages()
{
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    for (int i = 1; i < pio.Viewports.Size; i++) {
        HWND h = (HWND)pio.Viewports[i]->PlatformHandleRaw;
        if (!h)
            continue;
        MSG m;
        while (PeekMessageW(&m, h, 0, 0, PM_REMOVE)) {
            // The toggle key works while a window outside the game has focus.
            const bool down = m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN;
            if ((down || m.message == WM_KEYUP || m.message == WM_SYSKEYUP) && m.wParam == g_toggleKey) {
                if (down && !(m.lParam & (1LL << 30))) {
                    g_visible = !g_visible;
                    Log("overlay %s", g_visible ? "shown" : "hidden");
                }
                continue;
            }
            // hwnd 0 reaches only ChaosGate's key capture, never plugin handlers.
            if (down) {
                if (const api::ManagedApi* managed = host::Managed()) {
                    int64_t result = 0;
                    if (managed->windowMessage(nullptr, m.message, (uint64_t)m.wParam, (int64_t)m.lParam, &result))
                        continue;
                }
            }
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}

// Releases always reach the game, so nothing pressed before the overlay took focus stays held.
bool IsBlockableMouse(UINT m)
{
    switch (m) {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        return true;
    default:
        return false;
    }
}

bool IsBlockableKey(UINT m, WPARAM w)
{
    if (m == WM_SYSKEYDOWN && w == VK_F4)
        return false;
    return m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_CHAR || m == WM_SYSCHAR || m == WM_UNICHAR;
}

bool BlockRawInput(LPARAM l, bool mouse, bool keyboard)
{
    RAWINPUT ri{};
    UINT size = sizeof(ri);
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) == (UINT)-1)
        return false;
    if (ri.header.dwType == RIM_TYPEMOUSE) {
        const USHORT ups = RI_MOUSE_BUTTON_1_UP | RI_MOUSE_BUTTON_2_UP | RI_MOUSE_BUTTON_3_UP | RI_MOUSE_BUTTON_4_UP
                         | RI_MOUSE_BUTTON_5_UP;
        return mouse && (ri.data.mouse.usButtonFlags & ups) == 0;
    }
    if (ri.header.dwType == RIM_TYPEKEYBOARD)
        return keyboard && (ri.data.keyboard.Flags & RI_KEY_BREAK) == 0;
    return false;
}

bool IsFocusLoss(UINT m, WPARAM w)
{
    return (m == WM_NCACTIVATE && w == 0) || m == WM_KILLFOCUS || (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE)
        || (m == WM_ACTIVATEAPP && w == 0);
}

// Showing or destroying an outside window inside a frame can send the game window a focus loss; plugins cannot
// see messages sent inside a frame, so it is held and posted after the frame, when they can.
std::atomic<bool> g_heldFocusLoss{false};
// lParam of a replayed loss; ImGui never saw these, and a focus loss there drops a click in progress.
constexpr LPARAM kReplayTag = 0x43471F05;

void PostHeldFocusLoss()
{
    if (!g_heldFocusLoss.exchange(false))
        return;
    if (!g_hwnd || GetForegroundWindow() == g_hwnd)
        return;
    PostMessageW(g_hwnd, WM_NCACTIVATE, FALSE, kReplayTag);
    PostMessageW(g_hwnd, WM_ACTIVATE, WA_INACTIVE, kReplayTag);
    PostMessageW(g_hwnd, WM_ACTIVATEAPP, FALSE, kReplayTag);
    PostMessageW(g_hwnd, WM_KILLFOCUS, 0, kReplayTag);
}

LRESULT CALLBACK HookWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    WNDPROC orig = g_origProc;
    if (graphics::OnMessage(m, t_inFrame || g_disabled))
        return 0;
    if (t_inFrame && !g_disabled && IsFocusLoss(m, w)) {
        g_heldFocusLoss = true;
        return m == WM_NCACTIVATE ? DefWindowProcW(h, m, w, l) : 0;
    }
    if (t_inFrame || g_disabled)
        return CallWindowProcW(orig, h, m, w, l);

    if (m == WM_KEYDOWN && w != g_toggleKey)
        g_userTyped = true;
    if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && w == g_toggleKey) {
        if (!(l & (1LL << 30))) {
            g_visible = !g_visible;
            Log("overlay %s", g_visible ? "shown" : "hidden");
        }
        return 0;
    }
    if ((m == WM_KEYUP || m == WM_SYSKEYUP) && w == g_toggleKey)
        return 0;
    // The game may hide the system cursor; show it while the overlay is open.
    if (m == WM_SETCURSOR && (g_visible || g_wantMouse) && LOWORD(l) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    }

    const bool replay = l == kReplayTag && IsFocusLoss(m, w);
    if (replay)
        l = 0;
    else {
        std::lock_guard<std::recursive_mutex> lk(g_imgui);
        if (g_context)
            ImGui_ImplWin32_WndProcHandler(h, m, w, l);
    }
    if (const api::ManagedApi* managed = host::Managed()) {
        int64_t result = 0;
        if (managed->windowMessage(h, m, (uint64_t)w, (int64_t)l, &result))
            return (LRESULT)result;
    }
    // Plugin windows stay up with the menu closed, so capture follows ImGui rather than the menu.
    bool block = false;
    {
        const bool mouse = g_wantMouse, keyboard = g_wantKeyboard;
        if (m == WM_INPUT)
            block = BlockRawInput(l, mouse, keyboard);
        else
            block = (mouse && IsBlockableMouse(m)) || (keyboard && IsBlockableKey(m, w));
    }
    if (block)
        return m == WM_INPUT ? DefWindowProcW(h, m, w, l) : 0;
    // HUD layout first takes a moved group back to where the HUD put it, then ultrawide takes chat to the game's place.
    LPARAM moveTo = 0, wideTo = 0;
    bool routed = hudlayout::RouteMouse(h, m, w, l, moveTo);
    if (ultrawide::RouteChatMouse(h, m, w, l, wideTo)) {
        routed = true;
        moveTo = wideTo;
    }
    if (routed && m != WM_MOUSEMOVE)
        CallWindowProcW(orig, h, WM_MOUSEMOVE, (m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL) ? GET_KEYSTATE_WPARAM(w) : w, moveTo);
    return CallWindowProcW(orig, h, m, w, l);
}

void CreateContextOnce()
{
    if (g_context)
        return;
    ReadConfig();
    ReadClientInfo();
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    clipboard::Install();
    ImGuiIO& io = ImGui::GetIO();
    g_iniPath = ToUtf8(HomeDir() + L"\\overlay-imgui.ini");
    io.IniFilename = g_iniPath.c_str();
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    if (g_viewports)
        io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    // Owned by the game window, so handing focus back to the game never puts it above them.
    io.ConfigViewportsNoDefaultParent = false;
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.Colors[ImGuiCol_WindowBg].w = 0.88f;
    g_fonts[0] = AddFont(io, "segoeui.ttf", 17.0f);
    if (!g_fonts[0])
        g_fonts[0] = io.Fonts->AddFontDefault();
    g_fonts[1] = AddFont(io, "bahnschrift.ttf", 17.0f);
    g_fonts[2] = AddFont(io, "consola.ttf", 15.0f);
    g_context = true;
    host::Start();
    Log("ImGui %s context created; toggle key 0x%02X; outside windows %s; client %s %s", IMGUI_VERSION, g_toggleKey, g_viewports ? "on" : "off", g_clientPath.c_str(),
        g_clientVersion.c_str());
}

// Outside windows never take focus: the client reads the controller only while one of its own windows is in front,
// and keys still reach the menu through the game window's hook.
void (*g_platformUpdateWindow)(ImGuiViewport*) = nullptr;

void KeepNoActivate(ImGuiViewport* vp)
{
    HWND h = (HWND)vp->PlatformHandleRaw;
    if (!h)
        return;
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (!(ex & WS_EX_NOACTIVATE))
        SetWindowLongPtrW(h, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
}

void ShowWithoutFocus(ImGuiViewport* vp)
{
    KeepNoActivate(vp);
    SetWindowPos((HWND)vp->PlatformHandleRaw, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW | SWP_NOACTIVATE);
}

// The backend rewrites the extended style when a viewport's flags change.
void UpdateWithoutFocus(ImGuiViewport* vp)
{
    if (g_platformUpdateWindow)
        g_platformUpdateWindow(vp);
    KeepNoActivate(vp);
}

void SetFocusNowhere(ImGuiViewport*) {}

int PendingTextures()
{
    int n = 0;
    for (ImTextureData* tex : ImGui::GetPlatformIO().Textures)
        n += tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates;
    return n;
}

// A click or drag can still activate an outside window; the client then stops reading the controller.
// Hand the foreground back once the mouse is released, so a drag keeps its capture.
void KeepGameInFront()
{
    if (!g_hwnd || GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0 || GetAsyncKeyState(VK_MBUTTON) < 0)
        return;
    const HWND fg = GetForegroundWindow();
    if (!fg || fg == g_hwnd)
        return;
    // Focusing the game window closes open popups (colour pickers, combos).
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
        return;
    const ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    for (int i = 1; i < pio.Viewports.Size; i++) {
        if ((HWND)pio.Viewports[i]->PlatformHandleRaw != fg)
            continue;
        const bool ok = SetForegroundWindow(g_hwnd) != 0;
        // The outside window's focus loss reached ImGui, the game window's gain did not (sent inside the frame).
        if (ok)
            ImGui::GetIO().AddFocusEvent(true);
        static int logged = 0;
        if (logged < 5) {
            logged++;
            Log("overlay: an outside window took focus; game window brought back%s", ok ? "" : " (refused)");
        }
        return;
    }
}

bool InitWin32(HWND hwnd)
{
    if (!ImGui_ImplWin32_Init(hwnd))
        return false;
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    g_platformUpdateWindow = pio.Platform_UpdateWindow;
    pio.Platform_ShowWindow = &ShowWithoutFocus;
    pio.Platform_UpdateWindow = &UpdateWithoutFocus;
    pio.Platform_SetWindowFocus = &SetFocusNowhere;
    return true;
}

bool BindWindow(HWND hwnd)
{
    if (hwnd == g_hwnd)
        return true;
    if (g_hwnd) {
        if (IsWindow(g_hwnd) && g_origProc)
            SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)g_origProc);
        ImGui_ImplWin32_Shutdown();
        g_hwnd = nullptr;
        g_origProc = nullptr;
    }
    if (!InitWin32(hwnd))
        return false;
    g_origProc = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    g_hwnd = hwnd;
    g_imeAllowed = -1;
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)&HookWndProc);
    DWORD pid = 0;
    DWORD windowThread = GetWindowThreadProcessId(hwnd, &pid);
    g_windowThread = windowThread;
    HookImeUnderWine();
    Log("bound to window %p (window thread %lu, present thread %lu)", (void*)hwnd, windowThread, GetCurrentThreadId());
    return true;
}

// The backend's ImageCount: frames a texture must stay unused before its destroy.
uint32_t BackendImageCount(const FrameTarget& t) { return t.imageCount > 8 ? t.imageCount : 8; }

bool BindBackend(const FrameTarget& t)
{
    if (g_backend && (g_backendDevice != t.deviceKey || g_backendFormat != t.format || g_backendQueue != t.queue)) {
        WaitDeviceIdle(g_backendDevice);
        textures::ReleaseGpu();
        ImGui_ImplVulkan_Shutdown();
        g_backend = false;
        Log("ImGui Vulkan backend released for rebind");
    }
    if (g_backend)
        return true;
    if (!ImGui_ImplVulkan_LoadFunctions(t.apiVersion, &BackendLoader, t.deviceKey)) {
        Log("ImGui_ImplVulkan_LoadFunctions failed");
        return false;
    }
    ImGui_ImplVulkan_InitInfo ii{};
    ii.ApiVersion = t.apiVersion;
    ii.Instance = t.instance;
    ii.PhysicalDevice = t.physical;
    ii.Device = t.device;
    ii.QueueFamily = t.family;
    ii.Queue = t.queue;
    ii.DescriptorPoolSize = 64 + textures::kMaxTextures;
    ii.MinImageCount = 2;
    ii.ImageCount = BackendImageCount(t);
    ii.PipelineInfoMain.RenderPass = t.renderPass;
    ii.PipelineInfoMain.Subpass = 0;
    ii.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.CheckVkResultFn = &CheckVk;
    // Outside windows render in the game's format, so the linearised style matches.
    g_viewportFormat = t.format;
    ii.PipelineInfoForViewports.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.PipelineInfoForViewports.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineInfoForViewports.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_viewportFormat;
    ImGui::GetPlatformIO().Platform_CreateVkSurface = &CreateViewportSurface;
    if (!ImGui_ImplVulkan_Init(&ii)) {
        Log("ImGui_ImplVulkan_Init failed");
        return false;
    }
    g_backend = true;
    g_backendDevice = t.deviceKey;
    g_backendFormat = t.format;
    g_backendQueue = t.queue;
    Log("ImGui Vulkan backend ready (format %d, family %u)", t.format, t.family);
    return true;
}

struct FrameInfo {
    uint32_t width, height, images;
    int format;
    uint32_t apiVersion;
    const Dx12Frame* dx12;
};

void DrawUi(const FrameInfo& t)
{
    const double now = ImGui::GetTime();
    if (g_shownAt < 0.0)
        g_shownAt = now;

    if (!g_visible && !graphics::UiHidden()) {
        if (now - g_shownAt < 20.0) {
            const ImVec2 o = ImGui::GetMainViewport()->Pos;
            ImGui::SetNextWindowPos(ImVec2(o.x + 12.0f, o.y + 12.0f));
            ImGui::SetNextWindowBgAlpha(0.55f);
            ImGui::Begin("##chaosgate-hint", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize
                             | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
            MarkOwnWindow();
            char key[32];
            UINT scan = MapVirtualKeyW(g_toggleKey, MAPVK_VK_TO_VSC);
            if (!GetKeyNameTextA((LONG)((scan & 0xFF) << 16 | (g_toggleKey == VK_INSERT ? 1 << 24 : 0)), key, sizeof(key)))
                snprintf(key, sizeof(key), "0x%02X", g_toggleKey);
            ImGui::Text("ChaosGate loaded. Press %s to open.", key);
            ImGui::End();
        }
    }

    graphics::Tick();
    const api::ManagedApi* managed = host::Managed();
    if (managed) {
        ImGuiErrorRecoveryState state;
        ImGui::ErrorRecoveryStoreState(&state);
        const int64_t t0 = perf::Now();
        managed->draw();
        g_managedUs = perf::Since(t0);
        ImGui::ErrorRecoveryTryToRecoverState(&state);
    }
    if (!g_visible || (managed && !g_diagnostics))
        return;

    ImGuiIO& io = ImGui::GetIO();
    bool open = true;
    {
        const ImVec2 o = ImGui::GetMainViewport()->Pos;
        ImGui::SetNextWindowPos(ImVec2(o.x + 40.0f, o.y + 40.0f), ImGuiCond_FirstUseEver);
    }
    ImGui::SetNextWindowSize(ImVec2(480.0f, 0.0f), ImGuiCond_FirstUseEver);
    const bool diagnosticsShown = ImGui::Begin(managed ? "ChaosGate diagnostics" : "ChaosGate", &open);
    MarkOwnWindow();
    if (diagnosticsShown) {
        ImGui::TextDisabled("Overlay %s", kVersion);
        ImGui::Separator();
        if (ImGui::BeginTable("info", 2, ImGuiTableFlags_SizingStretchProp)) {
            auto row = [](const char* k, const char* fmt, auto... args) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", k);
                ImGui::TableNextColumn();
                ImGui::Text(fmt, args...);
            };
            row("Frame rate", "%.1f fps (%.2f ms)", io.Framerate, io.Framerate > 0 ? 1000.0f / io.Framerate : 0.0f);
            row("Presents", "%llu (overlay drew %llu)", (unsigned long long)stats.presents.load(),
                (unsigned long long)stats.overlayFrames.load());
            if (t.dx12)
                row("Swapchain", "%ux%u, %s, %u buffers, %s", t.width, t.height, t.dx12->format, t.images, t.dx12->swapchain);
            else
                row("Swapchain", "%ux%u, format %d, %u images, %s", t.width, t.height, t.format, t.images,
                    stats.presentMode.load());
            row("Swapchains made", "%u", stats.swapchainsCreated.load());
            row("Window", "%.0fx%.0f", io.DisplaySize.x, io.DisplaySize.y);
            row("GPU", "%s", stats.gpuName);
            if (t.dx12)
                row("Renderer", "DX12, feature level %s", t.dx12->featureLevel);
            else
                row("Vulkan", "device %u.%u.%u, instance %u.%u", VK_API_VERSION_MAJOR(stats.deviceApi),
                    VK_API_VERSION_MINOR(stats.deviceApi), VK_API_VERSION_PATCH(stats.deviceApi),
                    VK_API_VERSION_MAJOR(t.apiVersion), VK_API_VERSION_MINOR(t.apiVersion));
            row("Text input", "%s", g_textInput < 0 ? "unknown (renders off the window thread)" : g_textInput ? "on" : "off");
            row("Framework", "%s", host::Status());
            row("Client", "%s", g_clientVersion.empty() ? "?" : g_clientVersion.c_str());
            row("Base", "%p", (void*)GetModuleHandleW(nullptr));
            char crtText[160], postText[96];
            crt::Describe(crtText, sizeof(crtText));
            post::Describe(postText, sizeof(postText));
            row("CRT filter", "%s", crtText);
            row("Post filter", "%s", postText);
            ImGui::EndTable();
        }
        ImGui::Separator();
        ImGui::Checkbox("Show the ImGui demo window", &g_showDemo);
        if (ImGui::Button("Write diagnostics to the log")) {
            Log("diagnostics: fps=%.1f presents=%llu swap=%ux%u fmt=%d images=%u mode=%s window=%.0fx%.0f gpu=\"%s\" client=%s base=%p%s",
                io.Framerate, (unsigned long long)stats.presents.load(), t.width, t.height, t.format, t.images,
                stats.presentMode.load(), io.DisplaySize.x, io.DisplaySize.y, stats.gpuName, g_clientVersion.c_str(),
                (void*)GetModuleHandleW(nullptr), t.dx12 ? " renderer=dx12" : "");
        }
    }
    ImGui::End();
    if (!open) {
        if (managed)
            g_diagnostics = false;
        else
            g_visible = false;
    }
    if (g_showDemo)
        ImGui::ShowDemoWindow(&g_showDemo);
}

#ifdef CG_TEST
// CHAOSGATE_TEST_ATLAS=1: text at a new size every few frames, so the font atlas takes updates, grows and drops old pages.
void AtlasStress()
{
    static const bool on = GetEnvironmentVariableW(L"CHAOSGATE_TEST_ATLAS", nullptr, 0) > 0;
    static int frame = 0;
    if (!on)
        return;
    const float size = 12.0f + (float)((frame++ / 4) % 160);
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetMainViewport()->Pos.x + 20.0f, ImGui::GetMainViewport()->Pos.y + 200.0f));
    ImGui::Begin("##atlas-stress", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(nullptr, size);
    ImGui::TextUnformatted("Atlas 0123456789 ABCDEFGHIJKLMNOPQRSTUVWXYZ abcdefghijklmnopqrstuvwxyz");
    ImGui::PopFont();
    ImGui::End();
}
#endif

// ChaosGate's own windows of this frame (MarkOwnWindow). ImGui lock held.
ImVector<ImGuiWindow*> g_ownWindows;
// Post filter between plugin windows and ChaosGate's own: set while building, used by the submit. Render lock held.
ImDrawList* g_splitMarker = nullptr;
ImVector<ImDrawList*> g_splitOwn;
bool g_splitReady = false;
bool g_splitLogged = false;
void (*g_splitRun)(void*) = nullptr;
void* g_splitCtx = nullptr;
bool g_splitFired = false;
// A plugin modal is the top modal this frame: no raise and no split, so what is drawn on top is what takes the click.
bool g_pluginModal = false;

bool SplitWanted()
{
    const post::Plan& p = post::Current();
    return p.active && p.p.overlay != 0;
}

// Popups, combos, tooltips and child windows opened from an own window belong to it.
bool OwnWindow(ImGuiWindow* w)
{
    for (int depth = 0; w && depth < 32; depth++, w = w->ParentWindowInBeginStack ? w->ParentWindowInBeginStack : w->ParentWindow)
        if (g_ownWindows.contains(w))
            return true;
    return false;
}

// Before ImGui::Render: own windows draw over the filter, so they also take the mouse first.
void RaiseOwnWindows()
{
    g_pluginModal = false;
    if (g_ownWindows.empty() || !SplitWanted())
        return;
    // ImGui blocks hover outside a modal's stack, so an own window raised over a plugin's modal could not be clicked.
    if (ImGuiWindow* modal = ImGui::GetTopMostPopupModal(); modal && !OwnWindow(modal)) {
        g_pluginModal = true;
        return;
    }
    ImGuiContext& g = *GImGui;
    static ImVector<ImGuiWindow*> roots;
    roots.resize(0);
    for (ImGuiWindow* w : g.Windows)
        if (w->Active && !(w->Flags & ImGuiWindowFlags_ChildWindow) && OwnWindow(w))
            roots.push_back(w);
    for (ImGuiWindow* w : roots)
        ImGui::BringWindowToDisplayFront(w);
}

void SplitCallback(const ImDrawList*, const ImDrawCmd*)
{
    if (g_splitRun && !g_splitFired) {
        g_splitFired = true;
        g_splitRun(g_splitCtx);
    }
}

// After post::Build: plugin lists first, then the marker that runs the filter and resets the backend's state, then own lists.
void PrepareSplit(ImDrawData* dd)
{
    g_splitReady = false;
    g_splitRun = nullptr;
    const ImDrawCallback reset = ImGui::GetPlatformIO().DrawCallback_ResetRenderState;
    const bool wanted = SplitWanted();
    if (!wanted)
        g_splitLogged = false;
    if (!dd || !reset || g_ownWindows.empty() || !wanted || g_pluginModal)
        return;
    g_splitOwn.resize(0);
    for (ImGuiWindow* w : GImGui->Windows)
        if (w->Active && w->DrawList && OwnWindow(w))
            g_splitOwn.push_back(w->DrawList);
    ImVector<ImDrawList*>& lists = dd->CmdLists;
    static ImVector<ImDrawList*> own;
    own.resize(0);
    int kept = 0;
    for (ImDrawList* l : lists) {
        if (g_splitOwn.contains(l))
            own.push_back(l);
        else
            lists[kept++] = l;
    }
    if (own.empty())
        return;
    if (!g_splitMarker) {
        g_splitMarker = IM_NEW(ImDrawList)(nullptr);
        // Empty buffers still need storage: the DX12 backend copies from them.
        g_splitMarker->VtxBuffer.reserve(1);
        g_splitMarker->IdxBuffer.reserve(1);
    }
    g_splitMarker->CmdBuffer.resize(2);
    g_splitMarker->CmdBuffer[0] = ImDrawCmd();
    g_splitMarker->CmdBuffer[0].UserCallback = &SplitCallback;
    g_splitMarker->CmdBuffer[1] = ImDrawCmd();
    g_splitMarker->CmdBuffer[1].UserCallback = reset;
    lists.resize(kept);
    lists.push_back(g_splitMarker);
    for (ImDrawList* l : own)
        lists.push_back(l);
    g_splitReady = true;
    if (!g_splitLogged) {
        g_splitLogged = true;
        Log("post filter: over %d plugin draw list(s), under %d of ChaosGate's own", kept, own.Size);
    }
}

template <class Ops, class Submit>
void RunFrame(HWND hwnd, const FrameInfo& info, Ops& ops, const Submit& submit)
{
    const int64_t frameStart = perf::Now();
    std::lock_guard<std::mutex> renderLock(g_render);
    PostHeldFocusLoss();
    FrameScope scope;
    if (g_disabled)
        return;

    ImDrawData* dd = nullptr;
    uint64_t platformUs = 0;
    g_managedUs = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(g_imgui);
        CreateContextOnce();
        if (!BindWindow(hwnd)) {
            Disable("ImGui_ImplWin32_Init failed");
            return;
        }
        if (!ops.Bind())
            return;

        MatchStyle(ops.Linear());
        ops.BeforeBuild();
        ProbeTextInput();
        MaybeAutoLogin();
        ImGuiIO& vio = ImGui::GetIO();
        // ChaosGate's settings write multi_viewport; picked up within a second.
        if (ImGui::GetTime() >= g_nextViewportCheck) {
            g_nextViewportCheck = ImGui::GetTime() + 1.0;
            const bool want = !g_dx12 && ViewportSetting();
            if (want != g_viewports) {
                g_viewports = want;
                if (want) {
                    vio.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
                } else {
                    vio.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
                    // Not DestroyPlatformWindows(): it also frees the main viewport's backend data, which NewFrame then reads.
                    ImGuiContext& g = *ImGui::GetCurrentContext();
                    for (int i = 1; i < g.Viewports.Size; i++)
                        ImGui::DestroyPlatformWindow(g.Viewports[i]);
                    g_viewportCount = 1;
                    g_rescueWindows = true;
                }
                Log("overlay: windows outside the game %s", want ? "on" : "off");
            }
        }
        if (vio.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
            PumpViewportMessages();
        ops.NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGuiIO& io = ImGui::GetIO();
        if (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f)
            io.DisplayFramebufferScale = ImVec2((float)info.width / io.DisplaySize.x, (float)info.height / io.DisplaySize.y);
        io.MouseDrawCursor = false;
        // Hidden plugin windows, child windows and modals must not take input the player cannot see.
        constexpr ImGuiConfigFlags kNoInput = ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoKeyboard;
        if (graphics::UiHidden() && !g_visible)
            io.ConfigFlags |= kNoInput;
        else
            io.ConfigFlags &= ~kNoInput;
        ImGui::NewFrame();
        g_ownWindows.resize(0);
        // Combo lists and popups are windows of their own that the suppress scope cannot reach.
        if ((io.ConfigFlags & ImGuiConfigFlags_NoMouse) && GImGui->OpenPopupStack.Size > 0)
            ImGui::ClosePopupToLevel(0, false);
        // Windows that were on another screen come back into the game once the switch is off.
        if (g_rescueWindows) {
            g_rescueWindows = false;
            const ImVec2 o = ImGui::GetMainViewport()->Pos, d = io.DisplaySize;
            for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
                const bool off = w->Pos.x + w->Size.x < o.x + 20.0f || w->Pos.y + w->Size.y < o.y + 20.0f
                                 || w->Pos.x > o.x + d.x - 20.0f || w->Pos.y > o.y + d.y - 20.0f;
                if (off && !w->ParentWindow)
                    ImGui::SetWindowPos(w, ImVec2(o.x + 40.0f, o.y + 40.0f));
            }
        }
        DrawUi(info);
#ifdef CG_TEST
        AtlasStress();
#endif
        RaiseOwnWindows();
        ImGui::Render();
        clipboard::Tick(io.WantTextInput || GImGui->WantTextInputNextFrame == 1);
        ops.AfterRender();
        const int64_t platformStart = perf::Now();
        // Every frame, so switching outside windows on later finds the platform frame count current.
        ImGui::UpdatePlatformWindows();
        if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
            const int pending = PendingTextures();
            ImGui::RenderPlatformWindowsDefault();
            const int left = PendingTextures();
            if (pending > left)
                perf::texOutside.fetch_add((uint64_t)(pending - left), std::memory_order_relaxed);
            KeepGameInFront();
            const int n = ImGui::GetPlatformIO().Viewports.Size;
            if (n != g_viewportCount) {
                Log("overlay: %d window(s) outside the game", n - 1);
                g_viewportCount = n;
            }
        }
        const bool noInput = (io.ConfigFlags & ImGuiConfigFlags_NoMouse) != 0;
        g_wantMouse = io.WantCaptureMouse && !noInput;
        g_wantKeyboard = io.WantCaptureKeyboard && !noInput;
        dd = ImGui::GetDrawData();
        platformUs = perf::Since(platformStart);
        post::Build({info.dx12 != nullptr, ops.Linear(), info.width, info.height});
        PrepareSplit(dd);
    }
    const uint64_t lockedUs = perf::Since(frameStart);
    perf::build.Add(lockedUs > g_managedUs + platformUs ? lockedUs - g_managedUs - platformUs : 0);
    perf::managed.Add(g_managedUs);
    perf::platform.Add(platformUs);

    // The post filter draws over the game's frame even when no overlay window does.
    if (dd && (dd->TotalVtxCount != 0 || post::Current().active) && dd->DisplaySize.x > 0.0f && dd->DisplaySize.y > 0.0f) {
        const int64_t submitStart = perf::Now();
        const bool ok = submit(dd);
        perf::submit.Add(perf::Since(submitStart));
        if (ok)
            stats.overlayFrames++;
    }
    perf::frame.Add(perf::Since(frameStart));
}

struct VulkanOps {
    const FrameTarget& t;
    bool Bind()
    {
        if (BindBackend(t))
            return true;
        Disable("Vulkan backend init failed");
        return false;
    }
    bool Linear() const { return IsSrgb(t.format); }
    void BeforeBuild() { textures::Process(t); }
    void NewFrame() { ImGui_ImplVulkan_NewFrame(); }
    void AfterRender() { textures::ProcessImGui(t, BackendImageCount(t)); }
};

struct Dx12Ops {
    const Dx12Frame& f;
    Dx12Renderer& r;
    bool Bind() { return r.Bind(); }
    bool Linear() const { return f.linear; }
    void BeforeBuild() { r.BeforeBuild(); }
    void NewFrame() { r.NewFrame(); }
    void AfterRender() { r.AfterRender(); }
};

} // namespace

void Disable(const char* why, bool log)
{
    if (!g_disabled.exchange(true) && log)
        Log("overlay disabled: %s", why);
}

VkSemaphore RenderFrame(const FrameTarget& t, const std::function<VkSemaphore(ImDrawData*)>& submit)
{
    const FrameInfo info{t.width, t.height, t.imageCount, (int)t.format, t.apiVersion, nullptr};
    VulkanOps ops{t};
    VkSemaphore s = VK_NULL_HANDLE;
    RunFrame(t.hwnd, info, ops, [&](ImDrawData* dd) {
        s = submit(dd);
        return s != VK_NULL_HANDLE;
    });
    return s;
}

bool RenderFrameDx12(const Dx12Frame& f, Dx12Renderer& r)
{
    const FrameInfo info{f.width, f.height, f.buffers, 0, 0, &f};
    Dx12Ops ops{f, r};
    bool drawn = false;
    RunFrame(f.hwnd, info, ops, [&](ImDrawData* dd) { return drawn = r.Submit(dd); });
    return drawn;
}

void WithRenderLocks(const std::function<void()>& fn)
{
    std::lock_guard<std::mutex> renderLock(g_render);
    std::lock_guard<std::recursive_mutex> lk(g_imgui);
    fn();
}

bool ResetWindowBackend()
{
    if (!g_context || !g_hwnd)
        return true;
    ImGui_ImplWin32_Shutdown();
    if (InitWin32(g_hwnd))
        return true;
    Disable("ImGui_ImplWin32_Init failed after a renderer reset");
    return false;
}

void SetDx12Mode() { g_dx12 = true; }
bool Dx12Mode() { return g_dx12; }

bool Disabled() { return g_disabled; }

void MarkOwnWindow()
{
    // The fallback window is every top-level window's begin-stack parent.
    if (ImGuiWindow* w = GImGui ? GImGui->CurrentWindow : nullptr; w && !w->IsFallbackWindow)
        g_ownWindows.push_back(w);
}

void BeginPostSplit(void (*run)(void*), void* ctx)
{
    g_splitRun = g_splitReady ? run : nullptr;
    g_splitCtx = ctx;
    g_splitFired = false;
}

bool EndPostSplit()
{
    const bool fired = g_splitFired;
    g_splitRun = nullptr;
    g_splitCtx = nullptr;
    g_splitFired = false;
    return fired;
}
HWND Hwnd() { return g_hwnd; }
uint32_t WindowThread() { return g_windowThread; }
const char* ClientVersion() { return g_clientVersion.c_str(); }
bool MenuOpen() { return g_visible; }
void SetMenuOpen(bool open) { g_visible = open; }
bool DiagnosticsOpen() { return g_diagnostics; }
void SetDiagnosticsOpen(bool open) { g_diagnostics = open; }
bool StyleLinear() { return g_styleLinear; }
ImFont* Font(int index) { return index >= 0 && index < 3 && g_fonts[index] ? g_fonts[index] : g_fonts[0]; }
int TextInput() { return g_textInput; }
unsigned ToggleKey() { return g_toggleKey; }
void SetToggleKey(unsigned vk)
{
    if (vk == 0 || vk > 254 || vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_ESCAPE)
        return;
    g_toggleKey = (UINT)vk;
    wchar_t v[16];
    swprintf(v, 16, L"0x%02X", vk);
    WritePrivateProfileStringW(L"overlay", L"toggle_key", v, (HomeDir() + L"\\overlay.ini").c_str());
    Log("toggle key set to 0x%02X", vk);
}

void OnDeviceDestroyed(void* deviceKey)
{
    std::lock_guard<std::mutex> renderLock(g_render);
    std::lock_guard<std::recursive_mutex> lk(g_imgui);
    if (g_backend && g_backendDevice == deviceKey) {
        textures::ReleaseGpu();
        ImGui_ImplVulkan_Shutdown();
        g_backend = false;
        g_backendDevice = nullptr;
        Log("ImGui Vulkan backend released (device destroyed)");
    }
}

} // namespace cg::overlay
