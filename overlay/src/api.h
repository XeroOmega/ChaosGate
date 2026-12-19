#pragma once
#include <cstdint>

// Stable C ABI between the overlay and ChaosGate.Framework. Append only; bump kApiVersion on any change.
// Strings are NUL-terminated UTF-8. bool is uint8_t. Colours are RGBA floats in sRGB.
namespace cg::api {

#ifdef CG_EXT
constexpr uint32_t kApiVersion = 33;
#else
constexpr uint32_t kApiVersion = 32;
#endif

constexpr int32_t kMaxPolyPoints = 1024;
constexpr int32_t kTexSwapUnavailable = -1;

struct Vec2 { float x, y; };

// Mirrors texswap::Key, texswap::Info and texswap::Shown.
struct TexSwapKey { uint32_t width, height, format, match; uint64_t hash; };
struct TexSwapInfo { uint64_t hits; uint32_t enabled, lastFormat; };
struct TexSwapShown { uint32_t scale, loaded, pending, flags; };
// A straight-alpha RGBA8 slice of artWidth x artHeight at offset in the pack file.
struct TexStreamRow { uint64_t hash, offset; uint32_t width, height, artWidth, artHeight; };
// Mirrors texswap::core::StreamTexture. format 0 RGBA8, 1 BC1, 2 BC3; BC art is whole 4x4 blocks at an offset aligned to
// the block size (8 or 16 bytes). reserved is 0.
struct TexStreamRow2 { uint64_t hash, offset; uint32_t width, height, artWidth, artHeight, format, reserved; };
// Mirror texswap::TextFont, TextGlyphSet and TextStats.
struct TexTextFont {
    uint32_t size; uint32_t palette[16]; uint32_t halfCount, fullCount; const uint8_t* half; const uint8_t* full; uint64_t halfLen, fullLen;
};
struct TexTextGlyphs { uint32_t size; uint32_t scale; uint32_t ramp[256]; const uint8_t* half; const uint8_t* full; uint64_t halfLen, fullLen; };
struct TexTextStats {
    uint32_t size, mode, scale, glyphScale;
    uint32_t fontLoaded, alive, hdKb, reserved;
    uint64_t seen, text, notText, promoted, shared, vanilla, glyphs, unknown, rewrites, freed, slowestUs;
};
struct Vec4 { float x, y, z, w; };
// Mirrors crt::State plus the picture rect in game-window coordinates. kind 0 off, 1 Basic scanlines, 2 CRT Royale,
// 3 CRT Lottes Fast; aspect 0 4:3, 1 16:9, 2 stretch; imageFilter as stored (0 off, 3 read as FXAA); controls in settings.xml order.
struct CrtState {
    uint8_t available, kind, aspect, imageFilter;
    uint32_t crtResolution;
    float thickness, gain, saturation;
    float controls[14];
    Vec2 picturePos, pictureSize;
};
// Mirrors post::Params. kind 0 off, 1 scanlines, 2 CRT Lottes Fast, 3 a .slangp preset; resolution 0 512x448,
// 1 1024x896, 2 the picture's own size. A 40-byte struct (API level 17) stops after saturation. For kind 3: the preset's
// path, the librashader folder (required) and parameter overrides "name=value;..." (UTF-8, copied during
// the call), and the area it draws: 0 the picture, 1 the whole window. overlay (every kind): 0 draws the filter before
// the overlay's windows, over the game's picture only; 1 after them, over both.
struct PostFilterParams {
    uint32_t kind, resolution;
    float thickness, scanline, mask, curvature, sharpness, corners, gain, saturation;
    const char* preset;
    const char* library;
    uint32_t area, overlay;
    const char* params;
};

// Mirror hudlayout::Rule, hudlayout::Group and hudlayout::Seen (HUD units of the client's 4096x3584 HUD target).
struct HudRule { int32_t minLeft, maxLeft, minTop, maxTop, minRight, maxRight, minBottom, maxBottom; };
struct HudGroup {
    float offsetX, offsetY, scale;
    uint32_t flags;
    int32_t left, top, right, bottom;
    uint32_t ruleCount;
    HudRule rules[16];
};
struct HudSeen { int32_t left, top, right, bottom; uint32_t hits; int32_t group; };

// Panel layout: a plugin window (or a plugin's foreground drawing, window "#overlay") is keyed "<plugin>/<window>".
struct UiPanelMove { char key[128]; float offsetX, offsetY, scale; uint32_t flags; };
// A panel drawn in the last frame, at the place its plugin drew it (game-window coordinates): the bounds of what it
// drew, and the point it scales around (its window's top-left).
struct UiPanel { char key[128]; Vec2 pos, size, anchor; };
// Mirrors hudlayout::Info.
struct HudInfo { uint8_t ultrawide, reserved[3]; float areaX, areaY, areaWidth, areaHeight; float stock[24][4]; };

struct StyleParams {
    float alpha, windowRounding, childRounding, frameRounding, popupRounding, scrollbarRounding, grabRounding, tabRounding;
    float windowBorderSize, childBorderSize, popupBorderSize, frameBorderSize;
    Vec2 windowPadding, framePadding, itemSpacing, itemInnerSpacing, windowTitleAlign;
    float fontScale;
};

struct NativeApi {
    uint32_t size;
    uint32_t version;

