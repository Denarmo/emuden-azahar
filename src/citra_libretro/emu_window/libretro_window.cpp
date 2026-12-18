// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <cmath>
#include <fmt/format.h>

#ifdef ENABLE_OPENGL
#include <glad/glad.h>
#endif
#include <libretro.h>

#include "audio_core/audio_types.h"
#include "citra_libretro/citra_libretro.h"
#include "citra_libretro/core_settings.h"
#include "citra_libretro/environment.h"
#include "citra_libretro/input/input_factory.h"
#include "common/settings.h"
#include "core/3ds.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"
#ifdef ENABLE_OPENGL
#include "video_core/renderer_opengl/gl_state.h"
#endif
#include "video_core/fulldex_sights.h"
#include "video_core/fulldex_wide.h"
#include "video_core/gpu.h"
#include "video_core/renderer_software/renderer_software.h"

#ifdef ENABLE_OPENGL
/// LibRetro expects a "default" GL state.
void ResetGLState() {
    // Reset internal state.
    OpenGL::OpenGLState state{};
    state.Apply();

    // Clean up global state.
    if (!Settings::values.use_gles) {
        glLogicOp(GL_COPY);
    }

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);

    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    glDisable(GL_STENCIL_TEST);
    glStencilFunc(GL_ALWAYS, 0, 0xFFFFFFFF);

    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ZERO);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
    glBlendColor(0, 0, 0, 0);

    glDisable(GL_COLOR_LOGIC_OP);

    glDisable(GL_DITHER);

    glDisable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    glActiveTexture(GL_TEXTURE0);
}
#endif

EmuWindow_LibRetro::EmuWindow_LibRetro() {
    strict_context_required = true;
    window_info.type = Frontend::WindowSystemType::LibRetro;
}

EmuWindow_LibRetro::~EmuWindow_LibRetro() {}

