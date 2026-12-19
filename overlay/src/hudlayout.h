#pragma once
#include <cstdint>
#include <windows.h>

// HUD layout: moves and scales groups of the game's HUD. The client draws its HUD into a 4096x3584 target and clips
// each part of it (chat, minimap, party status, prompts, ...) with its own scissor rect. A group is a set of rules that
// match those rects; while a scissor of a moved group is set, the viewport and the scissor are moved and scaled
// together, so everything that group draws lands in its new place. Nothing in the game's memory is changed.
//
// On unless overlay.ini [hudlayout] enabled=0, read once at start. With ultrawide armed, groups move from where
// ultrawide puts them: the HUD target then spans the whole window and ultrawide's own moves come first.
namespace cg::hudlayout {

constexpr uint32_t kMaxGroups = 24;
constexpr uint32_t kMaxRules = 16;
constexpr uint32_t kMaxSeen = 96;
constexpr int32_t kHudWidth = 4096, kHudHeight = 3584;

// A scissor rect matches when each edge lies in its [min, max] (HUD units, right and bottom exclusive edges).
struct Rule {
    int32_t minLeft, maxLeft, minTop, maxTop, minRight, maxRight, minBottom, maxBottom;
};

enum GroupFlags : uint32_t {
    // Mouse input inside the moved group goes to where the game still thinks it is.
    kInteractive = 1u << 0,
    // Not drawn at all.
    kHidden = 1u << 1,
};

// Mirrors api::HudGroup. A HUD point p of the group lands at anchor + (p - anchor) * scale + offset, where anchor is the
// top-left of its bounds (left, top, right, bottom in HUD units). The bounds are also where mouse input is caught.
struct Group {
    float offsetX, offsetY, scale;
    uint32_t flags;
    int32_t left, top, right, bottom;
    uint32_t ruleCount;
    Rule rules[kMaxRules];
};

// Mirrors api::HudSeen: a HUD scissor rect drawn recently, how often, and the group it matched (-1 none).
struct Seen {
    int32_t left, top, right, bottom;
    uint32_t hits;
    int32_t group;
};

bool Enabled();

// 0 off in overlay.ini, 1 ready, 3 the renderer's hooks are not installed yet.
uint8_t State();

// Any thread. Replaces the whole layout; count 0 clears it. False when refused (bad input or not State 1).
bool Set(const Group* groups, uint32_t count);

// Groups seen drawn in the last half second, one bit each.
uint32_t SeenGroups();
// Any thread. Copies up to max recently drawn HUD clips, most drawn first; returns how many.
uint32_t SeenClips(Seen* out, uint32_t max);

// Renderers call these from their hooks.
void HooksInstalled();
// Recording thread; list is a VkCommandBuffer or ID3D12GraphicsCommandList.
void Reset(const void* list);

struct Viewport {
    float x, y, width, height, minDepth, maxDepth;
};

// The game sets viewport 0. Returns true when out should be set instead of the game's viewport.
bool OnViewport(const void* list, const Viewport& game, bool hudViewport, Viewport& out);

struct ScissorOut {
    bool setViewport;
    Viewport viewport;
    bool remap;
    int32_t left, top, right, bottom;
};
// The game sets scissor 0. Returns false when the call goes through unchanged.
bool OnScissor(const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom, ScissorOut& out);

// Ultrawide armed: the game set scissor 0 on a HUD list and ultrawide answered with uw (its viewport base is
// {viewportX, baseY, 4096, baseHeight}). Returns false when ultrawide's answer stands as it is.
struct UltrawideIn {
    bool setViewport;
    bool remap;
    int32_t left, right;
};
// Ultrawide armed: the game set a viewport on list.
void UltrawideViewportSet(const void* list);
bool OnUltrawideScissor(int backend, const void* list, int32_t left, int32_t top, int32_t right, int32_t bottom,
                        const UltrawideIn& uw, float baseY, float baseHeight, ScissorOut& out);

// Render thread, for the editor: where the HUD target lies in the window (client pixels) and each group's place in
// the stock HUD in HUD target units (with ultrawide, after its moves).
struct Info {
    uint8_t ultrawide;
    uint8_t reserved[3];
    float areaX, areaY, areaWidth, areaHeight;
    float stock[kMaxGroups][4];
};
void GetInfo(Info& out, float displayWidth, float displayHeight);

// Window thread. Moves mouse input inside a moved interactive group to where the game drew it. Same contract as
// ultrawide::RouteChatMouse.
bool RouteMouse(HWND window, UINT message, WPARAM wParam, LPARAM& position, LPARAM& moveTo);

} // namespace cg::hudlayout