    // Host
    void (*log)(const char* text);
    void* (*windowHandle)();
    const char* (*clientVersion)();
    const wchar_t* (*homeDir)();
    uint8_t (*menuOpen)();
    void (*setMenuOpen)(uint8_t open);
    uint8_t (*diagnosticsOpen)();
    void (*setDiagnosticsOpen)(uint8_t open);
    uint8_t (*gameFocused)();
    void (*postKey)(uint32_t vk, uint8_t down);
    double (*time)();

    // Windows
    uint8_t (*begin)(const char* name, uint8_t* open, int32_t flags);
    void (*end)();
    uint8_t (*beginChild)(const char* id, Vec2 size, int32_t childFlags, int32_t windowFlags);
    void (*endChild)();
    void (*setNextWindowPos)(Vec2 pos, int32_t cond);
    void (*setNextWindowSize)(Vec2 size, int32_t cond);
    void (*setNextWindowSizeConstraints)(Vec2 min, Vec2 max);
    void (*setNextWindowBgAlpha)(float alpha);

    // Text
    void (*text)(const char* text);
    void (*textColored)(Vec4 color, const char* text);
    void (*textDisabled)(const char* text);
    void (*textWrapped)(const char* text);
    void (*labelText)(const char* label, const char* text);
    void (*bulletText)(const char* text);
    void (*setTooltip)(const char* text);

    // Widgets
    uint8_t (*button)(const char* label, Vec2 size);
    uint8_t (*smallButton)(const char* label);
    uint8_t (*checkbox)(const char* label, uint8_t* value);
    uint8_t (*radioButton)(const char* label, uint8_t active);
    uint8_t (*selectable)(const char* label, uint8_t selected, int32_t flags, Vec2 size);
    uint8_t (*sliderFloat)(const char* label, float* value, float min, float max, const char* format);
    uint8_t (*sliderInt)(const char* label, int32_t* value, int32_t min, int32_t max, const char* format);
    uint8_t (*inputInt)(const char* label, int32_t* value, int32_t step);
    uint8_t (*inputFloat)(const char* label, float* value, float step, const char* format);
    uint8_t (*inputText)(const char* label, char* buffer, int32_t bufferSize, int32_t flags);
    uint8_t (*inputTextWithHint)(const char* label, const char* hint, char* buffer, int32_t bufferSize, int32_t flags);
    uint8_t (*combo)(const char* label, int32_t* current, const char* itemsZeroSeparated);
    void (*progressBar)(float fraction, Vec2 size, const char* overlay);
    uint8_t (*collapsingHeader)(const char* label, int32_t flags);
    uint8_t (*treeNode)(const char* label);
    void (*treePop)();

    // Layout
    void (*separator)();
    void (*separatorText)(const char* text);
    void (*sameLine)(float offset, float spacing);
    void (*spacing)();
    void (*dummy)(Vec2 size);
    void (*indent)(float width);
    void (*unindent)(float width);
    void (*beginGroup)();
    void (*endGroup)();
    Vec2 (*contentRegionAvail)();
    void (*setNextItemWidth)(float width);
    float (*frameHeight)();
    Vec2 (*calcTextSize)(const char* text);
    void (*alignTextToFramePadding)();

