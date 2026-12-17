// Copyright 2026 EmuDEN / FullDex
// Licensed under GPLv3 or any later version
#pragma once

#include <array>

namespace VideoCore {

struct FullDexBattlePiece {
    int to[4]{};
    std::array<float, 80> p{};
    bool saved = false;
};

} // namespace VideoCore
