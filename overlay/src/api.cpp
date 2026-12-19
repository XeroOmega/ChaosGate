#include "api.h"

#include <cmath>
#include <cstddef>
#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "codewrite.h"
#include "crt.h"
#include "graphics.h"
#include "hudlayout.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "log.h"
#include "memory.h"
#include "overlay.h"
#include "post.h"
#include "textures.h"
#include "textures_dx12.h"
#include "texswap.h"
#include "texswap_dx12.h"
#include "texswap_pack.h"
#include "ultrawide.h"
#include "vkcommon.h"
#ifdef CG_EXT
#include "ext/ext.h"
#endif

namespace cg::api {
namespace {

ImGuiErrorRecoveryState g_checkpoint;
bool g_haveCheckpoint = false;

// While set, plugin windows run but are left out of the frame, and direct drawing goes to a list that is never rendered.
bool g_suppress = false;
ImDrawList* g_scratch = nullptr;

void UiSuppress(uint8_t on)
{
    g_suppress = on != 0;
    if (!g_scratch)
        g_scratch = IM_NEW(ImDrawList)(&GImGui->DrawListSharedData);
    g_scratch->_ResetForNewFrame();
    if (!g_suppress)
        return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    g_scratch->_SetPixelDensity(vp->FramebufferScale.x);
    g_scratch->PushTexture(ImGui::GetIO().Fonts->TexRef);
    g_scratch->PushClipRect(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y), false);
}

// Panel layout (api.h). Render thread only, like every ImGui call.
struct PanelMove {
    std::string key;
    float x, y, scale;
    bool hidden;
};
std::vector<PanelMove> g_panelMoves;
std::vector<UiPanel> g_panelsDrawing, g_panelsSeen;
int g_panelsFrame = -1;
bool g_panelCall = false;
std::string g_panelOwner;
std::vector<ImGuiWindow*> g_panelWindows;
int g_panelFgVtx = 0;
// Foreground drawing of the call, in runs by the window that was current while it was drawn: drawing a plugin does
// with foreground on inside its window's Begin/End belongs to that window.
struct FgRun {
    int start;
    ImGuiWindow* window;
};
std::vector<FgRun> g_panelRuns;

ImDrawList* Fg() { return ImGui::GetForegroundDrawList(ImGui::GetMainViewport()); }

void PanelRun()
{
    if (!g_panelCall)
        return;
    ImGuiWindow* w = GImGui->CurrentWindow;
    g_panelRuns.push_back({Fg()->VtxBuffer.Size, w ? w->RootWindow : nullptr});
}

void PanelBegan(ImGuiWindow* w)
{
    if (!g_panelCall || !w || g_suppress)
        return;
    PanelRun();
    for (ImGuiWindow* seen : g_panelWindows)
        if (seen == w)
            return;
    g_panelWindows.push_back(w);
}

const PanelMove* FindMove(const std::string& key)
{
    for (const PanelMove& m : g_panelMoves)
        if (m.key == key)
            return &m;
    return nullptr;
}

void MoveVertices(ImDrawList* list, int from, int to, ImVec2 anchor, const PanelMove& m)
{
    for (int i = from; i < to; ++i) {
        ImVec2& p = list->VtxBuffer.Data[i].pos;
        p.x = anchor.x + (p.x - anchor.x) * m.scale + m.x;
        p.y = anchor.y + (p.y - anchor.y) * m.scale + m.y;
        if (m.hidden)
            list->VtxBuffer.Data[i].col = 0;
    }
}

void Note(const std::string& key, ImVec2 pos, ImVec2 size, ImVec2 anchor)
{
    UiPanel p{};
    snprintf(p.key, sizeof(p.key), "%s", key.c_str());
    const ImVec2 o = ImGui::GetMainViewport()->Pos;
    p.pos = {pos.x - o.x, pos.y - o.y};
    p.size = {size.x, size.y};
    p.anchor = {anchor.x - o.x, anchor.y - o.y};
    g_panelsDrawing.push_back(p);
}

struct Bounds {
    ImVec2 lo{FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX};
    bool Empty() const { return lo.x > hi.x; }
    // Visible vertices only: windows without a background still lay down invisible ones.
    void Add(const ImDrawList* list, int from, int to)
    {
        for (int i = from; i < to; ++i) {
            const ImDrawVert& v = list->VtxBuffer.Data[i];
            if ((v.col & IM_COL32_A_MASK) == 0)
                continue;
            lo = ImVec2(ImMin(lo.x, v.pos.x), ImMin(lo.y, v.pos.y));
            hi = ImVec2(ImMax(hi.x, v.pos.x), ImMax(hi.y, v.pos.y));
        }
    }
};

void UiPanelsBegin(const char* owner)
{
    const int frame = ImGui::GetFrameCount();
    if (frame != g_panelsFrame) {
        g_panelsSeen.swap(g_panelsDrawing);
        g_panelsDrawing.clear();
        g_panelsFrame = frame;
    }
    g_panelCall = owner && *owner;
    g_panelOwner = g_panelCall ? owner : "";
    g_panelWindows.clear();
    g_panelRuns.clear();
    g_panelFgVtx = Fg()->VtxBuffer.Size;
    PanelRun();
}

void UiPanelsEnd()
{
    if (!g_panelCall)
        return;
    PanelRun();
    g_panelCall = false;
    if (g_suppress)
        return;
    ImGuiContext& g = *GImGui;
    ImDrawList* fg = Fg();
    const int fgEnd = fg->VtxBuffer.Size;
    // Foreground runs of a window that is not one of this call's windows are loose drawing.
    auto ownerOf = [](ImGuiWindow* w) -> ImGuiWindow* {
        for (ImGuiWindow* seen : g_panelWindows)
            if (seen == w && !(w->Flags & ImGuiWindowFlags_ChildWindow))
                return w;
        return nullptr;
    };
    auto runEnd = [&](size_t i) { return i + 1 < g_panelRuns.size() ? g_panelRuns[i + 1].start : fgEnd; };
    for (ImGuiWindow* w : g_panelWindows) {
        if (w->Hidden || w->LastFrameActive != g.FrameCount || (w->Flags & ImGuiWindowFlags_ChildWindow))
            continue;
        const std::string key = g_panelOwner + "/" + w->Name;
        const PanelMove* m = FindMove(key);
        const ImVec2 anchor = w->Pos;
        Bounds b;
        for (ImGuiWindow* c : g.Windows) {
            if (c->RootWindow != w || c->LastFrameActive != g.FrameCount || c->Hidden)
                continue;
            ImDrawList* list = c->DrawList;
            b.Add(list, 0, list->VtxBuffer.Size);
            if (!m)
                continue;
            MoveVertices(list, 0, list->VtxBuffer.Size, anchor, *m);
            for (ImDrawCmd& cmd : list->CmdBuffer) {
                ImVec4& r = cmd.ClipRect;
                r = ImVec4(anchor.x + (r.x - anchor.x) * m->scale + m->x, anchor.y + (r.y - anchor.y) * m->scale + m->y,
                           anchor.x + (r.z - anchor.x) * m->scale + m->x, anchor.y + (r.w - anchor.y) * m->scale + m->y);
            }
        }
        for (size_t i = 0; i < g_panelRuns.size(); ++i) {
            if (ownerOf(g_panelRuns[i].window) != w)
                continue;
            const int from = std::max(g_panelRuns[i].start, g_panelFgVtx), to = runEnd(i);
            b.Add(fg, from, to);
            if (m)
                MoveVertices(fg, from, to, anchor, *m);
        }
        // A window that draws nothing visible (an input area, a hidden panel) gets no box.
        if (!b.Empty())
            Note(key, b.lo, ImVec2(b.hi.x - b.lo.x, b.hi.y - b.lo.y), anchor);
    }
    // Loose foreground drawing of this call. Its clip rects are the whole viewport, and a command may be shared with
    // drawing before the call, so only the vertices move.
    Bounds loose;
    for (size_t i = 0; i < g_panelRuns.size(); ++i)
        if (!ownerOf(g_panelRuns[i].window))
            loose.Add(fg, std::max(g_panelRuns[i].start, g_panelFgVtx), runEnd(i));
    if (!loose.Empty()) {
        const std::string key = g_panelOwner + "/#overlay";
        Note(key, loose.lo, ImVec2(loose.hi.x - loose.lo.x, loose.hi.y - loose.lo.y), loose.lo);
        if (const PanelMove* m = FindMove(key))
            for (size_t i = 0; i < g_panelRuns.size(); ++i)
                if (!ownerOf(g_panelRuns[i].window))
                    MoveVertices(fg, std::max(g_panelRuns[i].start, g_panelFgVtx), runEnd(i), loose.lo, *m);
    }
    g_panelWindows.clear();
    g_panelRuns.clear();
}

static_assert(sizeof(UiPanelMove) == 144 && sizeof(UiPanel) == 152 && sizeof(HudInfo) == 404);
uint8_t UiPanelsSet(const UiPanelMove* moves, uint32_t count, uint32_t size)
{
    if (size != sizeof(UiPanelMove) || count > 256 || (count && !moves))
        return 0;
    std::vector<PanelMove> next;
    for (uint32_t i = 0; i < count; ++i) {
        const UiPanelMove& m = moves[i];
        if (!(m.scale >= 0.25f && m.scale <= 4.0f) || !std::isfinite(m.offsetX) || !std::isfinite(m.offsetY))
            return 0;
        next.push_back({std::string(m.key, strnlen(m.key, sizeof(m.key))), m.offsetX, m.offsetY, m.scale, (m.flags & 2) != 0});
    }
    g_panelMoves.swap(next);
    return 1;
}

uint32_t UiPanelsSeen(UiPanel* out, uint32_t max)
{
    const auto& list = g_panelsFrame == ImGui::GetFrameCount() ? g_panelsSeen : g_panelsDrawing;
    const uint32_t n = std::min<uint32_t>(max, uint32_t(list.size()));
    for (uint32_t i = 0; i < n && out; ++i)
        out[i] = list[i];
    return out ? n : 0;
}

// Hidden after Begin: items are still submitted and Render skips the window. Input is cut in overlay.cpp.
uint8_t Shown(bool open)
{
    if (open && g_suppress)
        ImGui::GetCurrentWindow()->Hidden = true;
    return open;
}

void UiCheckpoint()
{
    ImGui::ErrorRecoveryStoreState(&g_checkpoint);
    g_haveCheckpoint = true;
}

uint8_t UiRecover()
{
    if (!g_haveCheckpoint)
        return 0;
    g_haveCheckpoint = false;
    ImGuiErrorRecoveryState now;
    ImGui::ErrorRecoveryStoreState(&now);
    // All fields are shorts, so the struct has no padding.
    if (memcmp(&now, &g_checkpoint, sizeof(now)) == 0)
        return 0;
    // The framework reports the plugin by name; ImGui's own report would assert and draw an error tooltip in game.
    ImGuiIO& io = ImGui::GetIO();
    const bool assert_ = io.ConfigErrorRecoveryEnableAssert, log = io.ConfigErrorRecoveryEnableDebugLog,
               tooltip = io.ConfigErrorRecoveryEnableTooltip;
    io.ConfigErrorRecoveryEnableAssert = io.ConfigErrorRecoveryEnableDebugLog = io.ConfigErrorRecoveryEnableTooltip = false;
    ImGui::ErrorRecoveryTryToRecoverState(&g_checkpoint);
    io.ConfigErrorRecoveryEnableAssert = assert_;
    io.ConfigErrorRecoveryEnableDebugLog = log;
    io.ConfigErrorRecoveryEnableTooltip = tooltip;
    return 1;
}

ImVec2 V(Vec2 v) { return ImVec2(v.x, v.y); }

// Plugins work in game-window coordinates; with multi-viewport ImGui uses desktop coordinates, offset by the main viewport.
ImVec2 Origin() { return ImGui::GetMainViewport()->Pos; }
ImVec2 P(Vec2 v)
{
    const ImVec2 o = Origin();
    return ImVec2(v.x + o.x, v.y + o.y);
}

// Style colours are linearised on sRGB swapchains (overlay.cpp); plugin colours get the same treatment.
ImVec4 C(Vec4 c)
{
    if (!overlay::StyleLinear())
        return ImVec4(c.x, c.y, c.z, c.w);
    return ImVec4(powf(c.x, 2.2f), powf(c.y, 2.2f), powf(c.z, 2.2f), c.w);
}

bool B(uint8_t v) { return v != 0; }

struct BoolRef {
    uint8_t* p;
    bool v;
    explicit BoolRef(uint8_t* ptr) : p(ptr), v(ptr && *ptr) {}
    bool* get() { return p ? &v : nullptr; }
    ~BoolRef()
    {
        if (p)
            *p = v ? 1 : 0;
    }
};

void Log_(const char* t) { Log("%s", t ? t : ""); }
void* WindowHandle() { return overlay::Hwnd(); }
const char* ClientVersion() { return overlay::ClientVersion(); }
std::wstring g_home;
const wchar_t* HomeDir_()
{
    if (g_home.empty())
        g_home = HomeDir();
    return g_home.c_str();
}
uint8_t MenuOpen() { return overlay::MenuOpen(); }
void SetMenuOpen(uint8_t v) { overlay::SetMenuOpen(B(v)); }
uint8_t DiagnosticsOpen() { return overlay::DiagnosticsOpen(); }
void SetDiagnosticsOpen(uint8_t v) { overlay::SetDiagnosticsOpen(B(v)); }
uint8_t GameFocused() { return GetForegroundWindow() == overlay::Hwnd(); }

// Posted, so it reaches the game whether or not it has focus.
void PostKey(uint32_t vk, uint8_t down)
{
    HWND h = overlay::Hwnd();
    if (!h || vk == 0 || vk > 255)
        return;
    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    LPARAM l = 1 | ((LPARAM)scan << 16);
    if (!down)
        l |= (1LL << 30) | (1LL << 31);
    PostMessageW(h, down ? WM_KEYDOWN : WM_KEYUP, vk, l);
}
double Time() { return ImGui::GetTime(); }

uint8_t Begin(const char* n, uint8_t* open, int32_t f)
{
    BoolRef o(open);
    // HUD windows stay in the game: an OS window outside it cannot be transparent. Panels with a title or resize border may leave.
    const bool hud = (f & (ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMouseInputs)) || (f & ImGuiWindowFlags_NoDecoration) == ImGuiWindowFlags_NoDecoration;
    // A suppressed window kept in the game frees its outside OS window, which would otherwise show empty.
    if ((hud || g_suppress) && (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable))
        ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    // ImGui::Begin always pushes a window, so it is hidden even when collapsed.
    const bool r = ImGui::Begin(n, o.get(), f);
    if (g_suppress)
        ImGui::GetCurrentWindow()->Hidden = true;
    PanelBegan(ImGui::GetCurrentWindow());
    return r;
}
void End()
{
    ImGui::End();
    PanelRun();
}
uint8_t BeginChild(const char* id, Vec2 s, int32_t cf, int32_t wf)
{
    const bool r = ImGui::BeginChild(id, V(s), cf, wf);
    if (g_suppress)
        ImGui::GetCurrentWindow()->Hidden = true;
    return r;
}
void EndChild()
{
    ImGui::EndChild();
    PanelRun();
}
void SetNextWindowPos(Vec2 p, int32_t c) { ImGui::SetNextWindowPos(P(p), c); }
void SetNextWindowSize(Vec2 s, int32_t c) { ImGui::SetNextWindowSize(V(s), c); }
void SetNextWindowSizeConstraints(Vec2 a, Vec2 b) { ImGui::SetNextWindowSizeConstraints(V(a), V(b)); }
void SetNextWindowBgAlpha(float a) { ImGui::SetNextWindowBgAlpha(a); }

void Text(const char* t) { ImGui::TextUnformatted(t); }
void TextColored(Vec4 c, const char* t)
{
    ImGui::PushStyleColor(ImGuiCol_Text, C(c));
    ImGui::TextUnformatted(t);
    ImGui::PopStyleColor();
}
void TextDisabled(const char* t) { ImGui::TextDisabled("%s", t); }
void TextWrapped(const char* t) { ImGui::TextWrapped("%s", t); }
void LabelText(const char* l, const char* t) { ImGui::LabelText(l, "%s", t); }
void BulletText(const char* t) { ImGui::BulletText("%s", t); }
void SetTooltip(const char* t)
{
    if (!g_suppress)
        ImGui::SetTooltip("%s", t);
}

uint8_t Button(const char* l, Vec2 s) { return ImGui::Button(l, V(s)); }
uint8_t SmallButton(const char* l) { return ImGui::SmallButton(l); }
uint8_t Checkbox(const char* l, uint8_t* v)
{
    BoolRef r(v);
    return ImGui::Checkbox(l, r.get());
}
uint8_t RadioButton(const char* l, uint8_t a) { return ImGui::RadioButton(l, B(a)); }
uint8_t Selectable(const char* l, uint8_t sel, int32_t f, Vec2 s) { return ImGui::Selectable(l, B(sel), f, V(s)); }
uint8_t SliderFloat(const char* l, float* v, float a, float b, const char* f) { return ImGui::SliderFloat(l, v, a, b, f ? f : "%.3f"); }
uint8_t SliderInt(const char* l, int32_t* v, int32_t a, int32_t b, const char* f) { return ImGui::SliderInt(l, v, a, b, f ? f : "%d"); }
uint8_t InputInt(const char* l, int32_t* v, int32_t step) { return ImGui::InputInt(l, v, step); }
uint8_t InputFloat(const char* l, float* v, float step, const char* f) { return ImGui::InputFloat(l, v, step, 0.0f, f ? f : "%.3f"); }
uint8_t InputText(const char* l, char* b, int32_t n, int32_t f) { return ImGui::InputText(l, b, (size_t)n, f); }
uint8_t InputTextWithHint(const char* l, const char* h, char* b, int32_t n, int32_t f) { return ImGui::InputTextWithHint(l, h, b, (size_t)n, f); }
uint8_t Combo(const char* l, int32_t* c, const char* items) { return ImGui::Combo(l, c, items); }
void ProgressBar(float f, Vec2 s, const char* o) { ImGui::ProgressBar(f, V(s), o); }
uint8_t CollapsingHeader(const char* l, int32_t f) { return ImGui::CollapsingHeader(l, f); }
uint8_t TreeNode(const char* l) { return ImGui::TreeNode(l); }
void TreePop() { ImGui::TreePop(); }

void Separator() { ImGui::Separator(); }
void SeparatorText(const char* t) { ImGui::SeparatorText(t); }
void SameLine(float o, float s) { ImGui::SameLine(o, s); }
void Spacing() { ImGui::Spacing(); }
void Dummy(Vec2 s) { ImGui::Dummy(V(s)); }
void Indent(float w) { ImGui::Indent(w); }
void Unindent(float w) { ImGui::Unindent(w); }
void BeginGroup() { ImGui::BeginGroup(); }
void EndGroup() { ImGui::EndGroup(); }
Vec2 ContentRegionAvail()
{
    ImVec2 v = ImGui::GetContentRegionAvail();
    return {v.x, v.y};
}
void SetNextItemWidth(float w) { ImGui::SetNextItemWidth(w); }
float FrameHeight() { return ImGui::GetFrameHeight(); }
Vec2 CalcTextSize(const char* t)
{
    ImVec2 v = ImGui::CalcTextSize(t);
    return {v.x, v.y};
}
void AlignTextToFramePadding() { ImGui::AlignTextToFramePadding(); }

uint8_t BeginTabBar(const char* id, int32_t f) { return ImGui::BeginTabBar(id, f); }
void EndTabBar() { ImGui::EndTabBar(); }
uint8_t BeginTabItem(const char* l, uint8_t* open, int32_t f)
{
    BoolRef o(open);
    return ImGui::BeginTabItem(l, o.get(), f);
}
void EndTabItem() { ImGui::EndTabItem(); }
// IM_ASSERT only logs here, so plugin indices and counts are checked before ImGui uses them.
uint8_t BeginTable(const char* id, int32_t c, int32_t f, Vec2 s) { return c >= 1 && c < 512 ? ImGui::BeginTable(id, c, f, V(s)) : 0; }
void EndTable() { ImGui::EndTable(); }
void TableSetupColumn(const char* l, int32_t f, float w) { ImGui::TableSetupColumn(l, f, w); }
void TableHeadersRow() { ImGui::TableHeadersRow(); }
void TableNextRow() { ImGui::TableNextRow(); }
uint8_t TableNextColumn() { return ImGui::TableNextColumn(); }

void PushId(const char* id) { ImGui::PushID(id); }
void PopId() { ImGui::PopID(); }
uint8_t IsItemHovered() { return ImGui::IsItemHovered(); }
uint8_t IsWindowHovered() { return ImGui::IsWindowHovered(); }
// A bad index pushes a harmless entry so the plugin's matching pop stays balanced.
void PushStyleColor(int32_t i, Vec4 c)
{
    if (i >= 0 && i < ImGuiCol_COUNT)
        ImGui::PushStyleColor(i, C(c));
    else
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_Text]);
}
void PopStyleColor(int32_t n) { ImGui::PopStyleColor(n); }
static bool StyleVarIs(int32_t i, uint32_t count)
{
    if (i < 0 || i >= ImGuiStyleVar_COUNT)
        return false;
    const ImGuiStyleVarInfo* info = ImGui::GetStyleVarInfo(i);
    return info->DataType == ImGuiDataType_Float && info->Count == count;
}
void PushStyleVar(int32_t i, float v)
{
    if (StyleVarIs(i, 1))
        ImGui::PushStyleVar(i, v);
    else
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha);
}
void PushStyleVar2(int32_t i, Vec2 v)
{
    if (StyleVarIs(i, 2))
        ImGui::PushStyleVar(i, V(v));
    else
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImGui::GetStyle().WindowPadding);
}
void PopStyleVar(int32_t n) { ImGui::PopStyleVar(n); }
void BeginDisabled(uint8_t d) { ImGui::BeginDisabled(B(d)); }
void EndDisabled() { ImGui::EndDisabled(); }
uint8_t BeginPopupContextItem(const char* id) { return Shown(ImGui::BeginPopupContextItem(id)); }
void OpenPopup(const char* id) { ImGui::OpenPopup(id); }
uint8_t BeginPopup(const char* id) { return Shown(ImGui::BeginPopup(id)); }
uint8_t BeginPopupModal(const char* n, uint8_t* open, int32_t f)
{
    BoolRef o(open);
    return Shown(ImGui::BeginPopupModal(n, o.get(), f));
}
void EndPopup() { ImGui::EndPopup(); }
void CloseCurrentPopup() { ImGui::CloseCurrentPopup(); }