    // Tabs and tables
    uint8_t (*beginTabBar)(const char* id, int32_t flags);
    void (*endTabBar)();
    uint8_t (*beginTabItem)(const char* label, uint8_t* open, int32_t flags);
    void (*endTabItem)();
    uint8_t (*beginTable)(const char* id, int32_t columns, int32_t flags, Vec2 outerSize);
    void (*endTable)();
    void (*tableSetupColumn)(const char* label, int32_t flags, float width);
    void (*tableHeadersRow)();
    void (*tableNextRow)();
    uint8_t (*tableNextColumn)();

    // State and style
    void (*pushId)(const char* id);
    void (*popId)();
    uint8_t (*isItemHovered)();
    uint8_t (*isWindowHovered)();
    void (*pushStyleColor)(int32_t idx, Vec4 color);
    void (*popStyleColor)(int32_t count);
    void (*pushStyleVar)(int32_t idx, float value);
    void (*pushStyleVar2)(int32_t idx, Vec2 value);
    void (*popStyleVar)(int32_t count);
    void (*beginDisabled)(uint8_t disabled);
    void (*endDisabled)();
    uint8_t (*beginPopupContextItem)(const char* id);
    void (*openPopup)(const char* id);
    uint8_t (*beginPopup)(const char* id);
    uint8_t (*beginPopupModal)(const char* name, uint8_t* open, int32_t flags);
    void (*endPopup)();
    void (*closeCurrentPopup)();

    // v2: style, drawing, fonts, keys. layer 0 = current window, 1 = foreground. font 0 body, 1 display, 2 mono.
    void (*styleSetColor)(int32_t idx, Vec4 c);
    void (*styleSetParams)(const StyleParams* p);
    void (*drawLine)(int32_t layer, Vec2 a, Vec2 b, Vec4 c, float thickness);
    void (*drawRect)(int32_t layer, Vec2 a, Vec2 b, Vec4 c, float rounding, float thickness);
    void (*drawRectFilled)(int32_t layer, Vec2 a, Vec2 b, Vec4 c, float rounding);
    void (*drawRectGradient)(int32_t layer, Vec2 a, Vec2 b, Vec4 tl, Vec4 tr, Vec4 br, Vec4 bl);
    void (*drawTriangleFilled)(int32_t layer, Vec2 a, Vec2 b, Vec2 c, Vec4 col);
    void (*drawText)(int32_t layer, Vec2 p, Vec4 c, const char* t, int32_t font, float size);
    Vec2 (*windowPos)();
    Vec2 (*windowSize)();
    Vec2 (*cursorScreenPos)();
    void (*setCursorScreenPos)(Vec2 p);
    Vec2 (*itemRectMin)();
    Vec2 (*itemRectMax)();
    Vec2 (*displaySize)();
    void (*pushFont)(int32_t font, float size);
    void (*popFont)();
    uint8_t (*colorEdit4)(const char* label, float* rgba, int32_t flags);
    uint32_t (*toggleKey)();
    void (*setToggleKey)(uint32_t vk);
    uint8_t (*isItemClicked)();
    void (*setNextWindowFocus)();
    uint8_t (*beginTooltip)();
    void (*endTooltip)();
    Vec2 (*mousePos)();

    // v3: memory services (memory.h) and text-input state.
    uint64_t (*imageBase)();
    uint64_t (*absAddress)(uint64_t idaAddress);
    uint64_t (*resolveSig)(const char* id, const char* pattern);
    uint32_t (*readMem)(uint64_t addr, void* out, uint32_t len);
    uint8_t (*probeMem)(uint64_t addr, uint32_t len);
    uint8_t (*rootArm)(int32_t slot, uint64_t address);
    void (*rootDisarm)(int32_t slot);
    uint8_t (*rootLatest)(int32_t slot, uint64_t* outArgs, uint64_t* outHits);
    void (*rootMaintain)();
    uint8_t (*textInputActive)();

    // v4: live display settings (graphics.h).
    uint8_t (*graphicsCommand)(const char* cmd);
    uint8_t (*graphicsState)();
    // Snapshot of the ImGui stacks before a plugin call; recover closes what the plugin left open and returns 1 if it had to.
    void (*uiCheckpoint)();
    uint8_t (*uiRecover)();

