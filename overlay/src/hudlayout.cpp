#include "hudlayout.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include "crt.h"
#include "log.h"
#include "renderer.h"
#include "ultrawide.h"

namespace cg::hudlayout {
namespace {

// p -> p * scale + (x, y), in HUD target units.
struct Transform {
    float scale = 1, x = 0, y = 0;
    bool hidden = false;
    bool Identity() const { return !hidden && scale == 1 && x == 0 && y == 0; }
    bool operator==(const Transform& o) const { return scale == o.scale && x == o.x && y == o.y && hidden == o.hidden; }
};

struct Layout {
    uint32_t count = 0;
    // Any group that is moved, scaled or hidden.
    bool active = false;
    bool interactive = false;
    Group groups[kMaxGroups];
    bool moved[kMaxGroups];
};

// Readers take a snapshot pointer and use it for one call; a writer fills the next slot. A reader would have to stay
// inside one call across seven layout changes to see a slot rewritten.
constexpr uint32_t kSlots = 8;
Layout g_layouts[kSlots];
std::atomic<const Layout*> g_layout{&g_layouts[0]};
uint32_t g_nextSlot = 1;
std::mutex g_writeLock;

std::atomic<bool> g_hooks{false};

// GetTickCount64 of the last scissor each group matched, and the ultrawide side it was drawn on.
std::atomic<uint64_t> g_groupSeen[kMaxGroups];
std::atomic<int8_t> g_groupSide[kMaxGroups];

// Clip discovery runs while a plugin asked for the list in the last few seconds.
std::atomic<uint64_t> g_discoverUntil{0};
struct SeenEntry {
    Seen seen;
    uint64_t last;
};
std::mutex g_seenLock;
SeenEntry g_seen[kMaxSeen];
uint32_t g_seenCount = 0;

// Where ultrawide draws a group before it is moved: x * k, plus hudOffset for the centre and twice that for the right.
struct Wide {
    bool on = false;
    float k = 1;
    double hudOffset = 0;
};

float StockLeft(const Group& g, int side, const Wide& w)
{
    return w.on ? float(g.left * double(w.k) + w.hudOffset * (1 + side)) : float(g.left);
}
float StockRight(const Group& g, int side, const Wide& w)
{
    return w.on ? float(g.right * double(w.k) + w.hudOffset * (1 + side)) : float(g.right);
}

Transform MakeTransform(const Group& g, int side, const Wide& w)
{
    Transform t;
    t.hidden = (g.flags & kHidden) != 0;
    t.scale = g.scale;
    t.x = StockLeft(g, side, w) * (1 - g.scale) + g.offsetX;
    t.y = float(g.top) * (1 - g.scale) + g.offsetY;
    return t;
}

bool Matches(const Rule& r, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    return left >= r.minLeft && left <= r.maxLeft && top >= r.minTop && top <= r.maxTop && right >= r.minRight &&
           right <= r.maxRight && bottom >= r.minBottom && bottom <= r.maxBottom;
}

int FindGroup(const Layout& l, int32_t left, int32_t top, int32_t right, int32_t bottom)
{
    for (uint32_t i = 0; i < l.count; ++i) {
        const Group& g = l.groups[i];
        for (uint32_t r = 0; r < g.ruleCount; ++r)
            if (Matches(g.rules[r], left, top, right, bottom))
                return int(i);
    }
    return -1;
}

Viewport Apply(const Viewport& v, const Transform& t)
{
    return {v.x * t.scale + t.x, v.y * t.scale + t.y, v.width * t.scale, v.height * t.scale, v.minDepth, v.maxDepth};
}

void ApplyRect(const Transform& t, float left, float top, float right, float bottom, ScissorOut& out)
{
    out.remap = true;
    if (t.hidden) {
        out.left = out.top = out.right = out.bottom = 0;
        return;
    }
    out.left = std::max(0, int32_t(std::floor(left * t.scale + t.x)));
    out.top = std::max(0, int32_t(std::floor(top * t.scale + t.y)));
    out.right = std::max(out.left, int32_t(std::ceil(right * t.scale + t.x)));
    out.bottom = std::max(out.top, int32_t(std::ceil(bottom * t.scale + t.y)));
}

struct Track {
    const void* list = nullptr;
    bool hud = false;
    bool haveGame = false;
    Viewport game{};
    // The transform the viewport set last was made with; Identity when it is the game's (or ultrawide's) own.
    Transform applied;
    // Ultrawide: the viewport X the applied transform was made from.
    float wideX = 0;
};
// A command buffer or list records on one thread at a time.
thread_local Track t_track[4];
thread_local unsigned t_next;

Track* FindTrack(const void* list)
{
    for (Track& t : t_track)
        if (t.list == list)
            return &t;
    return nullptr;
}

Track& TrackFor(const void* list)
{
    if (Track* t = FindTrack(list))
        return *t;
    Track& t = t_track[t_next++ & 3];
    t = Track{};
    t.list = list;
    return t;
}

bool Discovering() { return GetTickCount64() < g_discoverUntil.load(std::memory_order_relaxed); }

void Record(int32_t left, int32_t top, int32_t right, int32_t bottom, int group)
{
    const uint64_t now = GetTickCount64();
    std::lock_guard lock(g_seenLock);
    for (uint32_t i = 0; i < g_seenCount; ++i) {
        Seen& s = g_seen[i].seen;
        if (s.left == left && s.top == top && s.right == right && s.bottom == bottom) {
            ++s.hits;
            s.group = group;
            g_seen[i].last = now;
            return;
        }
    }
    uint32_t slot = g_seenCount;
    if (slot == kMaxSeen) {
        slot = 0;
        for (uint32_t i = 1; i < kMaxSeen; ++i)
            if (g_seen[i].last < g_seen[slot].last)
                slot = i;
    } else {
        ++g_seenCount;
    }
    g_seen[slot] = {{left, top, right, bottom, 1, group}, now};
}

bool Valid(const Group& g)
{
    if (!(g.scale >= 0.25f && g.scale <= 4.0f) || !std::isfinite(g.offsetX) || !std::isfinite(g.offsetY) ||
        std::fabs(g.offsetX) > 2 * kHudWidth || std::fabs(g.offsetY) > 2 * kHudHeight)
        return false;
    if (g.ruleCount == 0 || g.ruleCount > kMaxRules || g.right <= g.left || g.bottom <= g.top)
        return false;
    return true;
}

ultrawide::Backend ActiveBackend() { return renderer::Active() == renderer::Dx12 ? ultrawide::Dx : ultrawide::Vk; }

Wide WideNow()
{
    Wide w;
    if (ultrawide::Enabled())
        w.on = ultrawide::HudGeometry(ActiveBackend(), w.k, w.hudOffset);
    return w;
}

// The HUD target's place in a window of this client size: the whole window under ultrawide, else the game's picture.
void Area(const Wide& w, float width, float height, float& x, float& y, float& aw, float& ah)
{
    if (w.on) {
        x = y = 0;
        aw = width;
        ah = height;
        return;
    }
    const crt::State c = crt::Get();
    crt::Picture(c.available ? c.aspect : 0xFF, width, height, &x, &y, &aw, &ah);
}

} // namespace

bool Enabled()
{
    static const bool enabled = [] {
        const std::wstring ini = HomeDir() + L"\\overlay.ini";
        const bool on = GetPrivateProfileIntW(L"hudlayout", L"enabled", 1, ini.c_str()) == 1;
        if (!on)
            Log("hudlayout: off in overlay.ini");
        return on;
    }();
    return enabled;
}

uint8_t State()
{
    if (!Enabled())
        return 0;
    return g_hooks.load(std::memory_order_relaxed) ? 1 : 3;
}

void HooksInstalled()
{
    if (!g_hooks.exchange(true))
        Log("hudlayout: HUD hooks installed");
}

bool Set(const Group* groups, uint32_t count)
{
    if (!Enabled() || count > kMaxGroups || (count && !groups))
        return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!Valid(groups[i]))
            return false;
    std::lock_guard lock(g_writeLock);
    Layout& l = g_layouts[g_nextSlot];
    g_nextSlot = (g_nextSlot + 1) % kSlots;
    l.count = count;
    l.active = false;
    l.interactive = false;
    for (uint32_t i = 0; i < count; ++i) {
        const Group& g = groups[i];
        l.groups[i] = g;
        l.moved[i] = (g.flags & kHidden) || g.scale != 1 || g.offsetX != 0 || g.offsetY != 0;
        l.active |= l.moved[i];
        l.interactive |= l.moved[i] && !(g.flags & kHidden) && (g.flags & kInteractive);
    }
    g_layout.store(&l, std::memory_order_release);
    return true;
}