void StyleSetColor(int32_t i, Vec4 c)
{
    if (i >= 0 && i < ImGuiCol_COUNT)
        ImGui::GetStyle().Colors[i] = C(c);
}
void StyleSetParams(const StyleParams* p)
{
    if (!p)
        return;
    ImGuiStyle& s = ImGui::GetStyle();
    s.Alpha = p->alpha < 0.2f ? 0.2f : p->alpha > 1.0f ? 1.0f : p->alpha;
    s.WindowRounding = p->windowRounding;
    s.ChildRounding = p->childRounding;
    s.FrameRounding = p->frameRounding;
    s.PopupRounding = p->popupRounding;
    s.ScrollbarRounding = p->scrollbarRounding;
    s.GrabRounding = p->grabRounding;
    s.TabRounding = p->tabRounding;
    s.WindowBorderSize = p->windowBorderSize;
    s.ChildBorderSize = p->childBorderSize;
    s.PopupBorderSize = p->popupBorderSize;
    s.FrameBorderSize = p->frameBorderSize;
    s.WindowPadding = V(p->windowPadding);
    s.FramePadding = V(p->framePadding);
    s.ItemSpacing = V(p->itemSpacing);
    s.ItemInnerSpacing = V(p->itemInnerSpacing);
    s.WindowTitleAlign = V(p->windowTitleAlign);
    s.FontScaleMain = p->fontScale < 0.6f ? 0.6f : p->fontScale > 2.5f ? 2.5f : p->fontScale;
}
// The foreground layer is the game window's, wherever the calling window sits.
ImDrawList* L(int32_t layer) { return g_suppress ? g_scratch : layer == 1 ? ImGui::GetForegroundDrawList(ImGui::GetMainViewport()) : ImGui::GetWindowDrawList(); }
ImU32 U(Vec4 c) { return ImGui::ColorConvertFloat4ToU32(C(c)); }
void DrawLine(int32_t l, Vec2 a, Vec2 b, Vec4 c, float t) { L(l)->AddLine(P(a), P(b), U(c), t); }
void DrawRect(int32_t l, Vec2 a, Vec2 b, Vec4 c, float r, float t) { L(l)->AddRect(P(a), P(b), U(c), r, t); }
void DrawRectFilled(int32_t l, Vec2 a, Vec2 b, Vec4 c, float r) { L(l)->AddRectFilled(P(a), P(b), U(c), r); }
void DrawRectGradient(int32_t l, Vec2 a, Vec2 b, Vec4 tl, Vec4 tr, Vec4 br, Vec4 bl)
{
    L(l)->AddRectFilledMultiColor(P(a), P(b), U(tl), U(tr), U(br), U(bl));
}
void DrawTriangleFilled(int32_t l, Vec2 a, Vec2 b, Vec2 c, Vec4 col) { L(l)->AddTriangleFilled(P(a), P(b), P(c), U(col)); }
void DrawText(int32_t l, Vec2 p, Vec4 c, const char* t, int32_t font, float size)
{
    ImFont* f = overlay::Font(font);
    L(l)->AddText(f, size > 0 ? size : ImGui::GetFontSize(), P(p), U(c), t ? t : "");
}
Vec2 R(ImVec2 v) { return {v.x, v.y}; }
Vec2 Q(ImVec2 v)
{
    const ImVec2 o = Origin();
    return {v.x - o.x, v.y - o.y};
}
Vec2 WindowPos() { return Q(ImGui::GetWindowPos()); }
Vec2 WindowSize() { return R(ImGui::GetWindowSize()); }
Vec2 CursorScreenPos() { return Q(ImGui::GetCursorScreenPos()); }
void SetCursorScreenPos(Vec2 p) { ImGui::SetCursorScreenPos(P(p)); }
Vec2 ItemRectMin() { return Q(ImGui::GetItemRectMin()); }
Vec2 ItemRectMax() { return Q(ImGui::GetItemRectMax()); }
Vec2 DisplaySize() { return R(ImGui::GetIO().DisplaySize); }
void PushFont(int32_t font, float size) { ImGui::PushFont(overlay::Font(font), size > 0 ? size : 0.0f); }
void PopFont() { ImGui::PopFont(); }
// Colours cross the ABI in sRGB; the style may be linear.
uint8_t ColorEdit4(const char* l, float* rgba, int32_t f)
{
    if (!rgba)
        return 0;
    return ImGui::ColorEdit4(l, rgba, f);
}
uint32_t ToggleKey() { return overlay::ToggleKey(); }
void SetToggleKey(uint32_t vk) { overlay::SetToggleKey(vk); }
uint8_t IsItemClicked() { return ImGui::IsItemClicked(); }
void SetNextWindowFocus() { ImGui::SetNextWindowFocus(); }
uint8_t BeginTooltip() { return Shown(ImGui::BeginTooltip()); }
void EndTooltip() { ImGui::EndTooltip(); }
Vec2 MousePos() { return Q(ImGui::GetMousePos()); }