    // v7: plugin images (textures.h). RGBA8 in sRGB with straight alpha, stride 0 = tightly packed, handle 0 = none.
    uint32_t (*textureCreate)(uint32_t w, uint32_t h, const void* rgba, uint32_t stride);
    uint8_t (*textureUpdate)(uint32_t handle, const void* rgba, uint32_t stride);
    void (*textureDestroy)(uint32_t handle);
    void (*drawImage)(int32_t layer, uint32_t handle, Vec2 min, Vec2 max, Vec2 uv0, Vec2 uv1, Vec4 tint);

    // Polygon is a convex fill in either winding, anti-aliased on its outline only. Both take 2..kMaxPolyPoints points.
    void (*drawPolygon)(int32_t layer, const Vec2* points, int32_t count, Vec4 col);
    void (*drawPolyline)(int32_t layer, const Vec2* points, int32_t count, Vec4 col, float thickness, uint8_t closed);
#ifdef CG_EXT
    void* ext0;
#endif

    // v13: texture swap at upload (texswap.h). State: -1 unavailable (DX12 hooks not installed, or texture swap off after
    // a fault; can change mid-session and then stays), 0 off, 1 log only, 2 on, 3 on with log. Unavailable also refuses
    // adds, enables and text pages.
    int32_t (*texSwapState)();
    uint32_t (*texSwapAdd)(const TexSwapKey* key, const void* rgba, uint32_t stride, const char* name);
    void (*texSwapRemove)(uint32_t id);
    uint8_t (*texSwapEnable)(uint32_t id, uint8_t on);
    uint8_t (*texSwapInfo)(uint32_t id, TexSwapInfo* out);

    // v14: art of width x height, the key's size or 2..8 times it on both sides (HD promotion).
    uint32_t (*texSwapAddScaled)(const TexSwapKey* key, const void* rgba, uint32_t width, uint32_t height, uint32_t stride,
                                 const char* name);

    // v15: registry changes reach textures the layer saw uploaded while the game runs. scale 0 = not shown, 1 = at the
    // texture's size, k = through its k-times HD image; loaded = such a texture exists; pending = waiting for a submit.
    uint8_t (*texSwapShown)(uint32_t id, TexSwapShown* out);

    // v16: HD text pages (texswap.h). Font and glyphs null clear; mode 0 off, 1 count, 2 upscale, 3 glyphs; scale 2..8.
    uint8_t (*texTextFont)(const TexTextFont* font);
    uint8_t (*texTextGlyphs)(const TexTextGlyphs* glyphs);
    uint8_t (*texTextMode)(uint32_t mode, uint32_t scale);
    uint8_t (*texTextStats)(TexTextStats* out);

    // v17: memory::CompareExchange (memory.h). 1 = done, *observed = the value found; 0 = refused or faulted.
    uint8_t (*memCompareExchange)(uint64_t addr, uint32_t value, uint32_t expected, uint32_t* observed);

    // v18: graphics::UiHidden (graphics.h). uiSuppress(1) until uiSuppress(0): windows from Begin, popups and tooltips are
    // built but not rendered, and the draw calls draw nothing.
    uint8_t (*clientUiHidden)();
    void (*uiSuppress)(uint8_t on);

    // v19: texture packs (texswap_pack.h): exact RGBA8 keys whose art is read from the file at path when the game uploads
    // them. maxScale 2..8. 0 = refused, the reason is in the log. Refused while texture swap is unavailable.
    uint32_t (*texStreamOpen)(const char* path, const TexStreamRow* rows, uint32_t count, uint32_t maxScale);
    void (*texStreamClose)(uint32_t handle);

    // v20: root capture by hardware breakpoint or entry trap (memory.h). rootMode: 0 breakpoints, 1 entry traps,
    // 2 unavailable, 3 not decided yet. rootArmEx returns 1 when armed; *reason: 0 armed, 1 slot busy, 2 outside the
    // image, 3 not patchable, 4 mode not decided or module snapshot failed (try again), 5 unavailable, 6 no thread armed,
    // 7 inside a code patch.
    // 2, 3, 5 and 6 are permanent for that address in this session.
    uint8_t (*rootMode)();
    uint8_t (*rootArmEx)(int32_t slot, uint64_t address, uint32_t* reason);
    // Code writes shared with root traps (codewrite.h). 0 done, 1 bytes differ, 2 VirtualProtect failed,
    // 3 refused (range, or overlap with a root trap or another patch).
    uint8_t (*codeSwap)(uint64_t address, uint32_t len, const uint8_t* from, const uint8_t* to, uint8_t restore);