uint32_t SeenGroups()
{
    const uint64_t now = GetTickCount64();
    uint32_t bits = 0;
    for (uint32_t i = 0; i < kMaxGroups; ++i) {
        const uint64_t at = g_groupSeen[i].load(std::memory_order_relaxed);
        if (at && now - at < 500)
            bits |= 1u << i;
    }
    return bits;
}

uint32_t SeenClips(Seen* out, uint32_t max)
{
    const uint64_t now = GetTickCount64();
    g_discoverUntil.store(now + 3000, std::memory_order_relaxed);
    SeenEntry copy[kMaxSeen];
    uint32_t n = 0;
    {
        std::lock_guard lock(g_seenLock);
        for (uint32_t i = 0; i < g_seenCount; ++i)
            if (now - g_seen[i].last < 1000)
                copy[n++] = g_seen[i];
    }
    std::sort(copy, copy + n, [](const SeenEntry& a, const SeenEntry& b) { return a.seen.hits > b.seen.hits; });
    n = std::min(n, max);
    for (uint32_t i = 0; i < n && out; ++i)
        out[i] = copy[i].seen;
    return out ? n : 0;
}

void Reset(const void* list)
{
    if (Track* t = FindTrack(list))
        t->list = nullptr;
}

bool OnViewport(const void* list, const Viewport& game, bool hudViewport, Viewport& out)
{
    const Layout* l = g_layout.load(std::memory_order_acquire);
    if (!l->active && !Discovering()) {
        Reset(list);
        return false;
    }
    Track& t = TrackFor(list);
    t.hud = hudViewport;
    t.haveGame = true;
    t.game = game;
    if (t.applied.Identity())
        return false;
    out = Apply(game, t.applied);
    return true;
}