uint64_t ImageBase() { return memory::ImageBase(); }
uint64_t AbsAddress(uint64_t ida) { return memory::AbsAddress(ida); }
uint64_t ResolveSig(const char* id, const char* pattern) { return memory::Resolve(id, pattern); }
uint32_t ReadMem(uint64_t addr, void* out, uint32_t len) { return memory::Read(addr, out, len); }
uint8_t ProbeMem(uint64_t addr, uint32_t len) { return memory::Probe(addr, len); }
uint8_t RootArm(int32_t slot, uint64_t address) { return memory::Arm(slot, address); }
void RootDisarm(int32_t slot) { memory::Disarm(slot); }
uint8_t RootLatest(int32_t slot, uint64_t* outArgs, uint64_t* outHits) { return memory::Latest(slot, outArgs, outHits); }
void RootMaintain() { memory::Maintain(); }
uint8_t RootMode() { return memory::RootMode(); }
uint8_t RootArmEx(int32_t slot, uint64_t address, uint32_t* reason) { return memory::ArmEx(slot, address, reason); }
uint8_t TextInputActive() { return overlay::TextInput() == 1 ? 1u : 0u; }
static_assert(sizeof(CrtState) == 92 && offsetof(CrtState, controls) == 20 && offsetof(CrtState, picturePos) == 76);
uint8_t CrtState_(CrtState* out, uint32_t size)
{
    if (!out || !size)
        return 0;
    const crt::State s = crt::Get();
    CrtState a{};
    a.available = s.available;
    a.kind = s.kind;
    a.aspect = s.aspect;
    a.imageFilter = s.imageFilter;
    a.crtResolution = s.crtResolution;
    a.thickness = s.thickness;
    a.gain = s.gain;
    a.saturation = s.saturation;
    memcpy(a.controls, s.controls, sizeof(a.controls));
    const ImVec2 d = ImGui::GetIO().DisplaySize;
    crt::Picture(s.aspect, d.x, d.y, &a.picturePos.x, &a.picturePos.y, &a.pictureSize.x, &a.pictureSize.y);
    memcpy(out, &a, size < sizeof(a) ? size : sizeof(a));
    return s.available;
}
static_assert(sizeof(PostFilterParams) == 72 && offsetof(PostFilterParams, preset) == 40 && offsetof(PostFilterParams, overlay) == 60 &&
              offsetof(PostFilterParams, params) == 64);
