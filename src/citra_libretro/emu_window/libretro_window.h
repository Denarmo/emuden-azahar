// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#pragma once

#include <memory>
#include <span>
#include <utility>
#include <vector>
#include "citra_libretro/fulldex_3ds/battle.h"
#include "citra_libretro/fulldex_3ds/scene3ds.h"
#include "citra_libretro/input/mouse_tracker.h"
#include "core/frontend/emu_window.h"

struct LayoutGeometry {
    unsigned width;
    unsigned height;
    bool emulated_pointer;
};

/// Compute framebuffer dimensions from current layout/scaling/swap settings.
LayoutGeometry ComputeLayoutGeometry();

void ResetGLState();

class EmuWindow_LibRetro : public Frontend::EmuWindow {
public:
    EmuWindow_LibRetro();
    ~EmuWindow_LibRetro();

    /// Swap buffers to display the next frame
    void SwapBuffers() override;

    /// Polls window events
    void PollEvents() override;

    /// Makes the graphics context current for the caller thread
    void MakeCurrent() override;

    /// Releases the GL context from the caller thread
    void DoneCurrent() override;

    void SetupFramebuffer() override;

    /// Prepares the window for rendering
    void UpdateLayout();

    /// Initializes or resets authentic FullDex 3DS single-screen state for the running title.
    void InitFulldex3ds(u64 program_id);
    void ResetFulldex3ds();

    /// Updates overlapping 1-screen FullDex layout inside the current framebuffer without resizing.
    void ApplyFulldexSingleLayout(bool force = false);

    /// Advances FullDex 3DS scene/CRO/battle-button state machine on each completed frame.
    void TickFulldexSingleLayout(u32 last_frame_draw_calls);

    std::span<const VideoCore::FullDexBattlePiece> GetFullDexBattlePieces() const override {
        return fulldex_battle_pieces;
    }

    /// States whether a frame has been submitted. Resets after call.
    bool HasSubmittedFrame();

    /// Flags that the framebuffer should be cleared.
    bool NeedsClearing() const override;

    /// Synchronizes multi-screen video views with the frontend when active.
    void SyncVideoViews(bool force = false);

    /// Creates state for a currently running OpenGL context.
    void CreateContext();

    /// Destroys a currently running OpenGL context.
    void DestroyContext();

    /// When true, SwapBuffers() is suppressed (used during savestate drain loops)
    bool suppressPresentation = false;

    /// Get cursor state for rendering a touch crosshair on the bottom screen.
    CursorInfo GetCursorInfo() const override;

private:
    /// Called when a configuration change affects the minimal size of the window
    void OnMinimalClientAreaChangeRequest(std::pair<u32, u32> minimal_size) override;

    int width;
    int height;

    bool submittedFrame = false;

    // Hack to ensure stuff runs on the main thread
    bool doCleanFrame = false;

    // For tracking LibRetro state
    bool hasTouched = false;

    // For tracking mouse cursor
    std::unique_ptr<LibRetro::Input::MouseTracker> tracker = nullptr;

    bool enableEmulatedPointer = false;

    enum class FulldexDisplayMode {
        TopFull = 0,
        BattleButtons = 1,
        CenteredMenuOverlay = 2,
        MenuSplit = 3,
        CornerPeek = 4,
        BottomOnly = 5,
    };

    int fulldex_zero_3d_streak = 0;
    int fulldex_bottom_zero_streak = 0;
    FulldexDisplayMode fulldex_display_mode = FulldexDisplayMode::TopFull;
    int last_fulldex_state = -1;

    u64 fulldex_program_id = 0;
    int fulldex_scene_wait = 0;
    bool fulldex_x_menu_open = false;
    bool fulldex_prev_x = false;
    bool fulldex_prev_b = false;
    bool fulldex_prev_a = false;
    bool fulldex_prev_touch = false;
    bool fulldex_battle_touch_down = false;
    float fulldex_sent_wide = -1.0f;
    float fulldex_sent_zoom = -1.0f;
    Scene3ds::Watch fulldex_scene;
    Battle::Tracker fulldex_battle;
    std::vector<VideoCore::FullDexBattlePiece> fulldex_battle_pieces;
    std::vector<Look::Button> fulldex_battle_buttons;

    bool last_views_active = false;
    int last_views_w = 0;
    int last_views_h = 0;
    unsigned last_top_x = 0, last_top_y = 0, last_top_w = 0, last_top_h = 0;
    unsigned last_bot_x = 0, last_bot_y = 0, last_bot_w = 0, last_bot_h = 0;
};