    // v21: the game's CRT filter (crt.h), read only; 1 when available. The post filter over the whole finished frame
    // (post.h): set replaces the request (kind 0 turns it off); status 0 off, 1 running, 2 waiting while the game's CRT
    // filter is on, 3 not available on this renderer, 4 off after a renderer error, 5 the game's CRT setting not readable.
    uint8_t (*crtState)(CrtState* out, uint32_t size);
    void (*postFilterSet)(const PostFilterParams* p, uint32_t size);
    uint8_t (*postFilterStatus)();

    // v23: code caves (codewrite.h), executable blocks near the client image reached by a jmp from a code patch. caveAt
    // gives the address to build for, or 0 with *reason 1 bad key or capacity, 2 no memory near the image, 3 arena full,
    // 4 too many blocks. caveWrite writes the block once: 0 done or already the same bytes, 1 other bytes there,
    // 2 VirtualProtect failed, 3 refused, 4 written but the page stayed writable (do not use). Blocks are never freed.
    uint64_t (*caveAt)(const char* key, uint32_t capacity, uint8_t fresh, uint32_t* reason);
    uint8_t (*caveWrite)(const char* key, uint64_t address, uint32_t capacity, const uint8_t* bytes, uint32_t len);

    // texStreamOpen with TexStreamRow2 rows; BC art is decoded to RGBA8 on the pack worker.
    uint32_t (*texStreamOpen2)(const char* path, const TexStreamRow2* rows, uint32_t count, uint32_t maxScale);

    // The preset's state, 0 idle, 1 loading, 2 ready, 3 failed, with the line to show in out (empty when none).
    // postFilterStatus is 6 while it is prepared.
    uint8_t (*postFilterMessage)(char* out, uint32_t size);
    // After Begin: the framework's own window, drawn above a post filter that covers plugin windows.
    void (*uiOwnWindow)();
    // Values of ultrawide::State.
    uint8_t (*ultrawideState)();

    // HUD layout (hudlayout.h). state: 0 off in overlay.ini, 1 ready, 2 off while ultrawide is on, 3 hooks not installed
    // yet. set replaces the layout (count 0 clears), 0 when refused. seenGroups: bit i when group i was drawn in the last
    // half second. seenClips copies HUD clips drawn in the last second, most drawn first, and keeps clip discovery on
    // for three seconds.
    uint8_t (*hudLayoutState)();
    uint8_t (*hudLayoutSet)(const HudGroup* groups, uint32_t count, uint32_t size);
    uint32_t (*hudLayoutSeenGroups)();
    uint32_t (*hudLayoutSeenClips)(HudSeen* out, uint32_t max);

    // Panel layout. uiPanelsBegin(owner) before a plugin's Draw and uiPanelsEnd() after it (after uiRecover): the
    // windows it began and what it drew on the foreground list are moved and scaled by the matching uiPanelMove. flags
    // bit 1 hides the panel. uiPanelsSet replaces the moves; uiPanelsSeen copies the panels drawn last frame.
    void (*uiPanelsBegin)(const char* owner);
    void (*uiPanelsEnd)();
    uint8_t (*uiPanelsSet)(const UiPanelMove* moves, uint32_t count, uint32_t size);
    uint32_t (*uiPanelsSeen)(UiPanel* out, uint32_t max);
    // Where the HUD target lies in the window and where each group sits in the stock HUD (render thread).
    uint8_t (*hudLayoutInfo)(HudInfo* out, uint32_t size);
};

// Filled in by the framework's Initialize.
struct ManagedApi {
    uint32_t size;
    void (*draw)();
    // Window thread. Returns 1 when the message is consumed; *result is then returned to Windows.
    uint8_t (*windowMessage)(void* hwnd, uint32_t msg, uint64_t wparam, int64_t lparam, int64_t* result);
};

const NativeApi* Table();

} // namespace cg::api