void PostFilterSet(const PostFilterParams* p, uint32_t size)
{
    PostFilterParams a{};
    if (p)
        memcpy(&a, p, size < sizeof(a) ? size : sizeof(a));
    post::Set({a.kind, a.resolution, a.thickness, a.scanline, a.mask, a.curvature, a.sharpness, a.corners, a.gain, a.saturation, a.area, a.overlay},
              a.preset, a.library, a.params);
}
uint8_t PostFilterStatus() { return post::Status(); }
uint8_t PostFilterMessage(char* out, uint32_t size) { return post::PresetMessage(out, size); }
void UiOwnWindow() { overlay::MarkOwnWindow(); }

static_assert(sizeof(HudRule) == sizeof(hudlayout::Rule) && sizeof(HudGroup) == sizeof(hudlayout::Group) &&
              sizeof(HudSeen) == sizeof(hudlayout::Seen) && sizeof(HudGroup) == 548);
uint8_t HudLayoutSet(const HudGroup* groups, uint32_t count, uint32_t size)
{
    if (size != sizeof(HudGroup))
        return 0;
    return hudlayout::Set(reinterpret_cast<const hudlayout::Group*>(groups), count);
}
static_assert(sizeof(HudInfo) == sizeof(hudlayout::Info));
uint8_t HudLayoutInfo(HudInfo* out, uint32_t size)
{
    if (!out || size != sizeof(HudInfo))
        return 0;
    hudlayout::Info info;
    const ImVec2 d = ImGui::GetIO().DisplaySize;
    hudlayout::GetInfo(info, d.x, d.y);
    memcpy(out, &info, sizeof(info));
    return 1;
}
uint32_t HudLayoutSeenClips(HudSeen* out, uint32_t max)
{
    return hudlayout::SeenClips(reinterpret_cast<hudlayout::Seen*>(out), max);
}

