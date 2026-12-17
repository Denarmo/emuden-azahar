// FullDex: WIDESCREEN WORLD and BATTLE ZOOM for the emulated 3DS games (after PokeDaisy's pk_wide.h, GPL-3.0,
// ported from mamesj/fulldex branch 20-3ds-emulator).
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include "common/common_types.h"
#include "video_core/pica_types.h"

namespace FullDexWide {
struct Scales {
    float persp_x = 1.f, persp_y = 1.f, ortho_y = 1.f, keep_edges = 0.f;
};
inline std::atomic<float> widen{1.f};
inline std::atomic<float> zoom_want{1.f};
inline std::atomic<float> zoom_now{1.f};
inline std::atomic<bool> battle{false}; // (FullDex tells: a battle's module is loaded)

inline void Set(float w, float z) {
    widen.store(std::clamp(w, 1.f, 2.5f));
    zoom_want.store(std::clamp(z, 1.f, 2.f));
}
// (once a frame: the zoom eases toward the one wanted over about a quarter of a second)
inline void Tick() {
    const float want = zoom_want.load();
    float now = zoom_now.load();
    constexpr float step = 0.035f;
    now = std::fabs(want - now) <= step ? want : now + (want > now ? step : -step);
    zoom_now.store(now);
}
inline u32 Pixels(u32 half_f24) {
    const float half = Pica::f24::FromRaw(half_f24).ToFloat32();
    return half > 0.f ? static_cast<u32>(half * 2.f + 0.5f) : 0;
}
// (the top screen: a viewport of 240 x 400 or a whole multiple of it)
inline Scales For(u32 half_x_f24, u32 half_y_f24, bool nozoom = false) {
    Scales s;
    const u32 w = Pixels(half_x_f24), h = Pixels(half_y_f24);
    if (w == 0 || h == 0 || w * 400 != h * 240)
        return s;
    const float wd = widen.load(), z = nozoom ? 1.f : zoom_now.load();
    s.persp_x = 1.f / z;
    s.persp_y = 1.f / (wd * z);
    // (in a battle, a draw against the screen (no depth test or write: the sky's light beams) is left as the game
    // made it for a 5:3 screen, stretched with the rest: drawn wider, its far edge would show)
    if (nozoom && battle.load()) {
        s.persp_x = 1.f;
        s.persp_y = 1.f;
    }
    s.ortho_y = 1.f / wd;
    s.keep_edges = wd > 1.f ? 1.f : 0.f;
    return s;
}
} // namespace FullDexWide