void EmuWindow_LibRetro::SwapBuffers() {
    if (suppressPresentation)
        return;
    submittedFrame = true;
    SyncVideoViews(false);

    switch (Settings::values.graphics_api.GetValue()) {
    case Settings::GraphicsAPI::OpenGL: {
#ifdef ENABLE_OPENGL
        auto current_state = OpenGL::OpenGLState::GetCurState();
        ResetGLState();
        if (enableEmulatedPointer && tracker && GetFramebufferLayout().bottom_screen_enabled) {
            tracker->Render(width, height);
        }
        LibRetro::UploadVideoFrame(RETRO_HW_FRAME_BUFFER_VALID, static_cast<unsigned>(width),
                                   static_cast<unsigned>(height), 0);
        current_state.Apply();
#endif
        break;
    }
    case Settings::GraphicsAPI::Vulkan: {
#ifdef ENABLE_VULKAN
        // Cursor is drawn inside the Vulkan render pass (RendererVulkan::DrawCursor)
        LibRetro::UploadVideoFrame(RETRO_HW_FRAME_BUFFER_VALID, static_cast<unsigned>(width),
                                   static_cast<unsigned>(height), 0);
#endif
        break;
    }
    case Settings::GraphicsAPI::Software: {
        retro_framebuffer fb;
        u8* data;
        size_t pitch;
        bool did_malloc = false;
        if (LibRetro::GetSoftwareFramebuffer(&fb, width, height)) {
            data = static_cast<u8*>(fb.data);
            pitch = fb.pitch;
        } else {
            pitch = static_cast<size_t>(width) * 4;
            data = static_cast<u8*>(calloc(1, pitch * height));
            did_malloc = true;
        }

        std::memset(data, 0, pitch * height);

        auto& system = Core::System::GetInstance();
        const auto& renderer = static_cast<SwRenderer::RendererSoftware&>(system.GPU().Renderer());
        const auto& layout = GetFramebufferLayout();

        // Blit a single screen from ScreenInfo (column-major RGBA) to the
        // output buffer (row-major XRGB8888), rotating and scaling as needed.
        // The 3DS framebuffer is portrait-oriented; ScreenInfo stores pixels
        // column-major so the transpose gives us the landscape orientation:
        //   display (dx, dy) -> ScreenInfo (x=dy, y=dx)
        auto blit_screen = [&](VideoCore::ScreenId screen_id, const Common::Rectangle<u32>& rect,
                               float opacity) {
            const auto& info = renderer.Screen(screen_id);
            if (info.pixels.empty())
                return;

            const u32 rect_w = rect.GetWidth();
            const u32 rect_h = rect.GetHeight();
            if (rect_w == 0 || rect_h == 0)
                return;

            // Landscape display dimensions (transposed from portrait storage)
            const u32 native_w = info.height;
            const u32 native_h = info.width;
            const bool blend = opacity < 0.99f;
            const u32 alpha = static_cast<u32>(std::clamp(opacity, 0.0f, 1.0f) * 256.0f);
            const u32 inv_alpha = 256u - alpha;

            for (u32 oy = 0; oy < rect_h; oy++) {
                for (u32 ox = 0; ox < rect_w; ox++) {
                    const u32 dx = ox * native_w / rect_w;
                    const u32 dy = oy * native_h / rect_h;

                    const u32 src_off = (dy * info.height + dx) * 4;
                    if (src_off + 3 >= info.pixels.size())
                        continue;

                    const u8* src = info.pixels.data() + src_off;
                    const size_t dst_off = static_cast<size_t>(rect.top + oy) * pitch +
                                           static_cast<size_t>(rect.left + ox) * 4;

                    // RGBA -> XRGB8888 (little-endian: B, G, R, 0)
                    if (blend) {
                        data[dst_off + 0] = static_cast<u8>((src[2] * alpha + data[dst_off + 0] * inv_alpha) >> 8);
                        data[dst_off + 1] = static_cast<u8>((src[1] * alpha + data[dst_off + 1] * inv_alpha) >> 8);
                        data[dst_off + 2] = static_cast<u8>((src[0] * alpha + data[dst_off + 2] * inv_alpha) >> 8);
                    } else {
                        data[dst_off + 0] = src[2];
                        data[dst_off + 1] = src[1];
                        data[dst_off + 2] = src[0];
                    }
                    data[dst_off + 3] = 0;
                }
            }
        };

        if (layout.top_screen_enabled) {
            blit_screen(VideoCore::ScreenId::TopLeft, layout.top_screen, layout.top_opacity);
        }
        if (layout.bottom_screen_enabled) {
            blit_screen(VideoCore::ScreenId::Bottom, layout.bottom_screen, layout.bottom_opacity);
        }

        // Software cursor rendering with framebuffer access
        if (enableEmulatedPointer && tracker) {
            tracker->Render(width, height, data);
        }

        LibRetro::UploadVideoFrame(data, static_cast<unsigned>(width),
                                   static_cast<unsigned>(height), pitch);
        if (did_malloc)
            free(data);
        break;
    }
    }
}

void EmuWindow_LibRetro::SetupFramebuffer() {
    if (Settings::values.graphics_api.GetValue() != Settings::GraphicsAPI::OpenGL)
        return;

#ifdef ENABLE_OPENGL
    // TODO: Expose interface in renderer_opengl to configure this in it's internal state
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(LibRetro::GetFramebuffer()));

    // glClear can be a slow path - skip clearing if we don't need to.
    if (doCleanFrame) {
        glClear(GL_COLOR_BUFFER_BIT);

        doCleanFrame = false;
    }
#endif
}