// ImGui's fringe points outward only for clockwise screen order (positive shoelace area with y down).
void DrawPolygon(int32_t l, const Vec2* p, int32_t n, Vec4 col)
{
    if (!p || n < 3 || n > kMaxPolyPoints)
        return;
    float area = 0.0f;
    for (int32_t i = 0, j = n - 1; i < n; j = i++)
        area += p[j].x * p[i].y - p[i].x * p[j].y;
    ImDrawList* d = L(l);
    d->PathClear();
    if (area >= 0.0f)
        for (int32_t i = 0; i < n; i++)
            d->PathLineTo(P(p[i]));
    else
        for (int32_t i = n - 1; i >= 0; i--)
            d->PathLineTo(P(p[i]));
    d->PathFillConvex(U(col));
}
void DrawPolyline(int32_t l, const Vec2* p, int32_t n, Vec4 col, float thickness, uint8_t closed)
{
    if (!p || n < 2 || n > kMaxPolyPoints)
        return;
    ImDrawList* d = L(l);
    d->PathClear();
    for (int32_t i = 0; i < n; i++)
        d->PathLineTo(P(p[i]));
    d->PathStroke(U(col), thickness, closed ? ImDrawFlags_Closed : ImDrawFlags_None);
}

uint32_t TexCreate(uint32_t w, uint32_t h, const void* rgba, uint32_t stride)
{
    return overlay::Dx12Mode() ? textures::dx12::Create(w, h, rgba, stride) : textures::Create(w, h, rgba, stride);
}
uint8_t TexUpdate(uint32_t tex, const void* rgba, uint32_t stride)
{
    return overlay::Dx12Mode() ? textures::dx12::Update(tex, rgba, stride) : textures::Update(tex, rgba, stride);
}
void TexDestroy(uint32_t tex)
{
    if (overlay::Dx12Mode())
        textures::dx12::Destroy(tex);
    else
        textures::Destroy(tex);
}

