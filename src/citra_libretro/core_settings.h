// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <string>
#include "common/common_types.h"
#include "core/hle/service/cfg/cfg.h"

namespace LibRetro {

enum CStickFunction { Both, CStick, Touchscreen };

struct CoreSettings {

    std::string file_path;

    u64 loaded_program_id = 0;

    std::string layout_mode = "auto";

    bool fulldex_single_active = false;

    int fulldex_override_mode = 0; // 0 = Auto (FullDex), 1 = Corner Peek, 2 = Bottom Only

    bool fulldex_widescreen = true;

    int fulldex_battle_zoom = 0; // 0 = off, 1 = 1.25x, 2 = 1.5x

    float analog_deadzone = 1.f;

    LibRetro::CStickFunction analog_function;

    bool enable_mouse_touchscreen;

    Service::CFG::SystemLanguage language_value;

    bool enable_touch_touchscreen;

    bool enable_touch_pointer_timeout;

    std::string swap_screen_mode;

    bool enable_motion;

    float motion_sensitivity;

    bool precompile_shaders = true;

} extern settings;

bool IsFulldexPokemon3dsTitle(u64 program_id);
void RegisterCoreOptions(void);
void ParseCoreOptions(void);

} // namespace LibRetro