void EmuWindow_LibRetro::PollEvents() {
    // The software renderer doesn't call render_window.SwapBuffers() — standalone
    // frontends (Qt/SDL) use separate presentation threads that pull from screen_infos
    // instead. In libretro there's no such thread, so we present here: PollEvents is
    // called from EndFrame() during each VBlank, right after PrepareRenderTarget has
    // filled the screen pixel buffers.
    if (Settings::values.graphics_api.GetValue() == Settings::GraphicsAPI::Software) {
        SwapBuffers();
    }

    LibRetro::PollInput();

    // TODO: Poll for right click for motion emu

    if (LibRetro::settings.fulldex_single_active && !fulldex_battle_buttons.empty() &&
        LibRetro::settings.enable_touch_touchscreen && width > 0 && height > 0) {
        const bool pressed =
            !!LibRetro::CheckInput(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED);
        if (pressed) {
            const auto pointerX =
                LibRetro::CheckInput(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
            const auto pointerY =
                LibRetro::CheckInput(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
            const float px = (pointerX + 0x7fff) / static_cast<float>(0x7fff * 2) * width;
            const float py = (pointerY + 0x7fff) / static_cast<float>(0x7fff * 2) * height;
            float bx = 0.0f;
            float by = 0.0f;
            if (Battle::Touched(fulldex_battle_buttons, px, py, bx, by)) {
                TouchPressedNormalized(bx / 320.0f, by / 240.0f);
                fulldex_battle_touch_down = true;
                return;
            }
        } else if (fulldex_battle_touch_down) {
            TouchReleased();
            fulldex_battle_touch_down = false;
            return;
        }
    } else if (fulldex_battle_touch_down) {
        TouchReleased();
        fulldex_battle_touch_down = false;
    }

    if (enableEmulatedPointer && tracker && GetFramebufferLayout().bottom_screen_enabled) {
        tracker->Update(width, height, GetFramebufferLayout());

        if (tracker->IsPressed()) {
            auto mousePos = tracker->GetPressedPosition();

            if (hasTouched) {
                TouchMoved(mousePos.first, mousePos.second);
            } else {
                TouchPressed(mousePos.first, mousePos.second);
                hasTouched = true;
            }
        } else if (hasTouched) {
            hasTouched = false;
            TouchReleased();
        }
    } else if (hasTouched) {
        hasTouched = false;
        TouchReleased();
    }
}

void EmuWindow_LibRetro::MakeCurrent() {
    // They don't get any say in the matter - GL context is always current!
}

void EmuWindow_LibRetro::DoneCurrent() {
    // They don't get any say in the matter - GL context is always current!
}

void EmuWindow_LibRetro::OnMinimalClientAreaChangeRequest(std::pair<u32, u32> _minimal_size) {}

LayoutGeometry ComputeLayoutGeometry() {
    unsigned baseX;
    unsigned baseY;
    bool emulated_pointer = true;

    float scaling = Settings::values.resolution_factor.GetValue();
    if (LibRetro::settings.fulldex_single_active) {
        baseY = static_cast<unsigned>(Core::kScreenTopHeight * scaling);
        baseX = (static_cast<unsigned>(std::lround(baseY * 16.0 / 9.0)) + 1u) & ~1u;
        return {baseX, baseY, true};
    }

    bool swapped = Settings::values.swap_screen.GetValue();

    switch (Settings::values.layout_option.GetValue()) {
    case Settings::LayoutOption::SingleScreen:
        if (swapped) { // Bottom screen visible
            baseX = Core::kScreenBottomWidth;
            baseY = Core::kScreenBottomHeight;
        } else { // Top screen visible
            baseX = Core::kScreenTopWidth;
            baseY = Core::kScreenTopHeight;
            emulated_pointer = false;
        }
        baseX *= scaling;
        baseY *= scaling;
        break;
    case Settings::LayoutOption::LargeScreen:
        if (swapped) { // Bottom screen biggest
            baseX = Core::kScreenBottomWidth + Core::kScreenTopWidth / 4;
            baseY = Core::kScreenBottomHeight;
        } else { // Top screen biggest
            baseX = Core::kScreenTopWidth + Core::kScreenBottomWidth / 4;
            baseY = Core::kScreenTopHeight;
        }

        if (scaling < 4) {
            // Unfortunately, to get this aspect ratio correct (and have non-blurry 1x scaling),
            //  we have to have a pretty large buffer for the minimum ratio.
            baseX *= 4;
            baseY *= 4;
        } else {
            baseX *= scaling;
            baseY *= scaling;
        }
        break;
    case Settings::LayoutOption::SideScreen:
        baseX = Core::kScreenBottomWidth + Core::kScreenTopWidth;
        baseY = Core::kScreenTopHeight;
        baseX *= scaling;
        baseY *= scaling;
        break;
    case Settings::LayoutOption::Default:
    default:
        baseX = Core::kScreenTopWidth;
        baseY = Core::kScreenTopHeight + Core::kScreenBottomHeight;
        baseX *= scaling;
        baseY *= scaling;
        break;
    }

    return {baseX, baseY, emulated_pointer};
}

void EmuWindow_LibRetro::InitFulldex3ds(u64 program_id) {
    if (fulldex_program_id == program_id && program_id != 0) {
        return;
    }
    fulldex_program_id = program_id;
    fulldex_scene = {};
    fulldex_scene.game = Scene3ds::GameOf(program_id);
    fulldex_battle = {};
    const std::string id_hex = fmt::format("{:016X}", program_id);
    fulldex_battle.game = Battle::GameOf(id_hex);
    fulldex_battle_pieces.clear();
    fulldex_battle_buttons.clear();
    fulldex_zero_3d_streak = 0;
    fulldex_bottom_zero_streak = 0;
    fulldex_scene_wait = 0;
    fulldex_x_menu_open = false;
    fulldex_prev_x = false;
    fulldex_prev_b = false;
    fulldex_prev_a = false;
    fulldex_prev_touch = false;
    fulldex_sent_wide = -1.0f;
    fulldex_sent_zoom = -1.0f;
    last_fulldex_state = -1;
    fulldex_display_mode = FulldexDisplayMode::TopFull;

    if (LibRetro::IsFulldexPokemon3dsTitle(program_id) || Battle::Knows(id_hex)) {
        std::array<uint64_t, Battle::M_COUNT> hashes{};
        std::array<uint32_t, Battle::M_COUNT * 2> sizes{};
        const auto* markers = Battle::Markers();
        for (int i = 0; i < Battle::M_COUNT; ++i) {
            hashes[i] = markers[i].hash;
            sizes[i * 2] = markers[i].w;
            sizes[i * 2 + 1] = markers[i].h;
        }
        FullDexSights::Watch(hashes.data(), sizes.data(), Battle::M_COUNT);
    } else {
        FullDexSights::Watch(nullptr, nullptr, 0);
    }
    FullDexWide::battle.store(false, std::memory_order_relaxed);
    FullDexWide::Set(1.0f, 1.0f);
}

void EmuWindow_LibRetro::ResetFulldex3ds() {
    fulldex_program_id = 0;
    fulldex_scene = {};
    fulldex_battle = {};
    fulldex_battle_pieces.clear();
    fulldex_battle_buttons.clear();
    fulldex_x_menu_open = false;
    fulldex_sent_wide = -1.0f;
    fulldex_sent_zoom = -1.0f;
    last_fulldex_state = -1;
    if (fulldex_battle_touch_down) {
        TouchReleased();
        fulldex_battle_touch_down = false;
    }
    FullDexSights::Watch(nullptr, nullptr, 0);
    FullDexWide::battle.store(false, std::memory_order_relaxed);
    FullDexWide::Set(1.0f, 1.0f);
}

void EmuWindow_LibRetro::ApplyFulldexSingleLayout(bool force) {
    if (width <= 0 || height <= 0) {
        return;
    }
    const int state_key = static_cast<int>(fulldex_display_mode);
    if (!force && state_key == last_fulldex_state) {
        return;
    }
    last_fulldex_state = state_key;

    const u32 W = static_cast<u32>(width);
    const u32 H = static_cast<u32>(height);
    Layout::FramebufferLayout layout{};
    layout.width = W;
    layout.height = H;
    layout.is_rotated = true;
    layout.render_3d_mode = get3DMode();
    layout.top_opacity = 1.0f;

    switch (fulldex_display_mode) {
    case FulldexDisplayMode::TopFull:
    case FulldexDisplayMode::BattleButtons:
        layout.top_screen_enabled = true;
        layout.top_screen = {0, 0, W, H};
        layout.bottom_screen_enabled = false;
        layout.bottom_screen = {0, 0, 0, 0};
        layout.bottom_opacity = 0.0f;
        break;
    case FulldexDisplayMode::CenteredMenuOverlay: {
        const u32 bh = std::max<u32>(48, (H * 82) / 100);
        const u32 bw = std::min(W, (bh * 4) / 3);
        const u32 bx = (W - bw) / 2;
        const u32 by = (H - bh) / 2;
        layout.top_screen_enabled = true;
        layout.top_screen = {0, 0, W, H};
        layout.bottom_screen_enabled = true;
        layout.bottom_screen = {bx, by, bx + bw, by + bh};
        layout.bottom_opacity = 0.96f;
        break;
    }
    case FulldexDisplayMode::MenuSplit: {
        const u32 pad = std::max<u32>(4, H / 36);
        u32 bw = (W * 54) / 100;
        u32 bh = std::min(H - pad * 2, (bw * 3) / 4);
        bw = (bh * 4) / 3;
        const u32 bx = W - bw - pad;
        const u32 by = (H - bh) / 2;

        const u32 avail_tw = (bx > pad * 2) ? (bx - pad * 2) : (W / 3);
        const u32 th = std::min(H - pad * 2, (avail_tw * 3) / 5);
        const u32 tw = std::min(avail_tw, (th * 5) / 3);
        const u32 tx = pad;
        const u32 ty = (H - th) / 2;

        layout.top_screen_enabled = true;
        layout.top_screen = {tx, ty, tx + tw, ty + th};
        layout.bottom_screen_enabled = true;
        layout.bottom_screen = {bx, by, bx + bw, by + bh};
        layout.bottom_opacity = 1.0f;
        break;
    }
    case FulldexDisplayMode::CornerPeek: {
        const u32 pad = std::max<u32>(2, H / 48);
        const u32 bh = std::max<u32>(24, (H * 36) / 100);
        const u32 bw = std::min(W - pad * 2, (bh * 4) / 3);
        const u32 bx = W - bw - pad;
        const u32 by = H - bh - pad;

        layout.top_screen_enabled = true;
        layout.top_screen = {0, 0, W, H};
        layout.bottom_screen_enabled = true;
        layout.bottom_screen = {bx, by, bx + bw, by + bh};
        layout.bottom_opacity = 0.92f;
        break;
    }
    case FulldexDisplayMode::BottomOnly: {
        layout.top_screen_enabled = false;
        layout.top_screen = {0, 0, 0, 0};
        const u32 bh = H;
        const u32 bw = std::min(W, (bh * 4) / 3);
        const u32 bx = (W - bw) / 2;
        layout.bottom_screen_enabled = true;
        layout.bottom_screen = {bx, 0, bx + bw, bh};
        layout.bottom_opacity = 1.0f;
        break;
    }
    }

    NotifyFramebufferLayoutChanged(layout);
    doCleanFrame = true;
}

void EmuWindow_LibRetro::TickFulldexSingleLayout(u32 last_frame_draw_calls) {
    if (!LibRetro::settings.fulldex_single_active) {
        return;
    }

    if (fulldex_program_id != LibRetro::settings.loaded_program_id &&
        LibRetro::settings.loaded_program_id != 0) {
        InitFulldex3ds(LibRetro::settings.loaded_program_id);
    }

    auto read_guest = [](uint32_t address, void* out, uint32_t n) -> bool {
        auto& system = Core::System::GetInstance();
        if (!system.IsPoweredOn() || out == nullptr || n == 0) {
            return false;
        }
        auto process = system.Kernel().GetCurrentProcess();
        if (!process) {
            return false;
        }
        auto& memory = system.Memory();
        for (uint64_t at = address & ~0xFFFull; at < static_cast<uint64_t>(address) + n;
             at += 0x1000) {
            if (at > 0xFFFFFFFFull ||
                !memory.IsValidVirtualAddress(*process, static_cast<uint32_t>(at))) {
                return false;
            }
        }
        memory.ReadBlock(*process, address, out, n);
        return true;
    };

    if (--fulldex_scene_wait <= 0) {
        fulldex_scene_wait = 10;
        fulldex_scene.Update(read_guest);
    }

    const bool in_battle = fulldex_scene.battle;
    const bool in_field =
        fulldex_scene.HasModule("DllField") || fulldex_scene.HasModule("Field");
    FullDexWide::battle.store(in_battle, std::memory_order_relaxed);

    const bool a_now = !!LibRetro::CheckInput(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A);
    const bool b_now = !!LibRetro::CheckInput(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B);
    const bool x_now = !!LibRetro::CheckInput(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X);
    const bool touch_now =
        !!LibRetro::CheckInput(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED);
    const bool a_edge = a_now && !fulldex_prev_a;
    const bool b_edge = b_now && !fulldex_prev_b;
    const bool x_edge = x_now && !fulldex_prev_x;
    const bool touch_edge = touch_now && !fulldex_prev_touch;
    fulldex_prev_a = a_now;
    fulldex_prev_b = b_now;
    fulldex_prev_x = x_now;
    fulldex_prev_touch = touch_now;

    uint64_t seen_last[Battle::M_COUNT]{};
    uint32_t seen_times[Battle::M_COUNT]{};
    const uint64_t now = FullDexSights::Seen(seen_last, seen_times, Battle::M_COUNT);
    const uint32_t bcount = FullDexSights::BottomCount();
    FullDexSights::Tick();

    if (bcount == 0) {
        fulldex_bottom_zero_streak++;
    } else {
        fulldex_bottom_zero_streak = 0;
    }

    if (fulldex_battle.game == Battle::G_ORAS || fulldex_battle.game == Battle::G_XY) {
        const Battle::Frame fr{now, seen_last, seen_times, bcount, a_edge || touch_edge, b_edge};
        fulldex_battle.Update(fr);
    } else if (fulldex_battle.game == Battle::G_USUM) {
        const Battle::Frame fr{now, seen_last, seen_times, bcount, a_edge || touch_edge, b_edge};
        fulldex_battle.Update(fr);
        if (fulldex_battle.sceneOn) {
            std::vector<u8> bot_rgb;
            bool save_snapshot = false;
            auto& core_sys = Core::System::GetInstance();
            auto& renderer = core_sys.GPU().Renderer();
            if (renderer.ReadBottomScreen320x240(bot_rgb)) {
                fulldex_battle.SceneFrom(bot_rgb.data(), save_snapshot);
                if (save_snapshot) {
                    renderer.SaveBottomScreenSnapshot(bot_rgb);
                }
            } else {
                fulldex_battle.SceneFrom(nullptr, save_snapshot);
            }
        }
    }

    if (in_battle) {
        fulldex_x_menu_open = false;
    } else if (in_field) {
        if (x_edge) {
            fulldex_x_menu_open = !fulldex_x_menu_open;
        } else if (b_edge && fulldex_x_menu_open) {
            fulldex_x_menu_open = false;
        }
    }

    if (last_frame_draw_calls > 0) {
        fulldex_zero_3d_streak = 0;
    } else {
        fulldex_zero_3d_streak++;
    }

    const int ovr = LibRetro::settings.fulldex_override_mode;
    FulldexDisplayMode mode = FulldexDisplayMode::TopFull;
    if (ovr == 1) {
        mode = FulldexDisplayMode::CornerPeek;
    } else if (ovr == 2) {
        mode = FulldexDisplayMode::BottomOnly;
    } else if (in_battle) {
        if (fulldex_battle.game == Battle::G_ORAS || fulldex_battle.game == Battle::G_XY ||
            (fulldex_battle.game == Battle::G_USUM && fulldex_battle.sceneOn)) {
            if (fulldex_battle.show == Battle::BUTTONS) {
                mode = FulldexDisplayMode::BattleButtons;
            } else if (fulldex_battle.show == Battle::HIDE ||
                       (fulldex_battle.game != Battle::G_USUM && !fulldex_battle.menuSeen &&
                        bcount <= Battle::IDLE_TEXTURES)) {
                mode = FulldexDisplayMode::TopFull;
            } else {
                mode = FulldexDisplayMode::MenuSplit;
            }
        } else {
            mode = (fulldex_bottom_zero_streak >= 10) ? FulldexDisplayMode::TopFull
                                                      : FulldexDisplayMode::MenuSplit;
        }
    } else if (in_field) {
        mode = fulldex_x_menu_open ? FulldexDisplayMode::CenteredMenuOverlay
                                   : FulldexDisplayMode::TopFull;
    } else {
        if (fulldex_scene.known && fulldex_bottom_zero_streak >= 20) {
            mode = FulldexDisplayMode::TopFull;
        } else if (fulldex_scene.known || fulldex_zero_3d_streak >= 10) {
            mode = FulldexDisplayMode::MenuSplit;
        } else {
            mode = FulldexDisplayMode::TopFull;
        }
    }

    fulldex_battle_pieces.clear();
    fulldex_battle_buttons.clear();
    if (mode == FulldexDisplayMode::BattleButtons && width > 0 && height > 0) {
        const float area[4] = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)};
        std::vector<Look::Piece> raw_pieces;
        Battle::Layout(fulldex_battle, area, 100.0f, raw_pieces, fulldex_battle_buttons);
        fulldex_battle_pieces.reserve(raw_pieces.size());
        for (const auto& rp : raw_pieces) {
            VideoCore::FullDexBattlePiece dst{};
            std::copy_n(rp.to, 4, dst.to);
            dst.p = rp.p;
            dst.saved = rp.saved;
            fulldex_battle_pieces.push_back(dst);
        }
    }

    fulldex_display_mode = mode;
    ApplyFulldexSingleLayout(false);

    const bool top_wide =
        LibRetro::settings.fulldex_widescreen && height > 0 &&
        (mode == FulldexDisplayMode::TopFull || mode == FulldexDisplayMode::BattleButtons ||
         mode == FulldexDisplayMode::CornerPeek || mode == FulldexDisplayMode::CenteredMenuOverlay);
    static constexpr float kZoomSteps[3] = {1.0f, 1.25f, 1.5f};
    const float widen =
        top_wide ? std::max(1.0f, (static_cast<float>(width) / static_cast<float>(height)) /
                                      (400.0f / 240.0f))
                 : 1.0f;
    const float zoom =
        (in_battle && widen > 1.01f)
            ? kZoomSteps[std::clamp(LibRetro::settings.fulldex_battle_zoom, 0, 2)]
            : 1.0f;
    if (std::fabs(widen - fulldex_sent_wide) > 0.001f ||
        std::fabs(zoom - fulldex_sent_zoom) > 0.001f) {
        FullDexWide::Set(widen, zoom);
        fulldex_sent_wide = widen;
        fulldex_sent_zoom = zoom;
    }
}