void DrawImage(int32_t l, uint32_t tex, Vec2 a, Vec2 b, Vec2 uv0, Vec2 uv1, Vec4 tint)
{
    if (const uint64_t id = overlay::Dx12Mode() ? textures::dx12::TexId(tex) : textures::TexId(tex))
        L(l)->AddImage(ImTextureRef((ImTextureID)id), P(a), P(b), V(uv0), V(uv1), U(tint));
}

static_assert(sizeof(TexSwapKey) == sizeof(texswap::Key) && sizeof(TexSwapInfo) == sizeof(texswap::Info) &&
              sizeof(TexSwapShown) == sizeof(texswap::Shown));
int32_t TexSwapState() { return overlay::Dx12Mode() ? texswap::d3d::ApiState() : texswap::Current(); }
// Unavailable in DX12 mode: the hooks were never installed or a fault turned texture swap off; the backend's locks may
// stay taken after a fault, so nothing reaches it.
static bool SwapUnavailable() { return overlay::Dx12Mode() && texswap::d3d::ApiState() == kTexSwapUnavailable; }
uint32_t TexSwapAdd(const TexSwapKey* k, const void* rgba, uint32_t stride, const char* name)
{
    return k && !SwapUnavailable() ? texswap::Add(reinterpret_cast<const texswap::Key*>(k), rgba, k->width, k->height, stride, name) : 0;
}
uint32_t TexSwapAddScaled(const TexSwapKey* k, const void* rgba, uint32_t width, uint32_t height, uint32_t stride, const char* name)
{
    return SwapUnavailable() ? 0 : texswap::Add(reinterpret_cast<const texswap::Key*>(k), rgba, width, height, stride, name);
}
uint8_t TexSwapEnable(uint32_t id, uint8_t on) { return SwapUnavailable() ? 0 : texswap::Enable(id, on); }
uint8_t TexSwapInfo_(uint32_t id, TexSwapInfo* out)
{
    return SwapUnavailable() ? 0 : texswap::GetInfo(id, reinterpret_cast<texswap::Info*>(out));
}