bool OnScissor(const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom, ScissorOut& out)
{
    out = {};
    const Layout* l = g_layout.load(std::memory_order_acquire);
    const bool discovering = Discovering();
    // With groups set but none moved, only which groups are drawn is noted, for the editor.
    if (!l->count && !discovering)
        return false;
    Track* t = FindTrack(list);
    const int group = FindGroup(*l, left, top, right, bottom);
    if (group >= 0) {
        g_groupSeen[group].store(GetTickCount64(), std::memory_order_relaxed);
        g_groupSide[group].store(0, std::memory_order_relaxed);
    }
    if (discovering && t && t->hud)
        Record(left, top, right, bottom, group);
    if (!t || !t->haveGame)
        return false;
    const Transform want = group >= 0 && l->moved[group] ? MakeTransform(l->groups[group], 0, Wide{}) : Transform{};
    if (!(want == t->applied)) {
        out.setViewport = true;
        out.viewport = want.Identity() ? t->game : Apply(t->game, want);
        t->applied = want;
    }
    if (!want.Identity())
        ApplyRect(want, float(left), float(top), float(right), float(bottom), out);
    return out.setViewport || out.remap;
}

bool OnUltrawideScissor(int backend, const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom,
                        const UltrawideIn& uw, float baseY, float baseHeight, ScissorOut& out)
{
    out = {};
    const Layout* l = g_layout.load(std::memory_order_acquire);
    const bool discovering = Discovering();
    if (!l->count && !discovering)
        return false;
    int side = 0;
    if (!ultrawide::HudSide(list, side))
        return false;
    const int group = FindGroup(*l, left, top, right, bottom);
    if (group >= 0) {
        g_groupSeen[group].store(GetTickCount64(), std::memory_order_relaxed);
        g_groupSide[group].store(int8_t(side), std::memory_order_relaxed);
    }
    if (discovering)
        Record(left, top, right, bottom, group);
    Wide w;
    w.on = ultrawide::HudGeometry(ultrawide::Backend(backend), w.k, w.hudOffset);
    if (!w.on)
        return false;
    Track& t = TrackFor(list);
    const float wideX = float(side * w.hudOffset);
    const Transform want = group >= 0 && l->moved[group] ? MakeTransform(l->groups[group], side, w) : Transform{};
    // ultrawide sets its own viewport when the side changes; ours replaces it while a moved group is drawn.
    if (!(want == t.applied) || (!want.Identity() && (wideX != t.wideX || uw.setViewport))) {
        const Viewport base{wideX, baseY, float(kHudWidth), baseHeight, 0, 1};
        out.setViewport = true;
        out.viewport = want.Identity() ? base : Apply(base, want);
        t.applied = want;
        t.wideX = wideX;
    }
    if (!want.Identity()) {
        const float l0 = uw.remap ? float(uw.left) : float(left);
        const float r0 = uw.remap ? float(uw.right) : float(right);
        ApplyRect(want, l0, float(top), r0, float(bottom), out);
    }
    return out.setViewport || out.remap;
}