void EmuWindow_LibRetro::UpdateLayout() {
    auto geom = ComputeLayoutGeometry();
    unsigned baseX = geom.width;
    unsigned baseY = geom.height;
    enableEmulatedPointer = geom.emulated_pointer;

    // Update Libretro with our status
    struct retro_system_av_info info{};
    info.timing.fps = 60.0;
    info.timing.sample_rate = AudioCore::native_sample_rate;
    info.geometry.aspect_ratio = (float)baseX / (float)baseY;
    info.geometry.base_width = baseX;
    info.geometry.base_height = baseY;
    info.geometry.max_width = baseX;
    info.geometry.max_height = baseY;
    if (!LibRetro::SetGeometry(&info)) {
        LOG_CRITICAL(Frontend, "Failed to update 3DS layout in frontend!");
    }

    width = baseX;
    height = baseY;

    if (LibRetro::settings.fulldex_single_active) {
        if (LibRetro::settings.loaded_program_id != 0) {
            InitFulldex3ds(LibRetro::settings.loaded_program_id);
        }
        fulldex_zero_3d_streak = 0;
        fulldex_bottom_zero_streak = 0;
        fulldex_display_mode =
            (LibRetro::settings.fulldex_override_mode == 1)
                ? FulldexDisplayMode::CornerPeek
                : (LibRetro::settings.fulldex_override_mode == 2 ? FulldexDisplayMode::BottomOnly
                                                                 : FulldexDisplayMode::TopFull);
        last_fulldex_state = -1;
        ApplyFulldexSingleLayout(true);
    } else {
        ResetFulldex3ds();
        UpdateCurrentFramebufferLayout(baseX, baseY);
    }
    SyncVideoViews(true);

    doCleanFrame = true;
}