static_assert(sizeof(TexStreamRow2) == sizeof(texswap::core::StreamTexture) &&
              offsetof(TexStreamRow2, artHeight) == offsetof(texswap::core::StreamTexture, artHeight) &&
              offsetof(TexStreamRow2, reserved) == offsetof(texswap::core::StreamTexture, reserved));
uint32_t TexStreamOpen2(const char* path, const TexStreamRow2* rows, uint32_t count, uint32_t maxScale)
{
    if (SwapUnavailable()) {
        Log("texswap: texture pack refused (texture swap is unavailable)");
        return 0;
    }
    return texswap::core::OpenStreamPack(path, reinterpret_cast<const texswap::core::StreamTexture*>(rows), count, maxScale);
}
uint32_t TexStreamOpen(const char* path, const TexStreamRow* rows, uint32_t count, uint32_t maxScale)
{
    // Refused on its count before any row is read.
    static const TexStreamRow2 kNone{};
    if (!rows || !count || count > 20000)
        return TexStreamOpen2(path, rows ? &kNone : nullptr, count, maxScale);
    std::vector<TexStreamRow2> wide;
    try {
        wide.resize(count);
    } catch (...) {
        Log("texswap: texture pack refused (out of memory)");
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i)
        wide[i] = {rows[i].hash, rows[i].offset, rows[i].width, rows[i].height, rows[i].artWidth, rows[i].artHeight, 0, 0};
    return TexStreamOpen2(path, wide.data(), count, maxScale);
}
// Also when swap became unavailable: the pack's file must not stay open for the session.
void TexStreamClose(uint32_t handle) { texswap::core::CloseStreamPack(handle); }
uint8_t TexSwapShown_(uint32_t id, TexSwapShown* out)
{
    if (SwapUnavailable()) {
        if (out)
            *out = TexSwapShown{};
        return 0;
    }
    return texswap::GetShown(id, reinterpret_cast<texswap::Shown*>(out));
}

static_assert(sizeof(TexTextFont) == sizeof(texswap::TextFont) && sizeof(TexTextGlyphs) == sizeof(texswap::TextGlyphSet) &&
              sizeof(TexTextStats) == sizeof(texswap::TextStats));
uint8_t TexTextFont_(const TexTextFont* f)
{
    return f && SwapUnavailable() ? 0 : texswap::SetTextFont(reinterpret_cast<const texswap::TextFont*>(f));
}
uint8_t TexTextGlyphs_(const TexTextGlyphs* g)
{
    return SwapUnavailable() ? 0 : texswap::SetTextGlyphs(reinterpret_cast<const texswap::TextGlyphSet*>(g));
}
uint8_t TexTextMode(uint32_t mode, uint32_t scale) { return mode && SwapUnavailable() ? 0 : texswap::SetTextMode(mode, scale); }
uint8_t TexTextStats_(TexTextStats* out) { return texswap::GetTextStats(reinterpret_cast<texswap::TextStats*>(out)); }

const NativeApi kTable = {
    sizeof(NativeApi), kApiVersion,
    Log_, WindowHandle, ClientVersion, HomeDir_, MenuOpen, SetMenuOpen, DiagnosticsOpen, SetDiagnosticsOpen, GameFocused,
    PostKey, Time,
    Begin, End, BeginChild, EndChild, SetNextWindowPos, SetNextWindowSize, SetNextWindowSizeConstraints, SetNextWindowBgAlpha,
    Text, TextColored, TextDisabled, TextWrapped, LabelText, BulletText, SetTooltip,
    Button, SmallButton, Checkbox, RadioButton, Selectable, SliderFloat, SliderInt, InputInt, InputFloat, InputText,
    InputTextWithHint, Combo, ProgressBar, CollapsingHeader, TreeNode, TreePop,
    Separator, SeparatorText, SameLine, Spacing, Dummy, Indent, Unindent, BeginGroup, EndGroup, ContentRegionAvail,
    SetNextItemWidth, FrameHeight, CalcTextSize, AlignTextToFramePadding,
    BeginTabBar, EndTabBar, BeginTabItem, EndTabItem, BeginTable, EndTable, TableSetupColumn, TableHeadersRow, TableNextRow,
    TableNextColumn,
    PushId, PopId, IsItemHovered, IsWindowHovered, PushStyleColor, PopStyleColor, PushStyleVar, PushStyleVar2, PopStyleVar,
    BeginDisabled, EndDisabled, BeginPopupContextItem, OpenPopup, BeginPopup, BeginPopupModal, EndPopup, CloseCurrentPopup,
    StyleSetColor, StyleSetParams, DrawLine, DrawRect, DrawRectFilled, DrawRectGradient, DrawTriangleFilled, DrawText,
    WindowPos, WindowSize, CursorScreenPos, SetCursorScreenPos, ItemRectMin, ItemRectMax, DisplaySize, PushFont, PopFont,
    ColorEdit4, ToggleKey, SetToggleKey, IsItemClicked, SetNextWindowFocus, BeginTooltip, EndTooltip, MousePos,
    ImageBase, AbsAddress, ResolveSig, ReadMem, ProbeMem, RootArm, RootDisarm, RootLatest, RootMaintain, TextInputActive,
    graphics::Command, graphics::State, UiCheckpoint, UiRecover,
    TexCreate, TexUpdate, TexDestroy, DrawImage,
    DrawPolygon, DrawPolyline,
#ifdef CG_EXT
    reinterpret_cast<void*>(&ext::CallBuffered),
#endif
    TexSwapState, TexSwapAdd, texswap::Remove, TexSwapEnable, TexSwapInfo_,
    TexSwapAddScaled,
    TexSwapShown_,
    TexTextFont_, TexTextGlyphs_, TexTextMode, TexTextStats_,
    memory::CompareExchange,
    graphics::UiHidden, UiSuppress,
    TexStreamOpen, TexStreamClose,
    RootMode, RootArmEx, codewrite::Swap,
    CrtState_, PostFilterSet, PostFilterStatus,
    codewrite::CaveAt, codewrite::CaveWrite,
    TexStreamOpen2,
    PostFilterMessage,
    UiOwnWindow,
    ultrawide::State,
    hudlayout::State, HudLayoutSet, hudlayout::SeenGroups, HudLayoutSeenClips,
    UiPanelsBegin, UiPanelsEnd, UiPanelsSet, UiPanelsSeen,
    HudLayoutInfo,
};

} // namespace

