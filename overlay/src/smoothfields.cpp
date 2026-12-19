#include "smoothfields.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <cstring>
#include <string>
#include <windows.h>

#include "log.h"
#include "ultrawide.h"

namespace cg::smoothfields {
namespace {

#include "smoothfields_spirv.inc"

uint32_t Bits(float f)
{
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

struct Tuning {
    // Most bilinear taps per axis for one copy texel, and the averaged area's width in copy texels.
    float taps = 4;
    float spread = 1;
};

// overlay.ini [smoothfields] taps= (2 to 8) and softness= (0 sharp, 1.0 to 3.0), read once at start.
const Tuning& Tune()
{
    static const Tuning t = [] {
        Tuning r;
        const std::wstring ini = HomeDir() + L"\\overlay.ini";
        r.taps = float(std::clamp<int>(int(GetPrivateProfileIntW(L"smoothfields", L"taps", 4, ini.c_str())), 2, 8));
        wchar_t text[32] = {};
        GetPrivateProfileStringW(L"smoothfields", L"softness", L"1", text, 32, ini.c_str());
        const float soft = std::wcstof(text, nullptr);
        r.spread = !std::isfinite(soft) ? 1.0f : soft < 0.5f ? 0.0f : std::clamp(soft, 1.0f, 3.0f);
        return r;
    }();
    return t;
}

template<size_t N>
bool Replace(std::vector<uint32_t>& code, const uint32_t (&words)[N], size_t kAt, size_t bAt, size_t tapsAt,
             size_t spreadAt)
{
    float k = 1;
    const bool remap = ultrawide::VkSceneRemap(k);
    code.assign(std::begin(words), std::end(words));
    code[kAt] = Bits(remap ? k : 1.0f);
    code[bAt] = Bits(remap ? (1.0f - k) / 2 : 0.0f);
    code[tapsAt] = Bits(Tune().taps);
    code[spreadAt] = Bits(Tune().spread);
    return true;
}

// The client's GS fragment shader as wgpu builds it, with image loads unchecked (robust image access) or restricted.
bool Unchecked(std::vector<uint32_t>& code)
{
    return Replace(code, smoothUnchecked, smoothUncheckedK, smoothUncheckedB, smoothUncheckedTaps, smoothUncheckedSpread);
}
bool Restricted(std::vector<uint32_t>& code)
{
    return Replace(code, smoothRestrict, smoothRestrictK, smoothRestrictB, smoothRestrictTaps, smoothRestrictSpread);
}

void Result(bool ok)
{
    static std::atomic<bool> logged{false};
    if (ok && !logged.exchange(true)) {
        float k = 1;
        const bool remap = ultrawide::VkSceneRemap(k);
        Log("smoothfields: on, softness %.2f, taps %d%s", Tune().spread, int(Tune().taps),
            remap ? ", with Fragment Ultrawide's scene remap" : "");
    }
}

} // namespace

bool Enabled()
{
    static const bool enabled = [] {
        const std::wstring ini = HomeDir() + L"\\overlay.ini";
        const bool on = GetPrivateProfileIntW(L"smoothfields", L"enabled", 0, ini.c_str()) == 1;
        if (on)
            Log("smoothfields: enabled in overlay.ini");
        return on;
    }();
    return enabled;
}

void AddVkPatches(std::vector<shaderpatch::VkPatch>& list)
{
    if (!Enabled())
        return;
    list.push_back({"smooth fields", 3051 * 4, 0xf1bf00fe4bc1d827ULL, Unchecked, Result});
    list.push_back({"smooth fields", 3093 * 4, 0xb7d1ee3639a6b34cULL, Restricted, Result});
}

} // namespace cg::smoothfields