void EmuWindow_LibRetro::SyncVideoViews(bool force) {
    const unsigned status = LibRetro::GetVideoViewsStatus();
    const auto& layout = GetFramebufferLayout();
    const bool wants_views = !LibRetro::settings.fulldex_single_active &&
                             (status & RETRO_VIDEO_VIEWS_STATUS_PRESENTS) != 0 &&
                             layout.top_screen_enabled && layout.bottom_screen_enabled &&
                             layout.top_screen.GetWidth() > 0 && layout.top_screen.GetHeight() > 0 &&
                             layout.bottom_screen.GetWidth() > 0 && layout.bottom_screen.GetHeight() > 0;
    if (wants_views) {
        const unsigned tx = layout.top_screen.left;
        const unsigned ty = layout.top_screen.top;
        const unsigned tw = layout.top_screen.GetWidth();
        const unsigned th = layout.top_screen.GetHeight();
        const unsigned bx = layout.bottom_screen.left;
        const unsigned by = layout.bottom_screen.top;
        const unsigned bw = layout.bottom_screen.GetWidth();
        const unsigned bh = layout.bottom_screen.GetHeight();
        const bool same = !force && last_views_active && last_views_w == width && last_views_h == height &&
                          last_top_x == tx && last_top_y == ty && last_top_w == tw && last_top_h == th &&
                          last_bot_x == bx && last_bot_y == by && last_bot_w == bw && last_bot_h == bh;
        if (!same) {
            struct retro_video_view view_list[2]{};
            view_list[0].x = tx;
            view_list[0].y = ty;
            view_list[0].width = tw;
            view_list[0].height = th;
            view_list[0].screen = 0;
            view_list[0].eye = RETRO_VIDEO_VIEW_EYE_NONE;
            view_list[0].aspect_ratio = 400.0f / 240.0f;

            view_list[1].x = bx;
            view_list[1].y = by;
            view_list[1].width = bw;
            view_list[1].height = bh;
            view_list[1].screen = 1;
            view_list[1].eye = RETRO_VIDEO_VIEW_EYE_NONE;
            view_list[1].aspect_ratio = 320.0f / 240.0f;

            struct retro_video_views views{view_list, 2, 0};
            if (LibRetro::SetVideoViews(&views)) {
                last_views_active = true;
                last_views_w = width;
                last_views_h = height;
                last_top_x = tx;
                last_top_y = ty;
                last_top_w = tw;
                last_top_h = th;
                last_bot_x = bx;
                last_bot_y = by;
                last_bot_w = bw;
                last_bot_h = bh;
            }
        }
    } else if (last_views_active) {
        struct retro_video_views empty{nullptr, 0, 0};
        LibRetro::SetVideoViews(&empty);
        last_views_active = false;
    }
}

bool EmuWindow_LibRetro::NeedsClearing() const {
    // We manage this ourselves.
    return false;
}

bool EmuWindow_LibRetro::HasSubmittedFrame() {
    bool state = submittedFrame;
    submittedFrame = false;
    return state;
}

void EmuWindow_LibRetro::CreateContext() {
    tracker = std::make_unique<LibRetro::Input::MouseTracker>();

    doCleanFrame = true;
}

void EmuWindow_LibRetro::DestroyContext() {
    tracker = nullptr;
}

Frontend::EmuWindow::CursorInfo EmuWindow_LibRetro::GetCursorInfo() const {
    if (enableEmulatedPointer && tracker && GetFramebufferLayout().bottom_screen_enabled) {
        return tracker->GetCursorInfo();
    }
    return {};
}