const NativeApi* Table() { return &kTable; }

} // namespace cg::api

#ifdef CG_TEST
// Registry entry points for the headless harness, which has no framework.
extern "C" __declspec(dllexport) uint32_t cg_test_stream_open(const char* path, const cg::api::TexStreamRow* rows, uint32_t count,
                                                              uint32_t maxScale)
{
    return cg::api::TexStreamOpen(path, rows, count, maxScale);
}
extern "C" __declspec(dllexport) uint32_t cg_test_stream_open2(const char* path, const cg::api::TexStreamRow2* rows,
                                                               uint32_t count, uint32_t maxScale)
{
    return cg::api::TexStreamOpen2(path, rows, count, maxScale);
}
extern "C" __declspec(dllexport) void cg_test_stream_close(uint32_t handle) { cg::api::TexStreamClose(handle); }
extern "C" __declspec(dllexport) void cg_test_stream_stats(uint64_t* out) { cg::texswap::core::StreamStats(out); }
extern "C" __declspec(dllexport) void cg_test_stream_decode_stats(uint64_t* out) { cg::texswap::core::StreamDecodeStats(out); }
extern "C" __declspec(dllexport) uint32_t cg_test_texswap_add(const cg::api::TexSwapKey* key, const void* rgba, uint32_t width,
                                                              uint32_t height, const char* name)
{
    return key ? cg::texswap::Add(reinterpret_cast<const cg::texswap::Key*>(key), rgba, width, height, 0, name) : 0;
}
extern "C" __declspec(dllexport) void cg_test_texswap_remove(uint32_t id) { cg::texswap::Remove(id); }
extern "C" __declspec(dllexport) int32_t cg_test_texswap_state() { return cg::api::TexSwapState(); }
extern "C" __declspec(dllexport) uint8_t cg_test_texswap_info(uint32_t id, cg::api::TexSwapInfo* out) { return cg::api::TexSwapInfo_(id, out); }
extern "C" __declspec(dllexport) uint8_t cg_test_texswap_enable(uint32_t id, uint8_t on) { return cg::texswap::Enable(id, on); }
extern "C" __declspec(dllexport) uint8_t cg_test_texswap_shown(uint32_t id, cg::api::TexSwapShown* out)
{
    return cg::texswap::GetShown(id, reinterpret_cast<cg::texswap::Shown*>(out));
}
extern "C" __declspec(dllexport) uint8_t cg_test_text_font(const cg::api::TexTextFont* f)
{
    return cg::texswap::SetTextFont(reinterpret_cast<const cg::texswap::TextFont*>(f));
}
extern "C" __declspec(dllexport) uint8_t cg_test_text_glyphs(const cg::api::TexTextGlyphs* g)
{
    return cg::texswap::SetTextGlyphs(reinterpret_cast<const cg::texswap::TextGlyphSet*>(g));
}
extern "C" __declspec(dllexport) uint8_t cg_test_text_mode(uint32_t mode, uint32_t scale) { return cg::texswap::SetTextMode(mode, scale); }
extern "C" __declspec(dllexport) uint8_t cg_test_text_stats(cg::api::TexTextStats* out)
{
    return cg::texswap::GetTextStats(reinterpret_cast<cg::texswap::TextStats*>(out));
}
extern "C" __declspec(dllexport) void cg_test_text_internals(uint64_t out[12]) { cg::texswap::TextInternals(out); }
extern "C" __declspec(dllexport) uint8_t cg_test_dx12_remove_device() { return cg::texswap::d3d::TestRemoveDevice(); }
extern "C" __declspec(dllexport) uint8_t cg_test_dx12_block_queue() { return cg::texswap::d3d::TestBlockQueue(); }
extern "C" __declspec(dllexport) uint8_t cg_test_dx12_unblock_queue() { return cg::texswap::d3d::TestUnblockQueue(); }
extern "C" __declspec(dllexport) uint8_t cg_test_root_mode() { return cg::memory::RootMode(); }
extern "C" __declspec(dllexport) uint8_t cg_test_root_arm(int32_t slot, uint64_t address, uint32_t* reason)
{
    return cg::memory::ArmEx(slot, address, reason);
}
extern "C" __declspec(dllexport) uint8_t cg_test_root_latest(int32_t slot, uint64_t* args, uint64_t* hits)
{
    return cg::memory::Latest(slot, args, hits);
}
extern "C" __declspec(dllexport) void cg_test_root_disarm(int32_t slot) { cg::memory::Disarm(slot); }
extern "C" __declspec(dllexport) uint8_t cg_test_code_swap(uint64_t address, uint32_t len, const uint8_t* from, const uint8_t* to,
                                                           uint8_t restore)
{
    return cg::codewrite::Swap(address, len, from, to, restore);
}
#endif