void UltrawideViewportSet(const void* list)
{
    // The game set its viewport: whatever this list had applied is gone.
    if (Track* t = FindTrack(list)) {
        t->applied = Transform{};
        t->wideX = 0;
    }
}

void GetInfo(Info& out, float displayWidth, float displayHeight)
{
    out = {};
    const Wide w = WideNow();
    out.ultrawide = w.on;
    Area(w, displayWidth, displayHeight, out.areaX, out.areaY, out.areaWidth, out.areaHeight);
    const Layout* l = g_layout.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < l->count; ++i) {
        const Group& g = l->groups[i];
        const int side = g_groupSide[i].load(std::memory_order_relaxed);
        out.stock[i][0] = StockLeft(g, side, w);
        out.stock[i][1] = float(g.top);
        out.stock[i][2] = StockRight(g, side, w);
        out.stock[i][3] = float(g.bottom);
    }
}

bool RouteMouse(HWND window, UINT message, WPARAM wParam, LPARAM& position, LPARAM& moveTo)
{
    // Window thread only. A press inside a moved group keeps going to that group until every button is up.
    static bool dragging = false;
    static Transform drag;
    const bool wheel = message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
    const bool down = message == WM_LBUTTONDOWN || message == WM_LBUTTONDBLCLK || message == WM_RBUTTONDOWN ||
                      message == WM_RBUTTONDBLCLK || message == WM_MBUTTONDOWN || message == WM_MBUTTONDBLCLK;
    const bool up = message == WM_LBUTTONUP || message == WM_RBUTTONUP || message == WM_MBUTTONUP;
    if (!wheel && !down && !up && message != WM_MOUSEMOVE)
        return false;
    if (!Enabled())
        return false;
    const Layout* l = g_layout.load(std::memory_order_acquire);
    constexpr WPARAM kButtons = MK_LBUTTON | MK_RBUTTON | MK_MBUTTON;
    const WPARAM keys = wheel ? GET_KEYSTATE_WPARAM(wParam) : wParam;
    if (dragging && !(keys & kButtons) && !down)
        dragging = false;
    if (!l->interactive && !dragging)
        return false;
    RECT client{};
    if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
        return false;
    const Wide w = WideNow();
    float px, py, pw, ph;
    Area(w, float(client.right), float(client.bottom), px, py, pw, ph);
    if (pw <= 0 || ph <= 0)
        return false;
    POINT p{static_cast<short>(LOWORD(position)), static_cast<short>(HIWORD(position))};
    if (wheel && !ScreenToClient(window, &p))
        return false;
    const float hx = (float(p.x) - px) * kHudWidth / pw;
    const float hy = (float(p.y) - py) * kHudHeight / ph;
    Transform use;
    bool hit = false;
    if (dragging) {
        use = drag;
        hit = true;
    } else {
        for (uint32_t i = l->count; i-- > 0;) {
            const Group& g = l->groups[i];
            if (!(g.flags & kInteractive) || !l->moved[i] || (g.flags & kHidden))
                continue;
            const int side = g_groupSide[i].load(std::memory_order_relaxed);
            const Transform t = MakeTransform(g, side, w);
            const float left = StockLeft(g, side, w), right = StockRight(g, side, w);
            if (hx >= left * t.scale + t.x && hx < right * t.scale + t.x && hy >= g.top * t.scale + t.y &&
                hy < g.bottom * t.scale + t.y) {
                use = t;
                hit = true;
                break;
            }
        }
    }
    if (!hit)
        return false;
    if (down) {
        dragging = true;
        drag = use;
    }
    if (up && !((keys & kButtons) & ~(message == WM_LBUTTONUP ? MK_LBUTTON : message == WM_RBUTTONUP ? MK_RBUTTON : MK_MBUTTON)))
        dragging = false;
    const float ux = (hx - use.x) / use.scale, uy = (hy - use.y) / use.scale;
    POINT moved{LONG(std::lround(px + ux * pw / kHudWidth)), LONG(std::lround(py + uy * ph / kHudHeight))};
    moveTo = MAKELPARAM(moved.x, moved.y);
    if (wheel) {
        if (!ClientToScreen(window, &moved))
            return false;
        position = MAKELPARAM(moved.x, moved.y);
    } else {
        position = moveTo;
    }
    return true;
}

} // namespace cg::hudlayout
